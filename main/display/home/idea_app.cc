// idea_app.cc —— 想法(ECS noteserver;列表选择/流式播放/录音上传/删除)。
//
// C3 资源纪律:
//   - 录音: mic tap → 毛刺消隐(20ms 延迟线)→ 8KB 环 → 8KB staging 攒满整段写
//     (≥MSS 序列绕开 Nagle 小包停滞);Content-Length 定长 POST 到 Pi 上传中转
//     (明文 LAN),
//     Pi 收完包 WAV 头转投 noteserver;body=500ms 静音占位(丢麦克风冷启动
//     DC 冲击)+ 音频,提前停补静音;时长长按 UP 轮换(10/30/60/120s,
//     中转 4MB 限制)
//   - 播放: Pi 回放中转 GET → codec->OutputData(I2S 阻塞节流),仅
//     audio/wav 可播
//   - 删除: DELETE /v1/notes/<id>(设备直连 ECS)
//   - 会话期 ResetProtocol 拆小智协议;退出 restore 定时器重建
//
// 按键: UP/DOWN 选行;OK=语音行 播放/停止;双击 OK=录音开始/停止;
//       长按 UP=轮换录音时长、长按 DOWN=删除选中;长按 OK=退出(全局惯例)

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
#include <ctime>
#include <cstdlib>
#include <mutex>

LV_FONT_DECLARE(font_home_cn_16);

#define TAG "idea"

#define C_BG theme::bg()
#define C_FG theme::fg()
#define C_DIM theme::dim()

static constexpr const char* kIdeaBase = "https://oneapp.apisz.top";
static constexpr int kSampleRate = 16000;
static constexpr int kRecMaxSec = 120;               // 录音上限 2 分钟(中转 4MB 限制)
static constexpr size_t kRingCap = 8192;             // 2 的幂;256ms
static constexpr int kDurOpts[] = {10, 30, 60, 120};
static constexpr int kDurN = 4;

// ── 会话状态 ──
static std::atomic<bool> s_stop{false};          // app 退出信号
static std::atomic<int> s_state{0};              // 0 空闲 1 录音 2 保存 3 播放
static std::atomic<int> s_rec_sec{0};
static std::atomic<int> s_rec_plan{10};          // 计划时长(秒)
static std::atomic<bool> s_rec_stop{false};
static std::atomic<bool> s_failed{false};
static std::atomic<bool> s_fetching{false};
static std::atomic<bool> s_need_fetch{false};
static std::atomic<bool> s_rec_alive{false};     // 录音任务存活
static std::atomic<bool> s_play_alive{false};
static std::atomic<bool> s_del_alive{false};
static std::atomic<bool> s_play_stop{false};
static std::atomic<bool> s_playing{false};

static std::mutex s_ring_mu;
static uint8_t* s_ring = nullptr;
static size_t s_head = 0, s_tail = 0;
static std::atomic<uint32_t> s_tap_bytes{0};   // 进环总字节(录音诊断)
static std::atomic<uint32_t> s_tap_drop{0};    // 环满丢弃的块数(每块 10ms)

static std::atomic<bool> g_idea_recording{false};

// ── 条目数据(fetch 任务填拷贝,LVGL 读) ──
static std::mutex s_ui_mu;
struct IdeaEnt {
    bool voice = false;
    bool playable = false;   // vct=audio/wav
    int dur = 0;
    uint32_t ts = 0;
    char id[20];
    char text[64];
};
static IdeaEnt s_ents[10];
static int s_ent_n = 0;
static char s_status[96];        // 任务侧状态文本(删除/格式提示等)
static int s_count = -1;
static float s_saved_in_gain = 30.0f;

// RefreshUi 的"上次已显示"缓存:Create 重建对象后必须清零,否则新标签
// 遇到与缓存相同的文本不会重发
static char s_last_status[128];
static char s_last_hint[64];
static char s_last_rows[IdeaApp::kMaxRows][96];
static int s_last_sel = -1;

static uint32_t now_ms() { return (uint32_t)(esp_timer_get_time() / 1000ULL); }

static bool TokenReady() { return IDEA_TOKEN[0] != '\0'; }

static void ApplyAuth(esp_http_client_handle_t h) {
    char bearer[96];
    snprintf(bearer, sizeof(bearer), "Bearer %s", IDEA_TOKEN);
    esp_http_client_set_header(h, "Authorization", bearer);
}

// ── I2S 毛刺消隐 ──
// 实测(2026-12-05,录音逐样本):每次 WiFi 突发发送(8KB staging 一写,每
// 250ms)前后 I2S/ES8311 短暂失步 1~5ms,采到数字垃圾——精确 0 串、常数
// 16331/16911/-16341、反号悬跃样本;听感=规律的"咚"(用户:背景规律杂音)。
// 硬件干扰软件挡不住,在录音入口按数字签名识别并消隐,语音靠"无签名→
// 回滚"放行:
//   起判(任一): ① 幅度>max(2000,2×包络) 且单样本 4 倍跳变
//              ② 前一样本精确为 0 且幅度>2000
//              ③ 连续 3 对"反号、都>3000、幅度悬殊≥1.5×"的样本(回溯 3 个)
//   收尾: 连续 3 个 ≤2000 → 查签名(有=保留消隐,无=回滚还原);
//         满 160 样本(10ms)仍未回低 = 真语音起点 → 回滚
//   签名: 精确 0/-1 | |v|∈[31900,32700) | 16331/16911 附近 ±70 |
//         上述反号对≥3 | run 前紧邻 ≥2 个精确 0
// 320 样本(20ms)延迟线保证样本出队时已有定论。离线用 4 段实录验证:
// 周期尖峰 11/8/3/11 个 → 仅剩真实语音起点,删除样本 0.3%~1.0%
static constexpr uint32_t kBlankDelay = 320;
static constexpr int kBlankLow = 2000;
static constexpr uint32_t kBlankRunMax = 160;
static int16_t s_dl[kBlankDelay];
static uint8_t s_dlf[kBlankDelay];
static uint32_t s_dl_pos = 0;         // 绝对样本序号
static bool s_blank = false;
static uint32_t s_blank_start = 0;
static int s_lowrun = 0, s_env = 0, s_prev_a = 0, s_prev_v = 0;
static int s_alt = 0, s_zeros = 0, s_pre_zeros = 0;
static bool s_blank_armed = false;
static std::atomic<uint32_t> s_glitch_cnt{0};

// 反号、都>3000、幅度悬殊≥1.5× 的一对样本(垃圾特征;真实高频语音相邻
// 反号样本幅度相近)
static inline bool AltPair(int v, int pv) {
    int av = v < 0 ? -v : v;
    int apv = pv < 0 ? -pv : pv;
    int hi = av > apv ? av : apv;
    int lo = av < apv ? av : apv;
    return v * pv < 0 && lo > 3000 && hi * 2 >= lo * 3;
}

// 消隐 run 是否带数字签名(见上)
static bool RunIsGlitch(uint32_t s, uint32_t e) {
    int al = 0;
    for (uint32_t j = s; j <= e; ++j) {
        int v = s_dl[j % kBlankDelay];
        int av = v < 0 ? -v : v;
        if (v == 0 || v == -1) return true;
        if (av >= 31900 && av < 32700) return true;
        if ((av >= 16250 && av <= 16420) || (av >= 16850 && av <= 16950)) return true;
        if (j > s) {
            al = AltPair(v, s_dl[(j - 1) % kBlankDelay]) ? al + 1 : 0;
            if (al >= 3) return true;
        }
    }
    return s_pre_zeros >= 2;
}

// 入队一个样本;延迟线满后每入一个出一个(out 有效时返回 true)
static inline bool BlankPush(int16_t v, int16_t& out) {
    int x = v < 0 ? -v : v;
    int thr = s_env * 2 > kBlankLow ? s_env * 2 : kBlankLow;
    bool flag = false;
    s_alt = AltPair(v, s_prev_v) ? s_alt + 1 : 0;
    if (!s_blank) {
        int32_t start = -1;
        if ((x > thr && s_prev_a * 4 < x) || (x > kBlankLow && s_prev_a == 0)) {
            start = (int32_t)s_dl_pos;
        } else if (s_alt >= 3) {
            start = (int32_t)s_dl_pos - 3;
            for (int32_t j = start; j < (int32_t)s_dl_pos; ++j) s_dlf[j % kBlankDelay] = 1;
        }
        if (start >= 0) {
            s_blank = true;
            s_blank_start = (uint32_t)start;
            s_lowrun = 0;
            s_pre_zeros = s_zeros ? s_zeros + (int)(s_dl_pos - (uint32_t)start) : 0;
        } else {
            s_env = x > s_env - 20 ? x : s_env - 20;
            if (s_env < 0) s_env = 0;
        }
    }
    if (s_blank) {
        flag = true;
        s_lowrun = x <= kBlankLow ? s_lowrun + 1 : 0;
        uint32_t n = s_dl_pos - s_blank_start + 1;
        if (s_lowrun >= 3 || n >= kBlankRunMax) {
            bool keep = s_lowrun >= 3 && RunIsGlitch(s_blank_start, s_dl_pos);
            if (keep) {
                s_glitch_cnt.fetch_add(1, std::memory_order_relaxed);
            } else {
                for (uint32_t j = s_blank_start; j < s_dl_pos; ++j) s_dlf[j % kBlankDelay] = 0;
                flag = false;
                if (s_lowrun < 3) s_env = x;   // 真语音起点:包络跟上
            }
            s_blank = false;
        }
    }
    s_prev_a = x;
    s_prev_v = v;
    // 放在起判之后:起判时 s_zeros = 前一样本为止的连续精确 0 数
    s_zeros = v == 0 ? s_zeros + 1 : 0;

    // 出队必须先于入队写同槽
    bool have = false;
    if (s_dl_pos >= kBlankDelay) {
        uint32_t j = s_dl_pos - kBlankDelay;
        out = s_dlf[j % kBlankDelay] ? (int16_t)0 : s_dl[j % kBlankDelay];
        have = true;
    }
    s_dl[s_dl_pos % kBlankDelay] = v;
    s_dlf[s_dl_pos % kBlankDelay] = flag ? 1 : 0;
    ++s_dl_pos;
    return have;
}

// ── 麦克风 tap(AudioInputTask 每读 10ms 调一次) ──
static void IdeaMicTap(const int16_t* samples, size_t n, int channels) {
    if (!g_idea_recording.load(std::memory_order_relaxed)) {
        s_blank_armed = false;   // 不在录音:下次起录先复位消隐器
        return;
    }
    if (!s_blank_armed) {
        memset(s_dl, 0, sizeof(s_dl));
        memset(s_dlf, 0, sizeof(s_dlf));
        s_dl_pos = 0;
        s_blank = false;
        s_blank_start = 0;
        s_lowrun = s_env = s_prev_a = s_prev_v = 0;
        s_alt = s_zeros = s_pre_zeros = 0;
        s_blank_armed = true;
        s_glitch_cnt.store(0);
    }
    static int16_t filt[320];   // 消隐输出(比原始晚 20ms 出延迟线)
    size_t count = 0;
    const size_t step = channels >= 1 ? (size_t)channels : 1;
    for (size_t i = 0; i < n && count < 320; i += step) {
        if (BlankPush(samples[i], filt[count])) ++count;
    }
    if (count == 0) return;
    size_t len = count * 2;
    std::lock_guard<std::mutex> lk(s_ring_mu);
    if (s_ring == nullptr) return;
    size_t used = s_head - s_tail;
    if (kRingCap - used < len) {   // 满:丢新
        s_tap_drop.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    size_t pos = s_head & (kRingCap - 1);
    size_t first = kRingCap - pos;
    if (first > len) first = len;
    memcpy(s_ring + pos, filt, first);
    if (len > first) memcpy(s_ring, (const uint8_t*)filt + first, len - first);
    s_head += len;
    s_tap_bytes.fetch_add((uint32_t)len, std::memory_order_relaxed);
}

// 部分读:环里有多少取多少。不能"攒够 len 才给"——那样每个发送周期环都会
// 逼近满(8192 里攒 8000),任何一点调度抖动就丢块
static size_t RingPop(uint8_t* dst, size_t len) {
    std::lock_guard<std::mutex> lk(s_ring_mu);
    size_t used = s_head - s_tail;
    if (used < len) len = used;
    if (len == 0) return 0;
    size_t pos = s_tail & (kRingCap - 1);
    size_t first = kRingCap - pos;
    if (first > len) first = len;
    memcpy(dst, s_ring + pos, first);
    if (len > first) memcpy(dst + first, s_ring, len - first);
    s_tail += len;
    return len;
}

static void RingClear() {
    std::lock_guard<std::mutex> lk(s_ring_mu);
    s_head = s_tail = 0;
}

// ── 录音+上传任务(Content-Length 定长流式上传;8KB staging 绕 Nagle) ──

// 起手失败收尾(连接没建立/请求头没发出去):复原增益/省电/状态后自删
static void RecAbort(esp_http_client_handle_t client) {
    if (client != nullptr) {
        esp_http_client_cleanup(client);
    }
    Board::GetInstance().GetAudioCodec()->SetInputGain(s_saved_in_gain);
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    s_state.store(0);
    g_idea_recording.store(false);
    s_rec_alive.store(false);
    vTaskDelete(nullptr);
}

static void IdeaRecTask(void* arg) {
    int plan = s_rec_plan.load();
    char url[160];
    unsigned char rid[6];
    esp_fill_random(rid, sizeof(rid));   // id 须匹配服务端 ^[0-9a-f]{6,32}$
    // 走 Pi 上传中转(明文 LAN):设备直连 ECS 两条路都坑——chunked 被
    // noteserver 拒(400 not audio),TLS 8K 缓冲收不了大包;Pi 收完包
    // WAV 头以 Content-Length 转投
    snprintf(url, sizeof(url),
             "http://192.168.1.200:8766/api/idea/voice-relay-upload"
             "?id=%02x%02x%02x%02x%02x%02x&cat=idea",
             rid[0], rid[1], rid[2], rid[3], rid[4], rid[5]);

    s_failed.store(true);
    s_tap_bytes.store(0);
    s_tap_drop.store(0);
    // 录音期关 WiFi 省电:MAX_MODEM 下下行 TCP ACK 要等信标醒才收,而一次
    // 8000B 写 > 5760 发送窗,尾巴要等 ACK 才能发——写阻塞期间环一直在涨
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.method = HTTP_METHOD_POST;
    cfg.buffer_size = 1024;
    cfg.buffer_size_tx = 512;
    cfg.timeout_ms = 15000;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        ESP_LOGE(TAG, "http init failed");
        RecAbort(client);
        return;
    }
    esp_http_client_set_header(client, "Content-Type", "application/octet-stream");
    // Content-Length 定长模式(计划字节已知;提前停补静音凑满)。
    // body 字节数必须与承诺严格一致,否则 Pi aiohttp 把多出的尾巴当
    // "下一请求"→ 400+复位
    if (esp_http_client_open(client, (int)((size_t)kSampleRate * plan * 2)) != ESP_OK) {
        ESP_LOGE(TAG, "open failed");
        RecAbort(client);
        return;
    }

    // raw PCM 流(无头;Pi 端打包 WAV)。body 总长=Content-Length 已承诺:
    // 500ms 静音占位(丢麦克风冷启动 DC 冲击)+ 音频 + 提前停补静音。
    // ⚠ 静音必须计入 body:多送的尾巴会被 Pi aiohttp 当"下一请求"解析,
    // 400+复位——实测记录已入库,设备却报失败(2026-12-05)
    static uint8_t zero[512] = {};
    const size_t kTotalBytes = (size_t)kSampleRate * plan * 2;
    const size_t sil_total = kSampleRate / 2 * 2;
    const uint32_t rec_ms = (uint32_t)plan * 1000 - 500;   // 静音占掉 500ms
    size_t sent = 0;
    while (sent < sil_total) {
        size_t n = sizeof(zero);
        if (n > sil_total - sent) n = sil_total - sent;
        if (esp_http_client_write(client, (const char*)zero, n) < 0) {
            ESP_LOGE(TAG, "silence write failed");
            break;
        }
        sent += n;
        RingClear();
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    // 主循环:边录边攒 8KB staging 整段写(≥MSS 序列绕开 Nagle);
    // 录满计划时长或提前停=补静音凑满(Content-Length 已承诺)
    static uint8_t stage[8000];
    size_t slen = 0;
    uint32_t rec_start = now_ms();
    uint32_t wmax = 0;      // 最长一次 socket 写耗时(诊断:写阻塞=环涨)
    int last_sec = 0;
    bool early = false;
    bool write_fail = false;
    while (sent < kTotalBytes && !s_stop.load()) {
        if (!early && (s_rec_stop.load() || now_ms() - rec_start >= rec_ms)) {
            early = true;
            g_idea_recording.store(false);
            Application::GetInstance().GetAudioService().ForceInputActive(false);
            s_rec_sec.store(plan);
            ESP_LOGI(TAG, "capture end (early=%d), padding/uploading", (int)s_rec_stop.load());
        }
        size_t got = RingPop(stage + slen, sizeof(stage) - slen);
        if (got) slen += got;
        if (slen < sizeof(stage)) {
            if (!early) {
                if (got == 0) vTaskDelay(pdMS_TO_TICKS(10));
                int sec = (int)((now_ms() - rec_start + 500) / 1000);
                if (sec != last_sec) {
                    last_sec = sec;
                    s_rec_sec.store(sec + 1);
                }
                continue;
            }
            // early 且环空:静音填满 stage
            while (slen < sizeof(stage)) {
                size_t n = sizeof(zero);
                if (n > sizeof(stage) - slen) n = sizeof(stage) - slen;
                memcpy(stage + slen, zero, n);
                slen += n;
            }
        }
        if (slen > kTotalBytes - sent) slen = kTotalBytes - sent;
        uint32_t wt = now_ms();
        int w = esp_http_client_write(client, (const char*)stage, slen);
        if (now_ms() - wt > wmax) wmax = now_ms() - wt;
        if (w < 0) {
            ESP_LOGE(TAG, "stage write failed");
            write_fail = true;
            break;
        }
        sent += slen;
        slen = 0;
    }
    s_state.store(2);   // 保存中
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

    int status = 0;
    if (!write_fail) {
        esp_http_client_fetch_headers(client);
        status = esp_http_client_get_status_code(client);
    }
    // 诊断行:drops=环满丢块(每块 10ms) max_write=最长一次写耗时 glitches=消隐的毛刺段数
    ESP_LOGI(TAG, "rec done: status=%d sent=%u tap_bytes=%u drops=%u max_write=%lums glitches=%u",
             status, (unsigned)sent, (unsigned)s_tap_bytes.load(),
             (unsigned)s_tap_drop.load(), (unsigned long)wmax,
             (unsigned)s_glitch_cnt.load());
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
    s_rec_alive.store(false);
    vTaskDelete(nullptr);
}

static void PlayFinish(esp_http_client_handle_t client, char* id, bool failed);

// ── 播放任务(流式下载 → codec 直写,radio 模式) ──
// 走 Pi 中转(明文 LAN):设备 TLS 缓冲 8K 收不了 ECS 16K TLS 记录,
// 大文件下载中途断——Pi 全速拉 ECS 后转喂(部署见 Pi main.py voice-relay)
static void IdeaPlayTask(void* arg) {
    char* id = (char*)arg;   // heap 拷贝,任务负责释放
    char url[128];
    snprintf(url, sizeof(url),
             "http://192.168.1.200:8766/api/idea/voice-relay?id=%s", id);

    s_failed.store(true);
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.buffer_size = 2048;
    cfg.timeout_ms = 4000;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        ESP_LOGE(TAG, "play init failed");
        PlayFinish(client, id, true);
        return;
    }
    esp_err_t oerr = esp_http_client_open(client, 0);
    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (oerr != ESP_OK || status != 200) {
        ESP_LOGE(TAG, "play open failed: %s status=%d", esp_err_to_name(oerr), status);
        PlayFinish(client, id, true);
        return;
    }

    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    codec->EnableOutput(true);
    static uint8_t buf[2048];
    size_t skipped = 0;      // 跳过 WAV 头
    bool failed = true;      // 只有干净收尾/用户停止才清
    int eagain_streak = 0;
    while (true) {
        if (s_play_stop.load() || s_stop.load()) {
            failed = false;   // 用户主动停止=正常
            break;
        }
        int n = esp_http_client_read(client, (char*)buf, sizeof(buf));
        if (n < 0) {
            // IDF6: 读超时=-ESP_ERR_HTTP_EAGAIN(节流间隙,重试);分块/关闭
            // 收尾也映射 -1——用 is_complete_data_received 区分真失败
            if (esp_http_client_is_complete_data_received(client)) {
                failed = false;
                break;
            }
            int code = -1, flags = 0;
            esp_http_client_get_and_clear_last_tls_error(client, &code, &flags);
            if (n == -ESP_ERR_HTTP_EAGAIN && eagain_streak++ < 50) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            ESP_LOGE(TAG, "play read failed at %uB n=%d code=0x%x flags=0x%x",
                     (unsigned)skipped, n, code, flags);
            failed = true;
            break;
        }
        eagain_streak = 0;
        if (n == 0) { failed = false; break; }   // EOF=正常结束
        size_t off = 0;
        if (skipped < 44) {
            size_t skip = 44 - skipped;
            if ((size_t)n <= skip) { skipped += n; continue; }
            off = skip;
            n -= (int)skip;
            skipped = 44;
        }
        const int16_t* p = (const int16_t*)(buf + off);
        size_t samples = n / 2;
        // 分段喂 I2S(阻塞=节流),段间响应停止
        while (samples > 0 && !s_play_stop.load() && !s_stop.load()) {
            size_t take = samples < 512 ? samples : 512;
            codec->OutputData(p, take);
            Application::GetInstance().GetAudioService().NotifyExternalOutput();
            p += take;
            samples -= take;
        }
    }
    PlayFinish(client, id, failed);
}

// 播放收尾(所有出口共用):回收连接+按结果清/置失败标志+放行下一次播放。
// s_play_alive 必须清零——不清则第二条永远点不响、退出后协议也永不重建
static void PlayFinish(esp_http_client_handle_t client, char* id, bool failed) {
    if (client != nullptr) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    free(id);
    ESP_LOGI(TAG, "play end: failed=%d", (int)failed);
    s_failed.store(failed);
    s_playing.store(false);
    s_state.store(0);
    s_play_alive.store(false);
    vTaskDelete(nullptr);
}

// ── 删除任务 ──
static void IdeaDelTask(void* arg) {
    char* id = (char*)arg;
    char url[128];
    snprintf(url, sizeof(url), "%s/v1/notes/%s", kIdeaBase, id);
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.method = HTTP_METHOD_DELETE;
    cfg.timeout_ms = 8000;
    cfg.buffer_size = 1024;
    cfg.cert_pem = kIdeaCACert;
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (h) {
        ApplyAuth(h);
        if (esp_http_client_open(h, 0) == ESP_OK) {
            esp_http_client_fetch_headers(h);
            int st = esp_http_client_get_status_code(h);
            ESP_LOGI(TAG, "delete %s -> %d", id, st);
            {
                std::lock_guard<std::mutex> lk(s_ui_mu);
                snprintf(s_status, sizeof(s_status), st == 200 || st == 404
                             ? "已删除" : "删除失败(%d)", st);
            }
            if (st == 200 || st == 404) s_need_fetch.store(true);
        }
        esp_http_client_close(h);
        esp_http_client_cleanup(h);
    }
    free(id);
    s_del_alive.store(false);
    vTaskDelete(nullptr);
}

// ── 列表拉取任务 ──
static void IdeaFetchTask(void* arg) {
    static char body[4096];
    s_fetching.store(true);
    if (!TokenReady()) {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        snprintf(s_status, sizeof(s_status), "未配置 token");
        s_count = -2;
        s_fetching.store(false);
        vTaskDelete(nullptr);
        return;
    }
    static bool tz_done = false;
    if (!tz_done) {
        setenv("TZ", "CST-8", 1);
        tzset();
        tz_done = true;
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
        if (oerr == ESP_OK) {
            esp_http_client_fetch_headers(h);
            int status = esp_http_client_get_status_code(h);
            if (status == 200) {
                len = esp_http_client_read(h, body, sizeof(body) - 1);
                if (len < 0) len = 0;
            } else {
                int code = -1, flags = 0;
                esp_http_client_get_and_clear_last_tls_error(h, &code, &flags);
                ESP_LOGE(TAG, "fetch http err: status=%d code=0x%x", status, code);
            }
        } else {
            int code = -1, flags = 0;
            esp_http_client_get_and_clear_last_tls_error(h, &code, &flags);
            ESP_LOGE(TAG, "fetch open fail: code=0x%x flags=0x%x", code, flags);
        }
        esp_http_client_close(h);
        esp_http_client_cleanup(h);
    }
    body[len > 0 ? len : 0] = '\0';

    int total = 0;
    int n = 0;
    cJSON* root = (len > 0) ? cJSON_Parse(body) : nullptr;
    if (root != nullptr) {
        const cJSON* notes = cJSON_GetObjectItem(root, "notes");
        if (cJSON_IsArray(notes)) {
            const cJSON* it = nullptr;
            cJSON_ArrayForEach(it, notes) {
                total++;
                if (n >= 10) continue;
                const cJSON* kd = cJSON_GetObjectItem(it, "kind");
                bool voice = cJSON_IsString(kd) && strcmp(kd->valuestring, "voice") == 0;
                const cJSON* ct = cJSON_GetObjectItem(it, "ts");
                if (!cJSON_IsNumber(ct)) continue;
                s_ents[n] = IdeaEnt{};
                IdeaEnt& e = s_ents[n];
                double tv = ct->valuedouble;
                if (tv > 1e12) tv /= 1000.0;   // ts 单位不一致: voice=ms text=秒
                e.ts = (uint32_t)tv;
                e.voice = voice;
                const cJSON* du = cJSON_GetObjectItem(it, "dur");
                e.dur = cJSON_IsNumber(du) ? du->valueint : 0;
                const cJSON* tx = cJSON_GetObjectItem(it, "text");
                if (cJSON_IsString(tx)) snprintf(e.text, sizeof(e.text), "%.56s", tx->valuestring);
                const cJSON* ii = cJSON_GetObjectItem(it, "id");
                if (cJSON_IsString(ii)) snprintf(e.id, sizeof(e.id), "%s", ii->valuestring);
                const cJSON* vc = cJSON_GetObjectItem(it, "vct");
                e.playable = voice && cJSON_IsString(vc) &&
                             strncmp(vc->valuestring, "audio/wav", 9) == 0;
                n++;
            }
        }
        cJSON_Delete(root);
    }
    {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        s_ent_n = n;
        s_count = total;
        s_status[0] = '\0';
        if (n == 0 && len == 0) snprintf(s_status, sizeof(s_status), "拉取失败");
    }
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
    lv_obj_align(status_label_, LV_ALIGN_TOP_MID, 0, 8);

    // 记录列表边框容器
    box_ = lv_obj_create(root_);
    if (box_ == nullptr) { fail(); return; }
    lv_obj_set_size(box_, 216, 204);
    lv_obj_set_pos(box_, 12, 34);
    lv_obj_set_style_bg_opa(box_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(box_, lv_color_hex(C_DIM), 0);
    lv_obj_set_style_border_width(box_, 1, 0);
    lv_obj_set_style_radius(box_, 6, 0);
    lv_obj_set_style_pad_all(box_, 0, 0);
    lv_obj_set_scrollbar_mode(box_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(box_, LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < kMaxRows; i++) {
        rows_[i] = lv_label_create(box_);
        if (rows_[i] == nullptr) { fail(); return; }
        lv_obj_set_size(rows_[i], 208, 20);
        lv_obj_set_pos(rows_[i], 4, 4 + i * 20);
        lv_label_set_long_mode(rows_[i], LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_font(rows_[i], &font_home_cn_16, 0);
        lv_obj_set_style_text_color(rows_[i], lv_color_hex(C_DIM), 0);
        lv_label_set_text(rows_[i], "");
    }

    hint_label_ = lv_label_create(root_);
    if (hint_label_ == nullptr) { fail(); return; }
    lv_obj_set_style_text_font(hint_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(hint_label_, lv_color_hex(C_DIM), 0);
    lv_label_set_text(hint_label_, "双击OK 录 · OK 播 · 长按下 删");
    lv_obj_align(hint_label_, LV_ALIGN_BOTTOM_MID, 0, -6);

    // 对象重建:显示缓存清零,首个 RefreshUi 重发全部文本
    s_last_status[0] = '\0';
    s_last_hint[0] = '\0';
    memset(s_last_rows, 0, sizeof(s_last_rows));
    s_last_sel = -1;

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
    status_label_ = box_ = hint_label_ = nullptr;
    for (int i = 0; i < kMaxRows; i++) rows_[i] = nullptr;
}

void IdeaApp::RefreshUi() {
    if (root_ == nullptr || status_label_ == nullptr) return;

    char status[128];
    char extra[96];
    int cnt;
    int st = s_state.load();
    {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        cnt = s_count;
        snprintf(extra, sizeof(extra), "%s", s_status);
    }
    if (st == 1) {
        snprintf(status, sizeof(status), "录音中 %d/%ds", s_rec_sec.load(), s_rec_plan.load());
    } else if (st == 2) {
        snprintf(status, sizeof(status), "保存中…");
    } else if (st == 3) {
        snprintf(status, sizeof(status), "播放中… OK 停止");
    } else if (extra[0] != '\0') {
        snprintf(status, sizeof(status), "%s", extra);
    } else if (s_failed.load()) {
        snprintf(status, sizeof(status), "上次操作失败 · OK 重试");
    } else if (cnt < 0) {
        snprintf(status, sizeof(status), "想法 · 拉取中");
    } else {
        snprintf(status, sizeof(status), "想法 %d 条 · 录%dS", cnt, s_rec_plan.load());
    }
    if (s_need_fetch.exchange(false)) {
        if (!s_fetching.load() && st != 1 && st != 2 && st != 3) {
            s_fetching.store(true);
            if (xTaskCreate(IdeaFetchTask, "idea_fetch", 8192, nullptr, 1, nullptr) != pdPASS) {
                s_fetching.store(false);
                s_need_fetch.store(true);
            }
        } else {
            s_need_fetch.store(true);
        }
    }

    if (strcmp(status, s_last_status) != 0) {
        lv_label_set_text(status_label_, status);
        snprintf(s_last_status, sizeof(s_last_status), "%s", status);
    }

    // 底部提示随状态变:录音/播放中说明该做什么
    // (宽度吃紧:空闲态提示保持 ~190px,时长档放顶部状态行)
    if (hint_label_ != nullptr) {
        char hint[64];
        if (st == 1) {
            snprintf(hint, sizeof(hint), "再双击OK 结束上传");
        } else if (st == 2) {
            snprintf(hint, sizeof(hint), "上传中…");
        } else if (st == 3) {
            snprintf(hint, sizeof(hint), "OK 停止播放");
        } else {
            snprintf(hint, sizeof(hint), "双击OK 录 · OK 播 · 长按下 删");
        }
        if (strcmp(hint, s_last_hint) != 0) {
            lv_label_set_text(hint_label_, hint);
            snprintf(s_last_hint, sizeof(s_last_hint), "%s", hint);
        }
    }

    // 行渲染:条目(拷贝自 ui_mu)
    int ent_n;
    IdeaEnt ents[10];
    {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        ent_n = s_ent_n;
        memcpy(ents, s_ents, sizeof(ents));
    }
    if (sel_ > ent_n - 1) sel_ = ent_n - 1;

    char line[96];
    for (int i = 0; i < kMaxRows; i++) {
        if (rows_[i] == nullptr) continue;
        {
            int e = i;
            if (e < ent_n) {
                struct tm tm_info;
                time_t tt = (time_t)ents[e].ts;
                localtime_r(&tt, &tm_info);
                char tbuf[16];
                snprintf(tbuf, sizeof(tbuf), "%02u-%02u %02u:%02u",
                         (unsigned)(tm_info.tm_mon + 1), (unsigned)tm_info.tm_mday,
                         (unsigned)tm_info.tm_hour, (unsigned)tm_info.tm_min);
                if (ents[e].voice) {
                    snprintf(line, sizeof(line), "%s [语音%ds]%s",
                             tbuf, ents[e].dur, ents[e].playable ? "" : "*");
                } else {
                    char snippet[40];
                    snprintf(snippet, sizeof(snippet), "%.32s", ents[e].text);
                    int bl = (int)strlen(snippet);
                    while (bl > 0 && ((unsigned char)snippet[bl] & 0xC0) == 0x80) bl--;
                    snippet[bl] = '\0';
                    snprintf(line, sizeof(line), "%s %s", tbuf, snippet[0] ? snippet : "(空)");
                }
            } else {
                line[0] = '\0';
            }
        }
        if (strcmp(line, s_last_rows[i]) != 0) {
            lv_label_set_text(rows_[i], line);
            snprintf(s_last_rows[i], sizeof(s_last_rows[i]), "%s", line);
        }
        // 选中态颜色(仅选择变化时重上色,防每 tick 无效重绘)
        if (sel_ != s_last_sel) {
            lv_obj_set_style_text_color(rows_[i],
                lv_color_hex(i == sel_ ? C_FG : C_DIM), 0);
        }
    }
    if (sel_ != s_last_sel) s_last_sel = sel_;
}

void IdeaApp::StartSession() {
    Board::GetInstance().GetDisplay()->ReleaseCachesForMemory();
    Application::GetInstance().ResetProtocol();
    Application::GetInstance().GetAudioService().ReleaseRadioMemory();
    AudioService::SetInputTap(&IdeaMicTap);
    if (s_ring == nullptr) {
        int free_now = (int)heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
        s_ring = (free_now - kRingCap >= 10240) ? (uint8_t*)malloc(kRingCap) : nullptr;
    }
    RingClear();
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
    g_idea_recording.store(false);
    s_play_stop.store(true);
    Board::GetInstance().GetAudioCodec()->SetInputGain(s_saved_in_gain);
    s_stop.store(true);
    s_rec_stop.store(true);
    s_state.store(0);
    if (restore_timer_ != nullptr) return;
    restore_timer_ = lv_timer_create([](lv_timer_t* t) {
        IdeaApp& app = IdeaApp::Get();
        if (s_rec_alive.load() || s_play_alive.load() || s_del_alive.load()) return;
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
    s_stop.store(false);
    s_play_stop.store(false);
    StartSession();
    s_need_fetch.store(true);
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
        status_label_ = box_ = hint_label_ = nullptr;
        for (int i = 0; i < kMaxRows; i++) rows_[i] = nullptr;
        lvgl_port_unlock();
    }
}

void IdeaApp::HandleKey(int key) {
    if (!active_ || root_ == nullptr) return;
    int st = s_state.load();
    switch (key) {
        case 0:   // UP:上一条(录音/播放中冻结)
            if (st == 1 || st == 3) break;
            if (sel_ > 0) sel_--;
            break;
        case 7:   // UP 长按:轮换录音时长
            if (st != 0) break;
            {
                int cur = 0;
                for (int i = 0; i < kDurN; i++)
                    if (kDurOpts[i] == s_rec_plan.load()) cur = i;
                s_rec_plan.store(kDurOpts[(cur + 1) % kDurN]);
            }
            break;
        case 1:   // DOWN:下一条
            if (st == 1 || st == 3) break;
            {
                std::lock_guard<std::mutex> lk(s_ui_mu);
                if (sel_ < s_ent_n - 1) sel_++;
            }
            break;
        case 2:   // OK:播放中=停止;录音中=停止(上传);语音行=播放;文字行=无
            if (st == 3) {
                s_play_stop.store(true);
                break;
            }
            if (st == 1) {
                s_rec_stop.store(true);
                break;
            }
            if (st == 2) break;   // 保存中
            {
                bool play_ok = false;
                char idbuf[20];
                {
                    std::lock_guard<std::mutex> lk(s_ui_mu);
                    if (sel_ < s_ent_n) {
                        const IdeaEnt& e = s_ents[sel_];
                        if (e.voice && e.playable) {
                            snprintf(idbuf, sizeof(idbuf), "%s", e.id);
                            play_ok = true;
                        } else if (e.voice) {
                            snprintf(s_status, sizeof(s_status), "该格式不支持播放");
                        }
                    }
                }
                if (play_ok && !s_play_alive.load()) {
                    char* id = strdup(idbuf);
                    s_play_stop.store(false);
                    s_play_alive.store(true);
                    s_state.store(3);
                    ESP_LOGI(TAG, "play start: id=%s", id);
                    TaskHandle_t th = nullptr;
                    if (xTaskCreate(IdeaPlayTask, "idea_play", 8192, id, 1, &th) != pdPASS) {
                        ESP_LOGW(TAG, "play create fail (largest=%u), retry 300ms",
                                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
                        vTaskDelay(pdMS_TO_TICKS(300));
                        if (xTaskCreate(IdeaPlayTask, "idea_play", 8192, id, 1, &th) != pdPASS) {
                            ESP_LOGE(TAG, "play create fail x2");
                            free(id);
                            s_play_alive.store(false);
                            s_state.store(0);
                        }
                    }
                    (void)th;
                }
            }
            break;
        case 5: { // DOWN 长按:删除选中条目
            if (st != 0) break;
            char idbuf[20];
            bool del_ok = false;
            {
                std::lock_guard<std::mutex> lk(s_ui_mu);
                if (sel_ < s_ent_n) {
                    snprintf(idbuf, sizeof(idbuf), "%s", s_ents[sel_].id);
                    del_ok = true;
                }
            }
            if (del_ok && !s_del_alive.load()) {
                char* id = strdup(idbuf);
                s_del_alive.store(true);
                {
                    std::lock_guard<std::mutex> lk(s_ui_mu);
                    snprintf(s_status, sizeof(s_status), "删除中…");
                }
                if (xTaskCreate(IdeaDelTask, "idea_del", 6144, id, 1, nullptr) != pdPASS) {
                    free(id);
                    s_del_alive.store(false);
                }
            }
            break;
        }
        case 6: { // 双击 OK:录音开始/停止(任意行;先停播放)
            if (st == 1) {
                s_rec_stop.store(true);   // 停止录音(上传)
                break;
            }
            if (st == 3) s_play_stop.store(true);   // 双击时先停试播
            if (st == 2) break;   // 保存中
            if (s_ring == nullptr) {
                StartSession();
                if (s_ring == nullptr) break;
            }
            TaskHandle_t rec_th = nullptr;
            if (xTaskCreate(IdeaRecTask, "idea_rec", 8192, nullptr, 2, &rec_th) != pdPASS) {
                ESP_LOGW(TAG, "rec create fail (largest=%u), retry 300ms",
                         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
                vTaskDelay(pdMS_TO_TICKS(300));
                if (xTaskCreate(IdeaRecTask, "idea_rec", 8192, nullptr, 2, &rec_th) != pdPASS) {
                    ESP_LOGE(TAG, "rec create fail x2");
                    break;
                }
            }
            (void)rec_th;
            s_rec_alive.store(true);
            s_state.store(1);
            s_rec_stop.store(false);
            s_rec_sec.store(0);
            s_failed.store(false);
            RingClear();
            g_idea_recording.store(true);
            Application::GetInstance().GetAudioService().ForceInputActive(true);
            {
                auto* codec = Board::GetInstance().GetAudioCodec();
                s_saved_in_gain = codec->input_gain();
                codec->SetInputGain(42.0f);   // 30→42: 语音 memo 电平
            }
            break;
        }
        default:
            break;
    }
}
