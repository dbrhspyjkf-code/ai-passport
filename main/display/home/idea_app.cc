// idea_app.cc —— 想法(ECS noteserver;列表选择/流式播放/录音上传/删除)。
//
// C3 资源纪律:
//   - 录音: mic tap → 毛刺消隐(20ms 延迟线)→ 8KB 环 → 8KB staging 攒满整段写
//     (≥MSS 序列绕开 Nagle 小包停滞);raw PCM 分段定长 POST 到 Pi 上传中转
//     (明文 LAN,每段 5s),Pi 拼接后包 WAV 头转投 noteserver;不限时,录到
//     再按为止,上限 160s(ECS 单条 5MB)
//   - 播放: Pi 回放中转 GET → codec->OutputData(I2S 阻塞节流),仅
//     audio/wav 可播
//   - 删除: DELETE /v1/notes/<id>(设备直连 ECS)
//   - 会话期 ResetProtocol 拆小智协议;退出后 RequestProtocolRestore,
//     Application 主任务等本 APP 任务退净后重建(不在 APP 里挂定时器——
//     Destroy 会清本 APP 的定时器,恢复跟着一起丢)
//
// 按键: UP/DOWN 选行;OK=语音行 播放/停止;双击 OK=录音开始/结束;
//       长按 DOWN=删除选中;长按 OK=退出(全局惯例)

#include "idea_app.h"
#include "idea_ca.h"
#include "idea_token.h"
#include "theme.h"
#include "application.h"
#include "board.h"
#include "display.h"
#include "idle_dim.h"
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
LV_FONT_DECLARE(font_osd_digits_22);     // OSD 计时数字(0-9 与冒号,22px 抗锯齿)

#define TAG "idea"

#define C_BG theme::bg()
#define C_FG theme::fg()
#define C_DIM theme::dim()

static constexpr const char* kIdeaBase = "https://oneapp.apisz.top";
static constexpr int kSampleRate = 16000;
static constexpr size_t kRingCap = 8192;             // 2 的幂;256ms(上限)
// 实际容量:堆最大连续块常只有 ~8-9K(2026-12-06 实测:free 36K 但 largest
// 7936,8192 就差 256B 分不到 → "内存不足")。4096=128ms,对 10ms 一块的
// tap 和 5s 一段的上传绰绰有余
static size_t s_ring_cap = kRingCap;
// 录音分段上传:每段定长(=Content-Length);上限=ECS 单条语音 5MB
static constexpr size_t kSegBytes = (size_t)kSampleRate * 5 * 2;          // 5s
static constexpr int kRecMaxSec = 160;
static constexpr size_t kRecMaxBytes = (size_t)kSampleRate * kRecMaxSec * 2;
static constexpr size_t kSilBytes = (size_t)kSampleRate / 2 * 2;          // 500ms 静音占位
static constexpr size_t kMinBytes = (size_t)kSampleRate / 5 * 2;          // 短于 0.2s 不保存

// ── 会话状态 ──
static std::atomic<bool> s_stop{false};          // app 退出信号
static std::atomic<int> s_state{0};              // 0 空闲 1 录音 2 保存 3 播放
static std::atomic<int> s_rec_sec{0};
static std::atomic<bool> s_rec_stop{false};
static std::atomic<bool> s_failed{false};
static std::atomic<bool> s_fetching{false};
static std::atomic<bool> s_need_fetch{false};
static std::atomic<bool> s_rec_alive{false};     // 录音任务存活
static std::atomic<bool> s_play_alive{false};
static std::atomic<bool> s_del_alive{false};
static std::atomic<bool> s_play_stop{false};
static std::atomic<bool> s_playing{false};
static std::atomic<uint32_t> s_rec_gen{0};        // 录音代际:僵尸任务不得碰共享状态
static std::atomic<uint32_t> s_upload_start{0};   // 进入"上传中"的时刻(卡死提示用)
static std::atomic<bool> s_mic_dead{false};       // 看门狗判定麦克风无数据
static std::atomic<uint32_t> s_play_bytes{0};   // 已喂 codec 的字节数(播放进度)
static std::atomic<uint32_t> s_play_total{0};   // 总字节数(=条目 dur×32000,近似)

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
    bool playable = false;   // 语音条目恒可播(Pi 中转 ffmpeg 转码)
    int dur = 0;
    uint32_t ts = 0;
    char id[20];
    char text[64];
    char* full = nullptr;    // 文字条目全文(堆,fetch 换代时释放);查看 OSD 用
};
static IdeaEnt s_ents[IdeaApp::kMaxEnts];
static int s_ent_n = 0;
static char s_status[96];        // 任务侧状态文本(删除/格式提示等)
static int s_count = -1;
static float s_saved_in_gain = 30.0f;

// RefreshUi 的"上次已显示"缓存:Create 重建对象后必须清零,否则新标签
// 遇到与缓存相同的文本不会重发
static char s_last_status[128];
static char s_last_hint[64];
static char s_last_rows[IdeaApp::kViewRows][96];
static bool s_row_shown[IdeaApp::kViewRows] = {};
static int s_last_sel = -1;
static int s_last_top = -1;
static int s_last_osd_sec = -1;         // OSD 计时上次显示值
static bool s_last_osd_flash = false;   // OSD 红边闪烁相位
static int s_last_play_sec = -1;        // 播放 OSD 计时上次显示值
static bool s_last_play_flash = false;  // 播放绿边闪烁相位
static int s_last_play_pct = -1;        // 播放进度条上次值(千分比)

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
    if (s_ring_cap - used < len) {   // 满:丢新
        s_tap_drop.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    size_t pos = s_head & (s_ring_cap - 1);
    size_t first = s_ring_cap - pos;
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
    size_t pos = s_tail & (s_ring_cap - 1);
    size_t first = s_ring_cap - pos;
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

// 录音环:会话需要时才分配,容量阶梯 8192→4096(掩码运算要求 2 的幂)。
// 留 10K 余量给任务栈和 HTTP 客户端。分不到返回 false 由调用方提示。
static bool EnsureRing() {
    std::lock_guard<std::mutex> lk(s_ring_mu);
    if (s_ring != nullptr) return true;
    int free_now = (int)heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    for (size_t cap : {kRingCap, (size_t)4096}) {
        if (free_now - (int)cap < 10240) continue;
        s_ring = (uint8_t*)malloc(cap);
        if (s_ring != nullptr) {
            s_ring_cap = cap;
            ESP_LOGI(TAG, "rec ring %uB (free=%u largest=%u)", (unsigned)cap,
                     (unsigned)free_now,
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
            return true;
        }
    }
    return false;
}

// ── 录音+上传任务 ──
// 不限时:录到用户再按(或到上限)为止。ECS/Pi 都只收定长 body,所以分段:
// 每段 5s、Content-Length=段长,段间重连期间环(8KB=256ms)兜住;停录后把
// 末段补零凑满,再用空请求 final=1 让 Pi 拼接(并裁掉补的零)入库。
//
// ⚠ 任何出口都必须关采集(ForceInputActive(false)):读麦任务优先级 8,Read
// 持 codec 内部锁做阻塞 DMA 读,几乎不放锁;之后播放任务(优先级 1)的
// EnableOutput 永远拿不到锁 → "播放中按 OK 没反应"(2026-12-05 实锤:录满
// 不手停时循环因字节发完先退出,没走到关采集)
static void IdeaRecTask(void* arg) {
    const uint32_t my_gen = s_rec_gen.load();
    // 大缓冲用堆、任务内生命周期:函数级 static 会常驻 .bss,合体固件
    // 开机激活低谷(最小 0.5K)经不起。zero 只需 512B(填零按块写);
    // stage 阶梯 6144/4096——碎片堆 largest 常 ~7.7K,两块 8000 拿不出
    // (=用户见到的"录音内存不足",2026-12-05)
    uint8_t* zero = (uint8_t*)calloc(1, 512);
    uint8_t* stage = (uint8_t*)malloc(6144);
    size_t stage_cap = 6144;
    if (stage == nullptr) {
        stage = (uint8_t*)malloc(4096);
        stage_cap = 4096;
    }
    if (zero == nullptr || stage == nullptr) {
        free(zero);
        free(stage);
        ESP_LOGE(TAG, "rec buffers alloc failed");
        {
            std::lock_guard<std::mutex> lk(s_ui_mu);
            snprintf(s_status, sizeof(s_status), "内存不足");
        }   // 锁先释放再删任务(泄漏教训同 fetch)
        s_state.store(0);
        s_rec_alive.store(false);
        vTaskDelete(nullptr);
        return;
    }
    // 开麦前先让省电切换落定:启动瞬间"PS 切换+I2S 启动+I2C 增益"叠在
    // 同一毫秒,曾把 WiFi 发送通路(SYN 全部 15s 无应答)和 RX DMA 一起
    // 打死(2026-12-06 对话+播放后录音实锤)。开麦/增益挪进本任务,
    // ForceInputActive 由这里发起——输入任务读麦才真正开始。
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    vTaskDelay(pdMS_TO_TICKS(300));
    Application::GetInstance().GetAudioService().ForceInputActive(true);
    Board::GetInstance().GetAudioCodec()->SetInputGain(42.0f);   // memo 电平
    const uint32_t rec_start_ms = now_ms();
    char base_url[160];
    unsigned char rid[6];
    esp_fill_random(rid, sizeof(rid));   // id 须匹配服务端 ^[0-9a-f]{6,32}$
    // 走 Pi 上传中转(明文 LAN):设备直连 ECS 两条路都坑——chunked 被
    // noteserver 拒(400 not audio),TLS 8K 缓冲收不了大包
    snprintf(base_url, sizeof(base_url),
             "http://192.168.1.200:8766/api/idea/voice-relay-upload"
             "?id=%02x%02x%02x%02x%02x%02x&cat=idea",
             rid[0], rid[1], rid[2], rid[3], rid[4], rid[5]);

    s_failed.store(true);
    s_tap_bytes.store(0);
    s_tap_drop.store(0);
    // 录音期关 WiFi 省电:MAX_MODEM 下下行 TCP ACK 要等信标醒才收,而一次
    // 8000B 写 > 5760 发送窗,尾巴要等 ACK 才能发——写阻塞期间环一直在涨
    // (PS 切换已在任务开头完成并错峰 300ms)
    esp_http_client_handle_t client = nullptr;
    int part = 0;              // 当前段号
    size_t seg_sent = 0;       // 当前段已发(段 0 含静音占位)
    size_t captured = 0;       // 已采音频字节(不含静音占位)
    uint32_t wmax = 0;         // 最长一次 socket 写耗时(诊断:写阻塞=环涨)

    // kind: 0=数据段(定长) 1=末段(空请求,Pi 拼接入库) 2=放弃(空请求,Pi 删临时文件)
    auto open_part = [&](int kind) -> bool {
        char url[192];
        snprintf(url, sizeof(url), "%s&part=%d&final=%d&abort=%d", base_url, part,
                 kind == 1 ? 1 : 0, kind == 2 ? 1 : 0);
        esp_http_client_config_t cfg = {};
        cfg.url = url;
        cfg.method = HTTP_METHOD_POST;
        cfg.buffer_size = 1024;
        cfg.buffer_size_tx = 512;
        cfg.timeout_ms = 15000;
        client = esp_http_client_init(&cfg);
        if (client == nullptr) {
            ESP_LOGE(TAG, "http init failed");
            return false;
        }
        esp_http_client_set_header(client, "Content-Type", "application/octet-stream");
        // 定长 body:字节数必须与承诺严格一致,否则 Pi aiohttp 把多出的尾巴
        // 当"下一请求"→ 400+复位。末段/放弃是空请求(Content-Length: 0)
        if (esp_http_client_open(client, kind == 0 ? (int)kSegBytes : 0) != ESP_OK) {
            ESP_LOGE(TAG, "open part %d failed", part);
            return false;
        }
        return true;
    };
    auto close_part = [&]() -> int {
        if (client == nullptr) return 0;
        esp_http_client_fetch_headers(client);
        int st = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
        client = nullptr;
        return st;
    };
    // 跨段发送:当前段写满即关段(Pi 落盘回 200)、开下一段
    auto send = [&](const uint8_t* p, size_t n) -> bool {
        while (n > 0) {
            if (client == nullptr && !open_part(0)) return false;
            size_t room = kSegBytes - seg_sent;
            size_t take = n < room ? n : room;
            if (take > 0) {
                uint32_t wt = now_ms();
                int w = esp_http_client_write(client, (const char*)p, (int)take);
                if (now_ms() - wt > wmax) wmax = now_ms() - wt;
                if (w < 0) {
                    ESP_LOGE(TAG, "write failed (part %d, %uB in)", part, (unsigned)seg_sent);
                    return false;
                }
                p += take;
                n -= take;
                seg_sent += take;
            }
            if (seg_sent == kSegBytes) {
                int st = close_part();
                if (st != 200) {
                    ESP_LOGE(TAG, "part %d ack %d", part, st);
                    return false;
                }
                part++;
                seg_sent = 0;
            }
        }
        return true;
    };

    // 录完/出错的统一流程;返回末段 HTTP 状态(0=失败)
    auto run = [&]() -> int {
        if (!open_part(0)) return 0;
        // 段 0 起手 500ms 静音占位(丢麦克风冷启动 DC 冲击;期间清环弃采)
        for (size_t sent = 0; sent < kSilBytes; sent += 512) {
            if (!send(zero, kSilBytes - sent < 512 ? kSilBytes - sent : (size_t)512)) return 0;
            RingClear();
            vTaskDelay(pdMS_TO_TICKS(10));
        }

        size_t slen = 0;
        int last_sec = -1;
        bool early = false;    // 采集结束(停录/到上限)
        uint32_t last_tap_ms = now_ms();
        size_t last_tap = 0;
        while (!s_stop.load()) {
            if (!early && (s_rec_stop.load() || captured >= kRecMaxBytes - kSilBytes)) {
                early = true;
                if (s_rec_gen.load() == my_gen) {   // 僵尸任务不得关新录音的麦
                    g_idea_recording.store(false);
                    Application::GetInstance().GetAudioService().ForceInputActive(false);
                }
                ESP_LOGI(TAG, "capture end (stop=%d) %us tap=%u", (int)s_rec_stop.load(),
                         (unsigned)(captured / ((size_t)kSampleRate * 2)),
                         (unsigned)s_tap_bytes.load());
            }
            // 麦克风看门狗:tap 字节 5s 零增长=读麦通路死了(RX DMA 僵死/
            // 输入任务卡死)。中止并提示,不吊着用户等"上传中"
            size_t tb = s_tap_bytes.load();
            if (tb != last_tap) {
                last_tap = tb;
                last_tap_ms = now_ms();
            } else if (!early && now_ms() - last_tap_ms > 5000 &&
                       now_ms() - rec_start_ms > 5000) {
                s_mic_dead.store(true);
                s_rec_stop.store(true);   // 走正常收尾:太短则 Pi 丢弃
                ESP_LOGE(TAG, "mic dead: tap frozen 5s (captured=%u)", (unsigned)captured);
            }
            size_t got = RingPop(stage + slen, stage_cap - slen);
            if (got) {
                slen += got;
                captured += got;
            }
            if (slen == stage_cap) {
                if (!send(stage, slen)) return 0;
                slen = 0;
                continue;
            }
            if (early) break;   // 环里剩的(不足 8KB)已在 stage
            if (got == 0) vTaskDelay(pdMS_TO_TICKS(10));
            int sec = (int)(captured / ((size_t)kSampleRate * 2));
            if (sec != last_sec) {
                last_sec = sec;
                s_rec_sec.store(sec);
                IdleDim::Get().Notify();   // 录音期间不算闲置(OSD 常亮)
            }
        }
        if (!early) return 0;   // 只有 app 退出(s_stop)会走到:放弃,不入库

        s_upload_start.store(now_ms());
        s_state.store(2);   // 上传中
        // 尾包 + 末段补零凑定长(保证每段都与承诺等长) → 太短则让 Pi 丢弃
        // (abort=1),否则空请求 final=1 让 Pi 裁掉补零后拼接入库
        if (!send(stage, slen)) return 0;
        // zero 缓冲只有 8KB:补零必须分块,否则 send 会越过缓冲读内存
        while (seg_sent > 0) {
            size_t n = kSegBytes - seg_sent;
            if (n > 512) n = 512;
            if (!send(zero, n)) return 0;
        }
        if (!open_part(captured < kMinBytes ? 2 : 1)) return 0;
        return close_part();
    };

    int status = run();
    if (client != nullptr) {
        esp_http_client_cleanup(client);   // 失败/退出留下的半截连接
    }
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    // 诊断行:drops=环满丢块(每块 10ms) max_write=最长一次写耗时 glitches=消隐的毛刺段数
    bool too_short = captured < kMinBytes;
    ESP_LOGI(TAG, "rec done: status=%d %us parts=%d tap_bytes=%u drops=%u max_write=%lums glitches=%u",
             status, (unsigned)(captured / ((size_t)kSampleRate * 2)), part,
             (unsigned)s_tap_bytes.load(), (unsigned)s_tap_drop.load(),
             (unsigned long)wmax, (unsigned)s_glitch_cnt.load());
    bool stale = s_rec_gen.load() != my_gen;   // 被代际保护判为僵尸:不碰共享状态
    if (stale) {
        ESP_LOGW(TAG, "rec task stale (gen %u), exit quietly", my_gen);
    } else if (s_mic_dead.load()) {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        snprintf(s_status, sizeof(s_status), "麦克风无数据,请重试");
        s_failed.store(false);
    } else if (too_short) {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        snprintf(s_status, sizeof(s_status), "太短,未保存");
        s_failed.store(false);
    } else if (status == 200) {
        s_failed.store(false);
        s_need_fetch.store(true);
        ESP_LOGI(TAG, "voice uploaded (%us, %u bytes)", (unsigned)(captured / ((size_t)kSampleRate * 2)),
                 (unsigned)captured);
    } else {
        ESP_LOGE(TAG, "upload failed status=%d part=%d", status, part);
    }
    if (!stale) {
        Board::GetInstance().GetAudioCodec()->SetInputGain(s_saved_in_gain);
        // 兜底:任何出口都不许让麦克风常开(见文件头 ⚠)
        g_idea_recording.store(false);
        Application::GetInstance().GetAudioService().ForceInputActive(false);
        s_state.store(0);
        s_rec_alive.store(false);
    }
    free(zero);
    free(stage);
    vTaskDelete(nullptr);
}

struct PlayArgs { char id[20]; int dur_s; };   // heap 拷贝,任务负责释放

static void PlayFinish(esp_http_client_handle_t client, PlayArgs* pa, bool failed);

// ── 播放任务(流式下载 → codec 直写,radio 模式) ──
// 走 Pi 中转(明文 LAN):设备 TLS 缓冲 8K 收不了 ECS 16K TLS 记录,
// 大文件下载中途断——Pi 全速拉 ECS 后转喂(部署见 Pi main.py voice-relay)

static void IdeaPlayTask(void* arg) {
    PlayArgs* pa = (PlayArgs*)arg;
    char url[128];
    snprintf(url, sizeof(url),
             "http://192.168.1.200:8766/api/idea/voice-relay?id=%s", pa->id);
    s_play_bytes.store(0);
    s_play_total.store(pa->dur_s > 0 ? (uint32_t)pa->dur_s * kSampleRate * 2 : 0);

    // 播放开始即清失败标志:状态行已无"播放中"分支,入口置 true 会立即
    // 显示"上次操作失败"(v2 遗留;真正失败由 PlayFinish 按结果置位)
    s_failed.store(false);
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.buffer_size = 2048;
    cfg.timeout_ms = 4000;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        ESP_LOGE(TAG, "play init failed");
        PlayFinish(client, pa, true);
        return;
    }
    esp_err_t oerr = esp_http_client_open(client, 0);
    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (oerr != ESP_OK || status != 200) {
        ESP_LOGE(TAG, "play open failed: %s status=%d", esp_err_to_name(oerr), status);
        PlayFinish(client, pa, true);
        return;
    }

    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    codec->EnableOutput(true);
    static uint8_t buf[2048];
    size_t skipped = 0;      // 跳过 WAV 头
    bool riff_ok = false;    // 直连回退可能拿到未转码流:首块校验 RIFF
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
        if (!riff_ok) {
            riff_ok = n >= 4 && buf[0] == 'R' && buf[1] == 'I' &&
                      buf[2] == 'F' && buf[3] == 'F';
            if (!riff_ok) {
                ESP_LOGE(TAG, "play: stream is not WAV (direct fallback)");
                failed = true;
                break;
            }
        }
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
            s_play_bytes.fetch_add((uint32_t)(take * 2), std::memory_order_relaxed);
            Application::GetInstance().GetAudioService().NotifyExternalOutput();
            p += take;
            samples -= take;
        }
    }
    PlayFinish(client, pa, failed);
}

// 播放收尾(所有出口共用):回收连接+按结果清/置失败标志+放行下一次播放。
// s_play_alive 必须清零——不清则第二条永远点不响、退出后协议也永不重建
static void PlayFinish(esp_http_client_handle_t client, PlayArgs* pa, bool failed) {
    if (client != nullptr) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    free(pa);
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
    int st = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        bool via_pi = attempt == 0;   // Pi 明文代理优先(理由见 fetch)
        char url[128];
        if (via_pi) {
            snprintf(url, sizeof(url), "http://192.168.1.200:8766/api/idea/note/%s", id);
        } else {
            snprintf(url, sizeof(url), "%s/v1/notes/%s", kIdeaBase, id);
        }
        esp_http_client_config_t cfg = {};
        cfg.url = url;
        cfg.method = HTTP_METHOD_DELETE;
        cfg.timeout_ms = 8000;
        cfg.buffer_size = 1024;
        cfg.cert_pem = via_pi ? nullptr : kIdeaCACert;
        esp_http_client_handle_t h = esp_http_client_init(&cfg);
        if (!h) continue;
        ApplyAuth(h);
        if (esp_http_client_open(h, 0) == ESP_OK) {
            esp_http_client_fetch_headers(h);
            st = esp_http_client_get_status_code(h);
        }
        esp_http_client_close(h);
        esp_http_client_cleanup(h);
        if (st == 200 || st == 404) break;
        vTaskDelay(pdMS_TO_TICKS(200));   // 回退直连前稍缓
    }
    ESP_LOGI(TAG, "delete %s -> %d", id, st);
    {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        snprintf(s_status, sizeof(s_status), st == 200 || st == 404
                     ? "已删除" : "删除失败(%d)", st);
    }
    if (st == 200 || st == 404) s_need_fetch.store(true);
    free(id);
    s_del_alive.store(false);
    vTaskDelete(nullptr);
}

// ── 列表拉取任务 ──
static void IdeaFetchTask(void* arg) {
    s_fetching.store(true);
    const bool pi_only = (arg != nullptr);   // 6144 栈:TLS 握手放不下,只走 Pi 代理
    if (!TokenReady()) {
        {
            std::lock_guard<std::mutex> lk(s_ui_mu);
            snprintf(s_status, sizeof(s_status), "未配置 token");
            s_count = -2;
            s_fetching.store(false);
        }   // ⚠ 锁必须先释放再 vTaskDelete:任务删除不跑栈对象析构,
        vTaskDelete(nullptr);   // 锁内删除=锁永久泄漏(48bb198 冻结实锤)
        return;
    }
    // 等协议真拆完再动大块——ResetProtocol 是投递到主任务的,不是同步的;
    // 进 APP 那一刻(StartSession)协议多半还占着 20 多 K。录音环这时候
    // 还没分到的话也趁现在补上(通常几十 ms 就拆完,最多等 3s)。
    for (int w = 0; w < 60 && !s_stop.load() &&
                     !Application::GetInstance().ProtocolReleased();
         ++w) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    EnsureRing();
    // 列表带完整文字内容:长文字想法会把小缓冲撑爆(JSON 截断→解析失败→
    // 列表全空)。堆上拿 8KB(只在拉取期间占用);拿不到直接报失败,
    // 不设静态回退(4KB 常驻 bss 会压开机低谷)
    ESP_LOGD(TAG, "fetch task run: free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
    // body 缓冲降级阶梯:任务自己的 8K 栈刚从堆里拿走,最大连续块常只剩
    // ~7.7K——malloc(8192) 必失败且失败路径曾锁内 vTaskDelete(锁泄漏=冻结)
    char* body = nullptr;
    size_t body_cap = 0;
    for (size_t want : {8192U, 6144U, 4096U, 3072U, 2048U}) {
        body = (char*)malloc(want);
        if (body != nullptr) {
            body_cap = want;
            break;
        }
    }
    // 条数随缓冲缩:长文字想法的响应可到 ~3KB/20 条,小缓冲拉满必截断
    // → JSON 解析失败。缓冲越小要的条数越少(列表显示的是最新条目)。
    const char* limit;
    if (body_cap >= 6144) limit = "20";
    else if (body_cap >= 4096) limit = "12";
    else limit = "6";
    if (body == nullptr) {
        {
            std::lock_guard<std::mutex> lk(s_ui_mu);
            snprintf(s_status, sizeof(s_status), "内存不足");
            s_count = -2;
            s_fetching.store(false);
        }
        vTaskDelete(nullptr);
        return;
    }
    // TZ 已在 app_main 开机单线程阶段设置(并发 setenv 会死锁环境锁)
    // 优先 Pi 明文代理(设备 mbedtls 接收缓冲需一次拿 8K 连续内存
    // IN_CONTENT_LEN=8192,堆碎片化 largest<8192 时直连必失败,实锤
    // ESP_ERR_HTTP_CONNECT);Pi 不可达再回退直连 ECS(HTTPS+证书)
    auto http_get = [&](const char* url, const char* cert) -> int {
        // 返回:200=成功(数据在 body/len);其他=失败
        int status = 0, len = 0;
        esp_http_client_config_t cfg = {};
        cfg.url = url;
        cfg.timeout_ms = 8000;
        cfg.buffer_size = 1024;
        cfg.cert_pem = cert;
        esp_http_client_handle_t h = esp_http_client_init(&cfg);

        if (h == nullptr) {
            ESP_LOGE(TAG, "fetch: http init failed");
            return 0;
        }
        ApplyAuth(h);   // Pi 代理忽略此头,无害
        esp_err_t oerr = esp_http_client_open(h, 0);

        if (oerr == ESP_OK) {
            esp_http_client_fetch_headers(h);
            status = esp_http_client_get_status_code(h);
            if (status == 200) {
                len = esp_http_client_read(h, body, (int)(body_cap - 1));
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
        body[len > 0 ? len : 0] = '\0';
        return status;
    };
    int status = http_get(
        (std::string("http://192.168.1.200:8766/api/idea/notes?limit=") + limit).c_str(),
        nullptr);
    if (status != 200 && !pi_only) {
        std::string ecs = std::string(kIdeaBase) + "/v1/notes?limit=" + limit;
        status = http_get(ecs.c_str(), kIdeaCACert);
    }
    int len = status == 200 ? (int)strlen(body) : 0;

    int total = 0;
    int n = 0;
    IdeaEnt local[IdeaApp::kMaxEnts];   // 先解析到本地,持锁瞬间换代(含 full 指针)
    for (int i = 0; i < IdeaApp::kMaxEnts; ++i) local[i] = IdeaEnt{};
    cJSON* root = (len > 0) ? cJSON_Parse(body) : nullptr;
    if (root != nullptr) {
        const cJSON* notes = cJSON_GetObjectItem(root, "notes");
        if (cJSON_IsArray(notes)) {
            const cJSON* it = nullptr;
            cJSON_ArrayForEach(it, notes) {
                total++;
                if (n >= IdeaApp::kMaxEnts) continue;
                const cJSON* kd = cJSON_GetObjectItem(it, "kind");
                bool voice = cJSON_IsString(kd) && strcmp(kd->valuestring, "voice") == 0;
                const cJSON* ct = cJSON_GetObjectItem(it, "ts");
                if (!cJSON_IsNumber(ct)) continue;
                IdeaEnt& e = local[n];
                double tv = ct->valuedouble;
                if (tv > 1e12) tv /= 1000.0;   // ts 单位不一致: voice=ms text=秒
                e.ts = (uint32_t)tv;
                e.voice = voice;
                const cJSON* du = cJSON_GetObjectItem(it, "dur");
                e.dur = cJSON_IsNumber(du) ? du->valueint : 0;
                const cJSON* tx = cJSON_GetObjectItem(it, "text");
                if (cJSON_IsString(tx)) {
                    snprintf(e.text, sizeof(e.text), "%.56s", tx->valuestring);
                    if (!voice) {
                        // 文字条目存全文(查看 OSD);限长防长文吃光堆
                        size_t tl = strlen(tx->valuestring);
                        if (tl > 1000) tl = 1000;
                        e.full = (char*)malloc(tl + 1);
                        if (e.full != nullptr) {
                            memcpy(e.full, tx->valuestring, tl);
                            e.full[tl] = '\0';
                        }
                    }
                }
                const cJSON* ii = cJSON_GetObjectItem(it, "id");
                if (cJSON_IsString(ii)) snprintf(e.id, sizeof(e.id), "%s", ii->valuestring);
                // 所有语音条目可播:Pi 播放中转对非 wav(webm/mp3/ogg)
                // 会 ffmpeg 现场转 16k mono wav 再回设备
                e.playable = voice;
                n++;
            }
        }
        cJSON_Delete(root);
    }
    {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        for (int i = 0; i < s_ent_n && i < IdeaApp::kMaxEnts; ++i) {
            free(s_ents[i].full);   // 上一代全文
        }
        memcpy(s_ents, local, sizeof(local));
        s_ent_n = n;
        s_count = total;
        s_status[0] = '\0';
        if (n == 0 && len == 0) snprintf(s_status, sizeof(s_status), "拉取失败");
    }
    s_fetching.store(false);
    ESP_LOGI(TAG, "list fetched: %d/%d entries, %d bytes (buf %u)", n, total, len,
             (unsigned)body_cap);
    free(body);
    vTaskDelete(nullptr);
}

// ═══════════════════════ IdeaApp ══════════════════════════════

IdeaApp& IdeaApp::Get() {
    static IdeaApp instance;
    return instance;
}

void IdeaApp::Create(lv_obj_t* parent) {
    if (root_ != nullptr) return;

    // 拉取先行:fetch 任务必须在 UI 对象把堆切碎之前建好。栈档按最大块
    // 选:≥8192 才用 8192 档(全功能,含 ECS 直连回退的 TLS);否则 6144
    // Pi-only(arg=1)。**6144 优先**:Pi 明文代理是主路径,8192 栈会把
    // 唯一的大块整个吃掉,UI 一铺 largest 只剩 ~3.3K,收包缓冲 4096 就
    // 拿不到 → "内存不足"(2026-12-06 二次实锤)。收包缓冲在任务内按
    // 拿到的尺寸降档,响应条数随缓冲缩(见 IdeaFetchTask)。
    if (!s_fetching.load() && TokenReady()) {
        s_fetching.store(true);
        bool full = heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT) >= 8192;
        bool ok = full
            ? xTaskCreate(IdeaFetchTask, "idea_fetch", 8192, nullptr, 1, nullptr) == pdPASS
            : xTaskCreate(IdeaFetchTask, "idea_fetch", 6144, (void*)1, 1, nullptr) == pdPASS;
        if (!ok) s_fetching.store(false);
    }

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

    // 记录列表区:本身无框(只管定位);每条记录自己带一个框,样式同主页
    // 菜单行(224 宽、圆角 6、暗底、选中=亮色 2px 边框)。一屏 7 行,行距
    // 放宽(行高 28/间距 36)——用户反馈此前太紧凑
    box_ = lv_obj_create(root_);
    if (box_ == nullptr) { fail(); return; }
    lv_obj_set_size(box_, 224, kViewRows * 36 - 8);
    lv_obj_set_pos(box_, 8, 30);
    lv_obj_set_style_bg_opa(box_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(box_, 0, 0);
    lv_obj_set_style_radius(box_, 0, 0);
    lv_obj_set_style_pad_all(box_, 0, 0);
    lv_obj_set_scrollbar_mode(box_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(box_, LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < kViewRows; i++) {
        lv_obj_t* row = lv_obj_create(box_);
        rows_[i] = row;
        if (row == nullptr) { fail(); return; }
        lv_obj_set_size(row, 224, 28);   // 生来即终尺寸(C3 事后改尺寸不重绘)
        lv_obj_set_pos(row, 0, i * 36);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x081120), 0);
        lv_obj_set_style_border_color(row, lv_color_hex(C_DIM), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_radius(row, 6, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* lab = lv_label_create(row);
        labels_[i] = lab;
        if (lab == nullptr) { fail(); return; }
        lv_obj_set_size(lab, 200, LV_SIZE_CONTENT);
        lv_obj_align(lab, LV_ALIGN_LEFT_MID, 8, 0);   // 垂直居中于行内
        lv_label_set_long_mode(lab, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_font(lab, &font_home_cn_16, 0);
        lv_obj_set_style_text_color(lab, lv_color_hex(C_FG), 0);
        lv_label_set_text(lab, "");
        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
    }

    // 录音 OSD:屏幕中央浮层(半透明黑框,红边闪烁=录音中),MIC 图标+计时
    osd_ = lv_obj_create(root_);
    if (osd_ == nullptr) { fail(); return; }
    lv_obj_set_size(osd_, 108, 60);   // 生来即终尺寸;宽度收窄(用户反馈)
    lv_obj_align(osd_, LV_ALIGN_CENTER, 0, -10);
    lv_obj_set_style_bg_color(osd_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(osd_, LV_OPA_80, 0);
    lv_obj_set_style_border_color(osd_, lv_color_hex(0xE02020), 0);
    lv_obj_set_style_border_width(osd_, 2, 0);
    lv_obj_set_style_radius(osd_, 12, 0);
    lv_obj_set_style_pad_all(osd_, 0, 0);
    lv_obj_set_scrollbar_mode(osd_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(osd_, LV_OBJ_FLAG_SCROLLABLE);
    osd_time_ = lv_label_create(osd_);
    if (osd_time_ == nullptr) { fail(); return; }
    lv_obj_set_size(osd_time_, 56, 24);
    lv_obj_set_pos(osd_time_, 40, 18);
    lv_label_set_long_mode(osd_time_, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(osd_time_, &font_osd_digits_22, 0);
    lv_obj_set_style_text_color(osd_time_, lv_color_hex(C_FG), 0);
    lv_label_set_text(osd_time_, "0:00");
    lv_obj_t* mic = lv_image_create(osd_);
    if (mic == nullptr) { fail(); return; }
    lv_image_set_src(mic, &img_mic);
    lv_obj_set_pos(mic, 12, 18);
    lv_obj_add_flag(osd_, LV_OBJ_FLAG_HIDDEN);

    // 播放 OSD:喇叭图标(声波层 300ms 闪烁=播放动画)+计时+进度条,绿边闪
    play_osd_ = lv_obj_create(root_);
    if (play_osd_ == nullptr) { fail(); return; }
    lv_obj_set_size(play_osd_, 190, 76);
    lv_obj_align(play_osd_, LV_ALIGN_CENTER, 0, -10);
    lv_obj_set_style_bg_color(play_osd_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(play_osd_, LV_OPA_80, 0);
    lv_obj_set_style_border_color(play_osd_, lv_color_hex(0x20C060), 0);
    lv_obj_set_style_border_width(play_osd_, 2, 0);
    lv_obj_set_style_radius(play_osd_, 12, 0);
    lv_obj_set_style_pad_all(play_osd_, 0, 0);
    lv_obj_set_scrollbar_mode(play_osd_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(play_osd_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* spk = lv_image_create(play_osd_);
    if (spk == nullptr) { fail(); return; }
    lv_image_set_src(spk, &img_spk);
    lv_obj_set_pos(spk, 16, 14);
    play_wave_ = lv_image_create(play_osd_);
    if (play_wave_ == nullptr) { fail(); return; }
    lv_image_set_src(play_wave_, &img_spk_wave);
    lv_obj_set_pos(play_wave_, 16, 14);
    play_time_ = lv_label_create(play_osd_);
    if (play_time_ == nullptr) { fail(); return; }
    lv_obj_set_size(play_time_, 84, 26);
    lv_obj_set_pos(play_time_, 52, 14);
    lv_label_set_long_mode(play_time_, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(play_time_, &font_osd_digits_22, 0);
    lv_obj_set_style_text_color(play_time_, lv_color_hex(C_FG), 0);
    lv_label_set_text(play_time_, "0:00");
    play_bar_ = lv_bar_create(play_osd_);
    if (play_bar_ == nullptr) { fail(); return; }
    lv_obj_set_size(play_bar_, 162, 10);
    lv_obj_set_pos(play_bar_, 14, 54);
    lv_bar_set_range(play_bar_, 0, 1000);
    lv_bar_set_value(play_bar_, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(play_bar_, lv_color_hex(0x081120), LV_PART_MAIN);
    lv_obj_set_style_border_color(play_bar_, lv_color_hex(C_DIM), LV_PART_MAIN);
    lv_obj_set_style_border_width(play_bar_, 1, LV_PART_MAIN);
    lv_obj_set_style_pad_all(play_bar_, 1, LV_PART_MAIN);
    lv_obj_set_style_bg_color(play_bar_, lv_color_hex(0x20C060), LV_PART_INDICATOR);
    lv_obj_set_style_radius(play_bar_, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(play_bar_, 3, LV_PART_INDICATOR);
    lv_obj_add_flag(play_osd_, LV_OBJ_FLAG_HIDDEN);

    // 文字查看 OSD:半透明黑框 + 滚动容器 + 全文标签(hermes 字幕同款结构)
    view_ = lv_obj_create(root_);
    if (view_ == nullptr) { fail(); return; }
    lv_obj_set_size(view_, 224, 240);
    lv_obj_align(view_, LV_ALIGN_CENTER, 0, -6);
    lv_obj_set_style_bg_color(view_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(view_, LV_OPA_90, 0);
    lv_obj_set_style_border_color(view_, lv_color_hex(C_DIM), 0);
    lv_obj_set_style_border_width(view_, 1, 0);
    lv_obj_set_style_radius(view_, 10, 0);
    lv_obj_set_style_pad_all(view_, 0, 0);
    lv_obj_set_scrollbar_mode(view_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(view_, LV_OBJ_FLAG_SCROLLABLE);
    view_scroll_ = lv_obj_create(view_);
    if (view_scroll_ == nullptr) { fail(); return; }
    lv_obj_set_size(view_scroll_, 208, 224);
    lv_obj_set_pos(view_scroll_, 8, 8);
    lv_obj_set_style_bg_opa(view_scroll_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(view_scroll_, 0, 0);
    lv_obj_set_style_pad_all(view_scroll_, 0, 0);
    lv_obj_set_scrollbar_mode(view_scroll_, LV_SCROLLBAR_MODE_OFF);
    view_label_ = lv_label_create(view_scroll_);
    if (view_label_ == nullptr) { fail(); return; }
    lv_obj_set_width(view_label_, 200);
    lv_label_set_long_mode(view_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(view_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(view_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(view_label_, "");
    lv_obj_add_flag(view_, LV_OBJ_FLAG_HIDDEN);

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
    memset(s_row_shown, 0, sizeof(s_row_shown));
    s_last_sel = -1;
    s_last_top = -1;
    sel_ = top_ = 0;
    rec_pending_ = false;
    s_last_osd_sec = -1;
    s_last_osd_flash = false;
    s_last_play_sec = -1;
    s_last_play_flash = false;
    s_last_play_pct = -1;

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
    osd_ = osd_time_ = nullptr;
    for (int i = 0; i < kViewRows; i++) rows_[i] = labels_[i] = nullptr;
}

void IdeaApp::RefreshUi() {
    if (root_ == nullptr || status_label_ == nullptr) return;

    // 播放中双击了 OK:等播放任务退净再开录。录音与播放不能重叠——读麦
    // 任务(优先级 8)会占住 codec 内部锁,播放任务拿不到锁就卡在收尾
    if (rec_pending_ && !s_play_alive.load() && s_state.load() == 0) {
        rec_pending_ = false;
        StartRecording();
    }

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
        int sec = s_rec_sec.load();
        if (sec >= kRecMaxSec - 10) {
            snprintf(status, sizeof(status), "录音中 %ds · 上限%d秒", sec, kRecMaxSec);
        } else {
            snprintf(status, sizeof(status), "录音中 %ds", sec);
        }
    } else if (st == 2) {
        uint32_t us = s_upload_start.load();
        if (us != 0 && now_ms() - us > 90000) {
            snprintf(status, sizeof(status), "上传卡住 · 长按退出");
        } else {
            snprintf(status, sizeof(status), "上传中…");
        }
    } else if (extra[0] != '\0') {
        snprintf(status, sizeof(status), "%s", extra);
    } else if (s_failed.load()) {
        snprintf(status, sizeof(status), "上次操作失败 · OK 重试");
    } else if (cnt < 0) {
        snprintf(status, sizeof(status), "想法 · 拉取中");
    } else {
        snprintf(status, sizeof(status), "想法 %d 条", cnt);
    }
    if (s_need_fetch.exchange(false)) {
        if (!s_fetching.load() && st != 1 && st != 2 && st != 3) {
            s_fetching.store(true);
            // 栈阶梯:6144 档跳过 ECS 直连回退(回退走 TLS,须 8K 栈;
            // Pi 明文代理是主路径)。arg=(void*)1=pi_only
            if (xTaskCreate(IdeaFetchTask, "idea_fetch", 8192, nullptr, 1, nullptr) != pdPASS &&
                xTaskCreate(IdeaFetchTask, "idea_fetch", 6144, (void*)1, 1, nullptr) != pdPASS) {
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

    // 录音 OSD:录音中显示(中央框,红边按 300ms 闪烁),计时每秒更新;
    // 其他状态隐藏。全部走"与上次不同才动"的 C3 显示纪律
    if (osd_ != nullptr && osd_time_ != nullptr) {
        if (st == 1) {
            int sec = s_rec_sec.load();
            bool flash = (now_ms() / 300) & 1;
            if (sec != s_last_osd_sec) {
                char t[16];
                snprintf(t, sizeof(t), "%d:%02d", sec / 60, sec % 60);
                lv_label_set_text(osd_time_, t);
                s_last_osd_sec = sec;
            }
            if (flash != s_last_osd_flash) {
                lv_obj_set_style_border_opa(osd_, flash ? LV_OPA_COVER : LV_OPA_30, 0);
                s_last_osd_flash = flash;
            }
            if (lv_obj_has_flag(osd_, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_clear_flag(osd_, LV_OBJ_FLAG_HIDDEN);
                s_last_osd_sec = -1;          // 重现时强制重发计时
            }
        } else if (!lv_obj_has_flag(osd_, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(osd_, LV_OBJ_FLAG_HIDDEN);
            s_last_osd_sec = -1;
        }
    }


    // 播放 OSD:播放中显示(边框恒定不闪——用户反馈;动画只剩声波层 300ms
    // 闪烁),计时每秒更新,进度条按已喂 codec 字节数/条目总字节数走
    // (条目 dur 为 0 时进度条不动)
    if (play_osd_ != nullptr && play_time_ != nullptr && play_bar_ != nullptr) {
        if (st == 3) {
            int sec = (int)(s_play_bytes.load() / ((uint32_t)kSampleRate * 2));
            bool flash = (now_ms() / 300) & 1;
            if (sec != s_last_play_sec) {
                char t[16];
                snprintf(t, sizeof(t), "%d:%02d", sec / 60, sec % 60);
                lv_label_set_text(play_time_, t);
                s_last_play_sec = sec;
            }
            if (flash != s_last_play_flash) {
                // 只有声波层闪烁;边框恒定(曾与边框同相闪,用户不要)
                if (flash) {
                    lv_obj_clear_flag(play_wave_, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(play_wave_, LV_OBJ_FLAG_HIDDEN);
                }
                s_last_play_flash = flash;
            }
            uint32_t total = s_play_total.load();
            int pct = 0;
            if (total > 0) {
                pct = (int)((uint64_t)s_play_bytes.load() * 1000 / total);
                if (pct > 1000) pct = 1000;
            }
            if (pct != s_last_play_pct) {
                lv_bar_set_value(play_bar_, pct, LV_ANIM_OFF);
                s_last_play_pct = pct;
            }
            if (lv_obj_has_flag(play_osd_, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_clear_flag(play_osd_, LV_OBJ_FLAG_HIDDEN);
                s_last_play_sec = -1;
            }
        } else if (!lv_obj_has_flag(play_osd_, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(play_osd_, LV_OBJ_FLAG_HIDDEN);
            s_last_play_sec = -1;
            s_last_play_pct = -1;
        }
    }

    // 文字查看 OSD:只在查看态显示(内容在打开时一次性设置)
    if (view_ != nullptr && st != 4 && !lv_obj_has_flag(view_, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_add_flag(view_, LV_OBJ_FLAG_HIDDEN);
    }

    // 底部提示随状态变:录音/播放中说明该做什么
    if (hint_label_ != nullptr) {
        char hint[64];
        if (st == 1) {
            snprintf(hint, sizeof(hint), "按 OK 结束并上传");
        } else if (st == 2) {
            snprintf(hint, sizeof(hint), "上传中…");
        } else if (st == 3) {
            snprintf(hint, sizeof(hint), "OK 停止播放");
        } else if (st == 4) {
            snprintf(hint, sizeof(hint), "上下滚动 · OK 关闭");
        } else {
            snprintf(hint, sizeof(hint), "双击OK 录 · OK 播 · 长按下 删");
        }
        if (strcmp(hint, s_last_hint) != 0) {
            lv_label_set_text(hint_label_, hint);
            snprintf(s_last_hint, sizeof(s_last_hint), "%s", hint);
        }
    }

    // 行渲染:窗口跟随选择(一屏 7 行,条目多时上下滚动),每行一个框
    int ent_n;
    {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        ent_n = s_ent_n;
    }
    if (sel_ > ent_n - 1) sel_ = ent_n - 1;
    if (sel_ < 0) sel_ = 0;
    if (ent_n <= kViewRows) {
        top_ = 0;
    } else {
        if (sel_ < top_) top_ = sel_;
        if (sel_ >= top_ + kViewRows) top_ = sel_ - kViewRows + 1;
        if (top_ > ent_n - kViewRows) top_ = ent_n - kViewRows;
    }

    char lines[kViewRows][96];
    bool shown[kViewRows];
    {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        for (int i = 0; i < kViewRows; i++) {
            lines[i][0] = '\0';
            shown[i] = false;
            int e = top_ + i;
            if (e >= s_ent_n || e >= kMaxEnts) continue;
            const IdeaEnt& ent = s_ents[e];
            shown[i] = true;
            struct tm tm_info;
            time_t tt = (time_t)ent.ts;
            localtime_r(&tt, &tm_info);
            char tbuf[20];
            snprintf(tbuf, sizeof(tbuf), "%02u-%02u %02u:%02u",
                     (unsigned)(tm_info.tm_mon + 1), (unsigned)tm_info.tm_mday,
                     (unsigned)tm_info.tm_hour, (unsigned)tm_info.tm_min);
            if (ent.voice) {
                snprintf(lines[i], sizeof(lines[i]), "%s [语音%ds]",
                         tbuf, ent.dur);
            } else {
                char snippet[40];
                snprintf(snippet, sizeof(snippet), "%.32s", ent.text);
                int bl = (int)strlen(snippet);
                while (bl > 0 && ((unsigned char)snippet[bl] & 0xC0) == 0x80) bl--;
                snippet[bl] = '\0';
                snprintf(lines[i], sizeof(lines[i]), "%s %s", tbuf, snippet[0] ? snippet : "(空)");
            }
        }
    }


    const bool sel_changed = (sel_ != s_last_sel || top_ != s_last_top);
    for (int i = 0; i < kViewRows; i++) {
        if (rows_[i] == nullptr || labels_[i] == nullptr) continue;
        if (shown[i] != s_row_shown[i]) {
            s_row_shown[i] = shown[i];
            if (shown[i]) {
                lv_obj_clear_flag(rows_[i], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(rows_[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
        if (strcmp(lines[i], s_last_rows[i]) != 0) {
            lv_label_set_text(labels_[i], lines[i]);
            snprintf(s_last_rows[i], sizeof(s_last_rows[i]), "%.95s", lines[i]);   // 精度限长:-Wformat-truncation 不信二维数组行
        }
        // 选中态=亮色 2px 边框(同主页菜单);标签是 LEFT_MID 对齐,
        // 内容区随边框缩放自动跟随,不会跳
        if (sel_changed) {
            const bool on = shown[i] && (top_ + i == sel_);
            lv_obj_set_style_border_color(rows_[i], lv_color_hex(on ? C_FG : C_DIM), 0);
            lv_obj_set_style_border_width(rows_[i], on ? 2 : 1, 0);
        }
    }
    s_last_sel = sel_;
    s_last_top = top_;

}

void IdeaApp::StartSession() {
    Board::GetInstance().GetDisplay()->ReleaseCachesForMemory();
    Application::GetInstance().ResetProtocol();
    // Opus 解码器/重采样器不再释放:实测碎堆上 18.4K 连续块一旦释放就
    // 再也拿不回来(2026-12-06 两次 decoder precreated FAILED,退出后小智
    // TTS 会哑),会话省的那点内存买不来这个险
    AudioService::SetInputTap(&IdeaMicTap);
    // 环先试一次:这时协议多半还没拆完(ResetProtocol 是异步的),分不到
    // 不要紧,fetch 任务会等协议拆完再补(见 IdeaFetchTask)
    EnsureRing();
    RingClear();
    s_rec_stop.store(false);
    s_failed.store(false);
    s_rec_sec.store(0);
    ESP_LOGI(TAG, "session start: ring=%d free=%u largest=%u",
             s_ring != nullptr,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
}

// 开录(调用方持有 LVGL 锁;须在空闲态、播放任务已退净时调用)
void IdeaApp::StartRecording() {
    // 上一条录音任务还在收尾(上传/退净):不叠第二个
    if (s_rec_alive.load()) return;
    if (s_ring == nullptr && !EnsureRing()) {
        // 字形缓存是可再生内存:清掉重试一次(对话过后会攒一批)
        Board::GetInstance().GetDisplay()->ReleaseCachesForMemory();
        if (!EnsureRing()) {
            ESP_LOGE(TAG, "rec ring alloc failed free=%u largest=%u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
            std::lock_guard<std::mutex> lk(s_ui_mu);
            snprintf(s_status, sizeof(s_status), "内存不足");
            return;
        }
    }
    RingClear();
    s_rec_stop.store(false);
    s_rec_sec.store(0);
    s_failed.store(false);
    s_mic_dead.store(false);
    s_upload_start.store(0);
    {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        s_status[0] = '\0';   // 清掉"停止播放…"之类的过渡提示
    }
    // 存活标志先于建任务置位:录音任务优先级 2,从 RefreshUi(LVGL 任务,
    // 优先级 1)建它时立刻就会抢占。任务若开场分配失败会自己把标志清掉
    // 并复位状态;建完再置位就会留下"僵尸录音中"和常开的麦克风
    s_rec_alive.store(true);
    // 录音任务只走 Pi 明文中转(无 TLS),6144 足够;8192 先试,碎堆再降
    TaskHandle_t rec_th = nullptr;
    if (xTaskCreate(IdeaRecTask, "idea_rec", 8192, nullptr, 2, &rec_th) != pdPASS &&
        xTaskCreate(IdeaRecTask, "idea_rec", 6144, nullptr, 2, &rec_th) != pdPASS) {
        ESP_LOGE(TAG, "rec create fail (largest=%u)",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
        s_rec_alive.store(false);
        std::lock_guard<std::mutex> lk(s_ui_mu);
        snprintf(s_status, sizeof(s_status), "内存不足");
        return;
    }
    (void)rec_th;
    if (!s_rec_alive.load()) return;   // 任务开场就分配失败退出了,状态它已复位
    s_state.store(1);
    g_idea_recording.store(true);
    {
        auto* codec = Board::GetInstance().GetAudioCodec();
        s_saved_in_gain = codec->input_gain();
    }
    // ForceInputActive(开麦)与增益 42 在录音任务里做:先落定省电切换再开麦
    // (同毫秒叠加曾把 WiFi 发送与 RX DMA 一起打死,见 IdeaRecTask 注释)
}

void IdeaApp::StopSession() {
    AudioService::SetInputTap(nullptr);
    Application::GetInstance().GetAudioService().ForceInputActive(false);
    g_idea_recording.store(false);
    s_play_stop.store(true);
    rec_pending_ = false;
    Board::GetInstance().GetAudioCodec()->SetInputGain(s_saved_in_gain);
    s_stop.store(true);
    s_rec_stop.store(true);
    s_state.store(0);
    // 退出收尾交给 Application 的 1Hz 服务:它等本 APP 的任务退净、归还
    // 录音环。2026-12-06 起退出不再重连小智协议(小智入口懒重建)——避免
    // 拆建 churn 把堆打到谷底。以前挂在这里的是本 APP 的 LVGL 定时器,
    // 而 Destroy 的下一行就把它删了——收尾从此丢失。
    Application::GetInstance().RequestProtocolRestore();
}

bool IdeaApp::TasksAlive() {
    return s_rec_alive.load() || s_play_alive.load() || s_del_alive.load() ||
           s_fetching.load();
}

void IdeaApp::ReleaseSessionMemory() {
    // 录音环以前分到后就一直留着,是 8K 的"退出残留";会话结束还给堆,
    // 下次进想法时等协议拆完再分(那时堆最宽裕)
    std::lock_guard<std::mutex> lk(s_ring_mu);
    if (s_ring != nullptr) {
        free(s_ring);
        s_ring = nullptr;
        s_head = s_tail = 0;
        ESP_LOGI(TAG, "rec ring released");
    }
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
        if (root_ != nullptr) {
            lv_obj_delete(root_);
            root_ = nullptr;
        }
        status_label_ = box_ = hint_label_ = nullptr;
        for (int i = 0; i < kViewRows; i++) rows_[i] = labels_[i] = nullptr;
        lvgl_port_unlock();
    }
}

void IdeaApp::HandleKey(int key) {
    if (!active_ || root_ == nullptr) return;
    int st = s_state.load();
    switch (key) {
        case 0:   // UP:查看态=上滚;否则上一条(录音/播放中冻结)
            if (st == 4) {
                if (view_scroll_ != nullptr) lv_obj_scroll_by(view_scroll_, 0, 60, LV_ANIM_OFF);
                break;
            }
            if (st == 1 || st == 3) break;
            if (sel_ > 0) sel_--;
            break;
        case 1:   // DOWN:查看态=下滚;否则下一条
            if (st == 4) {
                if (view_scroll_ != nullptr) lv_obj_scroll_by(view_scroll_, 0, -60, LV_ANIM_OFF);
                break;
            }
            if (st == 1 || st == 3) break;
            {
                std::lock_guard<std::mutex> lk(s_ui_mu);
                if (sel_ < s_ent_n - 1) sel_++;
            }
            break;
        case 2:   // OK:查看态=关闭;播放中=停止;录音中=结束并上传;语音行=播放;文字行=打开查看
            if (st == 4) {
                if (view_ != nullptr) lv_obj_add_flag(view_, LV_OBJ_FLAG_HIDDEN);
                s_state.store(0);
                break;
            }
            if (st == 3) {
                s_play_stop.store(true);
                break;
            }
            if (st == 1) {
                s_rec_stop.store(true);
                break;
            }
            if (st == 2) break;   // 上传中
            {
                bool play_ok = false;
                char idbuf[20];
                {
                    std::lock_guard<std::mutex> lk(s_ui_mu);
                    if (sel_ >= 0 && sel_ < s_ent_n) {
                        const IdeaEnt& e = s_ents[sel_];
                        if (e.voice && e.playable) {
                            snprintf(idbuf, sizeof(idbuf), "%s", e.id);
                            play_ok = true;
                        } else if (e.voice) {
                            snprintf(s_status, sizeof(s_status), "该格式不支持播放");
                        }
                    }
                }
                // 录音任务/输入还在时不许起播(codec 锁会被读麦任务占死)
                int dur_s = 0;
                if (play_ok) {
                    std::lock_guard<std::mutex> lk(s_ui_mu);
                    dur_s = s_ents[sel_].dur;
                }
                if (play_ok && !s_play_alive.load() && !s_rec_alive.load()) {
                    rec_pending_ = false;   // 用户改了主意:不再等停播后开录
                    PlayArgs* pa = (PlayArgs*)malloc(sizeof(PlayArgs));
                    if (pa == nullptr) break;
                    snprintf(pa->id, sizeof(pa->id), "%s", idbuf);
                    pa->dur_s = dur_s;
                    s_play_stop.store(false);
                    s_play_alive.store(true);
                    s_state.store(3);
                    ESP_LOGI(TAG, "play start: id=%s dur=%ds", pa->id, pa->dur_s);
                    TaskHandle_t th = nullptr;
                    // 播放任务只走 Pi 明文中转(无 TLS),栈阶梯 8192→6144
                    if (xTaskCreate(IdeaPlayTask, "idea_play", 8192, pa, 1, &th) != pdPASS &&
                        xTaskCreate(IdeaPlayTask, "idea_play", 6144, pa, 1, &th) != pdPASS) {
                        ESP_LOGE(TAG, "play create fail (largest=%u)",
                                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
                        free(pa);
                        s_play_alive.store(false);
                        s_state.store(0);
                    }
                    (void)th;
                } else if (!play_ok) {
                    // 非可播语音:文字条目 → 打开全文查看 OSD
                    char* full = nullptr;
                    {
                        std::lock_guard<std::mutex> lk(s_ui_mu);
                        if (sel_ >= 0 && sel_ < s_ent_n && s_ents[sel_].full != nullptr) {
                            full = strdup(s_ents[sel_].full);   // 锁内拷贝,防换代释放
                        }
                    }
                    if (full != nullptr && view_ != nullptr && view_label_ != nullptr) {
                        lv_label_set_text(view_label_, full);
                        free(full);
                        lv_obj_scroll_to(view_scroll_, 0, 0, LV_ANIM_OFF);   // 回到顶部
                        lv_obj_clear_flag(view_, LV_OBJ_FLAG_HIDDEN);
                        s_state.store(4);
                    } else if (full != nullptr) {
                        free(full);
                    }
                }
            }
            break;
        case 5: { // DOWN 长按:删除选中条目
            if (st != 0) break;
            char idbuf[20];
            bool del_ok = false;
            {
                std::lock_guard<std::mutex> lk(s_ui_mu);
                if (sel_ >= 0 && sel_ < s_ent_n) {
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
        case 6: { // 双击 OK:录音开始/结束(任意行;查看态先关闭)
            if (st == 4) {
                if (view_ != nullptr) lv_obj_add_flag(view_, LV_OBJ_FLAG_HIDDEN);
                s_state.store(0);
                break;
            }
            if (st == 1) {
                s_rec_stop.store(true);   // 结束录音 → 上传
                break;
            }
            if (st == 3) {
                // 正在播:先停,播放任务退净后由 RefreshUi 开录(两任务不得重叠)
                s_play_stop.store(true);
                rec_pending_ = true;
                std::lock_guard<std::mutex> lk(s_ui_mu);
                snprintf(s_status, sizeof(s_status), "停止播放…");
                break;
            }
            if (st == 2) break;   // 上传中
            StartRecording();
            break;
        }
        default:
            break;
    }
}
