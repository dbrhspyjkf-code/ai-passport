// idea_app.cc —— 想法(Pi 本地库 /api/idea/*;录音边录边 chunked 上传)。
//
// C3 资源纪律:
//   - 无大缓冲(Tab5 的 1.9MB PSRAM 攒盘不可复制):mic tap → 8KB 环 →
//     上传任务边录边 esp_http_client chunked 写,定长 10s,提前停补静音
//     (WAV 头按 10s 预写,尾部静音;dur 恒 10)
//   - 会话期 ResetProtocol 拆 MQTT/TLS;退出 restore 定时器重建(hermes 同款)
//   - LVGL 对象 5 个,rx/任务不碰 LVGL,UI 定时器 300ms 刷文本

#include "idea_app.h"
#include "idea_ca.h"
#include "idea_token.h"
#include "theme.h"
#include "application.h"
#include "board.h"
#include "display.h"
#include "audio_codec.h"
#include "audio_service.h"
#include "cJSON.h"

#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_http_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <ctime>
#include <cstdlib>

LV_FONT_DECLARE(font_home_cn_16);

#define TAG "idea"

#define C_BG theme::bg()
#define C_FG theme::fg()
#define C_DIM theme::dim()

static constexpr const char* kIdeaBase = "https://oneapp.apisz.top";
static constexpr int kRecSec = 10;                 // 定长录音秒数
static constexpr size_t kRingCap = 8192;           // 2 的幂;256ms @16k
static constexpr int kSampleRate = 16000;
static constexpr int kRecBytes = kSampleRate * kRecSec * 2;   // 320000

// ── 会话状态 ──
static std::atomic<bool> s_running{false};   // 录音/上传任务存活
static std::atomic<bool> s_stop{false};      // 退出信号
static std::atomic<int> s_state{0};          // 0 空闲 1 录音中 2 上传中
static std::atomic<int> s_rec_sec{0};        // 已录秒数(倒计时显示用)
static std::atomic<bool> s_rec_stop{false};  // 提前停止(OK 再按)
static std::atomic<bool> s_failed{false};
static std::atomic<int> s_count{-1};         // 列表条数(-1=未拉取)
static std::atomic<bool> s_fetching{false};
static std::atomic<bool> s_need_fetch{false};

// 麦克风环(tap 写 → 上传任务读;互斥锁简单可靠)
static std::mutex s_ring_mu;
static uint8_t* s_ring = nullptr;
static size_t s_head = 0, s_tail = 0;

// 列表文本(fetch 任务写,UI 读)
static std::mutex s_list_mu;
static float s_saved_in_gain = 30.0f;   // 录音期增益提升前的原值
static char s_list[1200];
static bool s_list_dirty = false;

// RefreshUi 上次已显示文本(LVGL 线程独占;Create 清零——标签重进是
// 新建对象,缓存残留旧文本会跳过更新,hermes 字幕同款坑)
static char s_last_status[96];
static char s_last_list[1200];

static uint32_t now_ms() { return (uint32_t)(esp_timer_get_time() / 1000ULL); }

static bool TokenReady() { return IDEA_TOKEN[0] != '\0'; }

static void ApplyAuth(esp_http_client_handle_t h) {
    char bearer[96];
    snprintf(bearer, sizeof(bearer), "Bearer %s", IDEA_TOKEN);
    esp_http_client_set_header(h, "Authorization", bearer);
}

// ── 麦克风 tap(AudioInputTask 每读 10ms 调一次) ──
static std::atomic<bool> g_idea_recording{false};

static void IdeaMicTap(const int16_t* samples, size_t n, int channels) {
    if (!g_idea_recording.load(std::memory_order_relaxed)) return;
    const int16_t* src = samples;
    size_t count = n;
    if (channels == 2) {
        static int16_t mono[160];
        count = n / 2;
        if (count > 160) count = 160;
        for (size_t i = 0; i < count; ++i) mono[i] = samples[i * 2];
        src = mono;
    }
    size_t len = count * 2;
    std::lock_guard<std::mutex> lk(s_ring_mu);
    if (s_ring == nullptr) return;
    size_t used = s_head - s_tail;
    if (kRingCap - used < len) return;   // 满:丢新
    size_t pos = s_head & (kRingCap - 1);
    size_t first = kRingCap - pos;
    if (first > len) first = len;
    memcpy(s_ring + pos, src, first);
    if (len > first) memcpy(s_ring, src + first, len - first);
    s_head += len;
}

static size_t RingPop(uint8_t* dst, size_t len) {
    std::lock_guard<std::mutex> lk(s_ring_mu);
    size_t used = s_head - s_tail;
    if (used < len) return 0;
    size_t pos = s_tail & (kRingCap - 1);
    size_t first = kRingCap - pos;
    if (first > len) first = len;
    memcpy(dst, s_ring + pos, first);
    if (len > first) memcpy(dst + first, s_ring, len - first);
    s_tail += len;
    return len;
}

// ── WAV 头(44B,定长 10s) ──
static void BuildWavHeader(uint8_t* h) {
    memcpy(h, "RIFF", 4);
    uint32_t riff = 36 + kRecBytes;
    memcpy(h + 4, &riff, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    uint32_t fmt = 16;
    memcpy(h + 16, &fmt, 4);
    uint16_t pcm = 1, ch = 1;
    memcpy(h + 20, &pcm, 2);
    memcpy(h + 22, &ch, 2);
    uint32_t rate = kSampleRate, byrate = kSampleRate * 2;
    memcpy(h + 24, &rate, 4);
    memcpy(h + 28, &byrate, 4);
    uint16_t align = 2, bits = 16;
    memcpy(h + 32, &align, 2);
    memcpy(h + 34, &bits, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &kRecBytes, 4);
}

// ── 录音+上传任务(同一循环内同步 chunked 写——真边录边传;v1 先录后传
// 会撑爆 8KB 环,320KB 只剩尾部 256ms 且上传空等 12s 超时,实测实锤) ──
static void IdeaRecTask(void* arg) {
    char url[192];
    unsigned char rid[6];
    esp_fill_random(rid, sizeof(rid));   // id 须匹配服务端 ^[0-9a-f]{6,32}$
    snprintf(url, sizeof(url),
             "%s/v1/voice/%02x%02x%02x%02x%02x%02x?dur=%d",
             kIdeaBase, rid[0], rid[1], rid[2], rid[3], rid[4], rid[5], kRecSec);

    s_failed.store(true);   // 失败为默认,成功才清
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.method = HTTP_METHOD_POST;
    cfg.buffer_size = 1024;
    cfg.buffer_size_tx = 512;
    cfg.timeout_ms = 15000;
    cfg.cert_pem = kIdeaCACert;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        ESP_LOGE(TAG, "http init failed");
        s_state.store(0);
        g_idea_recording.store(false);
        s_running.store(false);
        vTaskDelete(nullptr);
        return;
    }
    esp_http_client_set_header(client, "Content-Type", "audio/wav");
    ApplyAuth(client);
    // 定长 10s:总字节数已知 → Content-Length 模式(设备 chunked 实测被 400)
    if (esp_http_client_open(client, kRecBytes + 44) != ESP_OK) {
        ESP_LOGE(TAG, "open failed");
        esp_http_client_cleanup(client);
        s_state.store(0);
        g_idea_recording.store(false);
        s_running.store(false);
        vTaskDelete(nullptr);
        return;
    }

    // WAV 头(块 1;尺寸按定长 10s 预写,提前停补静音)
    uint8_t hdr[44];
    BuildWavHeader(hdr);
    if (esp_http_client_write(client, (const char*)hdr, sizeof(hdr)) < 0) {
        ESP_LOGE(TAG, "header write failed");
    }

    // 主循环:边录边攒 8KB staging 整块再写(≥MSS 序列绕开 Nagle 小包
    // 停滞——1KB 小包每写被 Nagle 卡 ~250ms ≈ 环容量 → 周期性丢段,
    // 实锤"有节奏的杂音");OK 再按=提前停(补静音)
    static uint8_t stage[8000];
    static uint8_t zero[512] = {};
    size_t sent = sizeof(hdr);
    size_t slen = 0;
    uint32_t rec_start = now_ms();
    int last_sec = 0;
    bool early = false;

    // 麦克风冷启动:codec 输入刚被省电策略重启,偏置电容充电 ~300ms 全饱和
    // 直流冲击(实测削顶噪声),加上 TLS 握手期的陈旧积压——头部 500ms 一律
    // 写静音占位,期间丢弃环数据(时间轴不变,总长恒 10s)
    {
        size_t sent_sil = 0;
        const size_t sil_total = kSampleRate / 2 * 2;   // 500ms
        while (sent_sil < sil_total) {
            size_t n = sizeof(zero);
            if (n > sil_total - sent_sil) n = sil_total - sent_sil;
            esp_http_client_write(client, (const char*)zero, n);
            sent_sil += n;
            {
                std::lock_guard<std::mutex> lk(s_ring_mu);
                s_head = s_tail = 0;   // 持续丢弃握手期/偏置期数据
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        sent += sil_total;
    }
    const size_t kTotalBytes = (size_t)kRecBytes + sizeof(hdr);
    while (sent < kTotalBytes) {
        if (!early && (s_rec_stop.load() || now_ms() - rec_start >= kRecSec * 1000)) {
            early = true;
            g_idea_recording.store(false);
            Application::GetInstance().GetAudioService().ForceInputActive(false);
            s_rec_sec.store(kRecSec);
            ESP_LOGI(TAG, "capture end (early=%d), padding/uploading", (int)s_rec_stop.load());
        }
        // 攒 stage
        size_t got = RingPop(stage + slen, sizeof(stage) - slen);
        if (got) slen += got;
        if (!early && slen < sizeof(stage)) {
            if (got == 0) vTaskDelay(pdMS_TO_TICKS(10));
            int sec = (int)((now_ms() - rec_start) / 1000);
            if (sec != last_sec) {
                last_sec = sec;
                s_rec_sec.store(sec + 1);
            }
            continue;
        }
        // early: 零填满 stage(凑总长)
        while (slen < sizeof(stage)) {
            size_t n = sizeof(zero);
            if (n > sizeof(stage) - slen) n = sizeof(stage) - slen;
            memcpy(stage + slen, zero, n);
            slen += n;
        }
        if (slen > kTotalBytes - sent) slen = kTotalBytes - sent;
        int w = esp_http_client_write(client, (const char*)stage, slen);
        if (w < 0) {
            ESP_LOGE(TAG, "stage write failed");
            break;
        }
        sent += slen;
        slen = 0;
    }
    s_state.store(2);   // 保存中(服务端落盘+组响应)

    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status == 200) {
        s_failed.store(false);
        s_need_fetch.store(true);
        ESP_LOGI(TAG, "voice uploaded (%u bytes)", (unsigned)sent);
    } else {
        ESP_LOGE(TAG, "upload status=%d", status);
    }
    esp_http_client_cleanup(client);
    Board::GetInstance().GetAudioCodec()->SetInputGain(s_saved_in_gain);
    s_state.store(0);
    s_running.store(false);
    vTaskDelete(nullptr);
}

// ── 列表拉取任务(一次性) ──
static void IdeaFetchTask(void* arg) {
    static char body[4096];
    s_fetching.store(true);
    if (!TokenReady()) {
        std::lock_guard<std::mutex> lk(s_list_mu);
        snprintf(s_list, sizeof(s_list), "未配置 token(idea_token.h)");
        s_list_dirty = true;
        s_count.store(-2);
        s_fetching.store(false);
        vTaskDelete(nullptr);
        return;
    }
    int len = 0;
    esp_http_client_config_t cfg = {};
    std::string url = std::string(kIdeaBase) + "/v1/notes?limit=30";
    cfg.url = url.c_str();
    cfg.timeout_ms = 8000;
    cfg.buffer_size = 1024;
    cfg.cert_pem = kIdeaCACert;
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (h == nullptr) {
        ESP_LOGE(TAG, "fetch: http init failed");
    } else {
        ApplyAuth(h);
        esp_err_t oerr = esp_http_client_open(h, 0);
        ESP_LOGI(TAG, "fetch: open=%s", esp_err_to_name(oerr));
        if (oerr == ESP_OK) {
            int hlen = esp_http_client_fetch_headers(h);
            int status = esp_http_client_get_status_code(h);
            ESP_LOGI(TAG, "fetch: hdr_len=%d status=%d", hlen, status);
            if (status == 200) {
                len = esp_http_client_read(h, body, sizeof(body) - 1);
                if (len < 0) len = 0;
            } else {
                int code = -1, flags = 0;
                esp_http_client_get_and_clear_last_tls_error(h, &code, &flags);
                ESP_LOGE(TAG, "http err: code=0x%x flags=0x%x", code, flags);
            }
        } else {
            int code = -1, flags = 0;
            esp_http_client_get_and_clear_last_tls_error(h, &code, &flags);
            ESP_LOGE(TAG, "connect fail: tls_code=0x%x flags=0x%x", code, flags);
        }
        esp_http_client_close(h);
        esp_http_client_cleanup(h);
    }
    body[len > 0 ? len : 0] = '\0';

    struct Entry {
        uint32_t ts;
        bool voice;
        int dur;
        const char* text;   // 指向 body 内(逗号截断后写 \0)
    };
    Entry ents[24];
    int n = 0;
    int total = 0;
    // 列表时间显示用本地时区(glm_service 同款惯例;系统钟=UTC)
    static bool tz_done = false;
    if (!tz_done) {
        setenv("TZ", "CST-8", 1);
        tzset();
        tz_done = true;
    }

    cJSON* root = (len > 0) ? cJSON_Parse(body) : nullptr;
    if (root != nullptr) {
        const cJSON* notes = cJSON_GetObjectItem(root, "notes");
        if (cJSON_IsArray(notes)) {
            const cJSON* it = nullptr;
            cJSON_ArrayForEach(it, notes) {
                total++;
                if (n >= 24) continue;
                const cJSON* ct = cJSON_GetObjectItem(it, "ts");
                if (!cJSON_IsNumber(ct)) continue;
                bool voice = false;
                int dur = 0;
                const cJSON* kd = cJSON_GetObjectItem(it, "kind");
                if (cJSON_IsString(kd) && strcmp(kd->valuestring, "voice") == 0) {
                    voice = true;
                    const cJSON* du = cJSON_GetObjectItem(it, "dur");
                    dur = cJSON_IsNumber(du) ? du->valueint : 0;
                }
                const cJSON* tx = cJSON_GetObjectItem(it, "text");
                // ts 单位不一致: voice=毫秒, text=秒 → 归一到秒
                double tv = ct->valuedouble;
                if (tv > 1e12) tv /= 1000.0;
                ents[n].ts = (uint32_t)tv;
                ents[n].voice = voice;
                ents[n].dur = dur;
                ents[n].text = cJSON_IsString(tx) ? tx->valuestring : "";
                n++;
            }
        }
        cJSON_Delete(root);
    }
    // 时间倒序(插入排序,n ≤ 24)
    for (int i = 1; i < n; i++) {
        Entry e = ents[i];
        int j = i - 1;
        while (j >= 0 && ents[j].ts < e.ts) {
            ents[j + 1] = ents[j];
            j--;
        }
        ents[j + 1] = e;
    }

    char out[1200];
    int off = 0;
    for (int i = 0; i < n && i < 10; i++) {
        struct tm tm_info;
        time_t tt = (time_t)ents[i].ts;
        localtime_r(&tt, &tm_info);
        char tbuf[16];
        snprintf(tbuf, sizeof(tbuf), "%02u-%02u %02u:%02u",
                 (unsigned)(tm_info.tm_mon + 1), (unsigned)tm_info.tm_mday,
                 (unsigned)tm_info.tm_hour, (unsigned)tm_info.tm_min);
        if (ents[i].voice) {
            off += snprintf(out + off, sizeof(out) - off, "%s [语音%ds]\n",
                            tbuf, ents[i].dur);
        } else {
            char snippet[48];
            snprintf(snippet, sizeof(snippet), "%.42s", ents[i].text);
            // 截断回退到 UTF-8 边界(切半字符=乱码尾巴)
            int bl = (int)strlen(snippet);
            while (bl > 0 && ((unsigned char)snippet[bl] & 0xC0) == 0x80) bl--;
            snippet[bl] = '\0';
            off += snprintf(out + off, sizeof(out) - off, "%s %s\n",
                            tbuf, snippet);
        }
        if (off >= (int)sizeof(out) - 64) break;
    }
    if (n == 0) snprintf(out, sizeof(out), len > 0 ? "暂无记录" : "拉取失败");

    {
        std::lock_guard<std::mutex> lk(s_list_mu);
        snprintf(s_list, sizeof(s_list), "%s", out);
        s_list_dirty = true;
    }
    s_count.store(total);
    s_fetching.store(false);
    ESP_LOGI(TAG, "list fetched: %d/%d entries, %d bytes", n, total, len);
    vTaskDelete(nullptr);
}

// ═══════════════════════ IdeaApp ══════════════════════════════

IdeaApp& IdeaApp::Get() {
    static IdeaApp instance;
    return instance;
}

void IdeaApp::Create(lv_obj_t* parent) {
    if (root_ != nullptr) return;

    s_last_status[0] = '\0';
    s_last_list[0] = '\0';

    root_ = lv_obj_create(parent);
    if (root_ == nullptr) return;
    lv_obj_set_size(root_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(root_, lv_color_hex(C_BG), 0);
    lv_obj_set_style_border_width(root_, 0, 0);
    lv_obj_set_style_radius(root_, 0, 0);
    lv_obj_set_style_pad_all(root_, 0, 0);
    lv_obj_set_scrollbar_mode(root_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    status_label_ = lv_label_create(root_);
    if (status_label_ == nullptr) { fail(); return; }
    lv_obj_set_style_text_font(status_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(status_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(status_label_, "想法");
    lv_obj_align(status_label_, LV_ALIGN_TOP_MID, 0, 10);

    list_label_ = lv_label_create(root_);
    if (list_label_ == nullptr) { fail(); return; }
    lv_obj_set_size(list_label_, 216, 176);
    lv_label_set_long_mode(list_label_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(list_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(list_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(list_label_, "拉取中…");
    lv_obj_align(list_label_, LV_ALIGN_TOP_LEFT, 12, 40);

    hint_label_ = lv_label_create(root_);
    if (hint_label_ == nullptr) { fail(); return; }
    lv_obj_set_style_text_font(hint_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(hint_label_, lv_color_hex(C_DIM), 0);
    lv_label_set_text(hint_label_, "OK 录音10s · 上 刷新 · 长按退出");
    lv_obj_align(hint_label_, LV_ALIGN_BOTTOM_MID, 0, -6);

    ui_timer_ = lv_timer_create([](lv_timer_t*) { IdeaApp::Get().RefreshUi(); }, 300, nullptr);
    lv_timer_pause(ui_timer_);

    lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
}

void IdeaApp::fail() {
    ESP_LOGE(TAG, "create failed (free=%u largest=%u)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
    if (root_ != nullptr) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    status_label_ = list_label_ = hint_label_ = nullptr;
}

void IdeaApp::RefreshUi() {
    if (root_ == nullptr || status_label_ == nullptr) return;

    char status[96];
    int cnt = s_count.load();
    int st = s_state.load();
    if (st == 1) {
        snprintf(status, sizeof(status), "录音中 %d/%ds", s_rec_sec.load(), kRecSec);
    } else if (st == 2) {
        snprintf(status, sizeof(status), "保存中…");
    } else if (s_failed.load()) {
        snprintf(status, sizeof(status), "上次上传失败 · OK 重录");
    } else if (cnt < 0) {
        snprintf(status, sizeof(status), "想法 · 拉取中");
    } else {
        snprintf(status, sizeof(status), "想法 %d 条", cnt);
    }
    if (s_need_fetch.exchange(false)) {
        if (!s_fetching.load() && !s_running.load()) {
            s_fetching.store(true);
            if (xTaskCreate(IdeaFetchTask, "idea_fetch", 8192, nullptr, 1, nullptr) != pdPASS) {
                s_fetching.store(false);
                s_need_fetch.store(true);   // 下个 tick 重试
            }
        } else {
            s_need_fetch.store(true);       // 任务/拉取进行中:下一 tick 再试
        }
    }

    char listbuf[1200];
    bool list_dirty = false;
    {
        std::lock_guard<std::mutex> lk(s_list_mu);
        if (s_list_dirty) {
            snprintf(listbuf, sizeof(listbuf), "%s", s_list);
            s_list_dirty = false;
            list_dirty = true;
        }
    }

    if (strcmp(status, s_last_status) != 0) {
        lv_label_set_text(status_label_, status);
        snprintf(s_last_status, sizeof(s_last_status), "%s", status);
    }
    if (list_dirty && strcmp(listbuf, s_last_list) != 0) {
        lv_label_set_text(list_label_, listbuf);
        snprintf(s_last_list, sizeof(s_last_list), "%s", listbuf);
    }
}

void IdeaApp::StartSession() {
    if (s_running.load()) return;
    // 拆协议腾内存(同 hermes_app);拆解与环分配错峰由首次上传路径保证
    Board::GetInstance().GetDisplay()->ReleaseCachesForMemory();
    Application::GetInstance().ResetProtocol();
    Application::GetInstance().GetAudioService().ReleaseRadioMemory();
    AudioService::SetInputTap(&IdeaMicTap);
    if (s_ring == nullptr) {
        int free_now = (int)heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
        s_ring = (free_now - kRingCap >= 10240) ? (uint8_t*)malloc(kRingCap) : nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(s_ring_mu);
        s_head = s_tail = 0;
    }
    s_rec_stop.store(false);
    s_failed.store(false);
    s_rec_sec.store(0);
    ESP_LOGI(TAG, "session start: ring=%d free=%u largest=%u",
             s_ring != nullptr,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
}

void IdeaApp::StopSession() {
    AudioService::SetInputTap(nullptr);
    Application::GetInstance().GetAudioService().ForceInputActive(false);
    Board::GetInstance().GetAudioCodec()->SetInputGain(s_saved_in_gain);
    g_idea_recording.store(false);
    s_stop.store(true);
    s_rec_stop.store(true);
    s_state.store(0);
    if (restore_timer_ != nullptr) return;
    restore_timer_ = lv_timer_create([](lv_timer_t* t) {
        IdeaApp& app = IdeaApp::Get();
        if (s_running.load()) return;
        lv_timer_delete(t);
        app.restore_timer_ = nullptr;
        Application::GetInstance().GetAudioService().PrecreateDecoder();
        Application::GetInstance().ReinitProtocolForRadio();
        ESP_LOGI(TAG, "protocol restored");
    }, 800, nullptr);
}

void IdeaApp::Enter() {
    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
        if (root_ != nullptr && !active_) {
            lv_obj_clear_flag(root_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(root_);
            active_ = true;
            if (ui_timer_ != nullptr) lv_timer_resume(ui_timer_);
        }
        lvgl_port_unlock();
    }
    if (root_ == nullptr) return;
    StartSession();
    s_need_fetch.store(true);   // 触发首次列表拉取(RefreshUi 起任务)
}

void IdeaApp::Leave() {
    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
        if (root_ != nullptr && active_) {
            lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
            active_ = false;
            if (ui_timer_ != nullptr) lv_timer_pause(ui_timer_);
        }
        lvgl_port_unlock();
    }
}

void IdeaApp::Destroy() {
    Leave();
    StopSession();
    if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        if (ui_timer_ != nullptr) { lv_timer_delete(ui_timer_); ui_timer_ = nullptr; }
        if (restore_timer_ != nullptr) { lv_timer_delete(restore_timer_); restore_timer_ = nullptr; }
        if (root_ != nullptr) {
            lv_obj_delete(root_);
            root_ = nullptr;
        }
        status_label_ = list_label_ = hint_label_ = nullptr;
        lvgl_port_unlock();
    }
}

void IdeaApp::Wake() {
    // 预留:本 app 无黑屏断连流程(协议常拆),按键即用
}

void IdeaApp::HandleKey(int key) {
    if (!active_ || root_ == nullptr) return;
    switch (key) {
        case 0:   // UP:刷新列表
            s_need_fetch.store(true);
            break;
        case 2:   // OK:开始录音 / 提前停止
            if (s_state.load() != 0) {
                s_rec_stop.store(true);   // 提前停止(补静音上传)
                break;
            }
            if (s_ring == nullptr) {
                // 上次失败无环:重建
                StartSession();
                if (s_ring == nullptr) break;
            }
            if (xTaskCreate(IdeaRecTask, "idea_rec", 8192, nullptr, 2, nullptr) == pdPASS) {
                s_running.store(true);
                s_state.store(1);
                s_rec_stop.store(false);
                s_rec_sec.store(0);
                {
                    std::lock_guard<std::mutex> lk(s_ring_mu);
                    s_head = s_tail = 0;
                }
                g_idea_recording.store(true);
                Application::GetInstance().GetAudioService().ForceInputActive(true);
                auto* codec = Board::GetInstance().GetAudioCodec();
                s_saved_in_gain = codec->input_gain();
                codec->SetInputGain(42.0f);   // 30→42: 语音 memo 电平
            } else {
                ESP_LOGE(TAG, "rec task create failed");
            }
            break;
        case 5:   // DOWN 长按:丢弃当前录音(停止且不补静音上传)
            if (s_state.load() != 0) {
                // 简化:与提前停止相同(补静音上传);丢弃路径需取消任务,
                // v1 不做静音丢弃,统一上传
                s_rec_stop.store(true);
            }
            break;
        default:
            break;
    }
}
