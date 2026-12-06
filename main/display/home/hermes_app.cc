// hermes_app.cc —— Hermes 对讲(hermes-gadget.v1 客户端)。
// 协议参考 M5Tab5 app_hermes(与 OrangePi gadget 网关实测互通)。
// 连接方式 2026-12-06 同步 Zero 定版公网链(Tab5 a04363a 同源):
//   默认 wss://www.apisz.top/gadget(ECS Caddy→frp→Pi 8765,家里也一样);
//   hub 门禁必查 hello.token(缺=bad_token),token 在 git-ignored 的
//   hermes_token.h + NVS "hermes"/"tok";公网失败自动回退 LAN 直连。
//   ws(/gadget) → hello → challenge{nonce} → auth{mac|key} → welcome{paired}
//   语音: audio.start(tap) → 二进制帧[4B头:0x01,stream,seq_le16 + PCM16] → audio.end
//   下行: audio.start{rate=16000} → 二进制帧 → audio.end;文本: transcript/reply.delta/reply
//
// C3 资源纪律(全部为实测教训):
//   - 会话期单住户:ResetProtocol 拆 MQTT/TLS(15-25K);Opus 解码器常驻
//     +Poller Stop;退出后 RequestProtocolRestore(Application 主任务等任务退净再恢复)
//   - LVGL 对象 5 个,文本只 set_text(渲染大坑:出生后改宽度不渲染)
//   - 任务栈 net=8192(wss TLS 验签深栈;拿不出降 4096+仅 LAN)/spk=3072;
//     环 4096×2 阶梯且堆不足则不分配
//   - Destroy 不等任务(持 LVGL 锁等待会饿死 taskLVGL);任务自退后 free 环

#include "hermes_app.h"
#include "hermes_crypto.h"

#if __has_include("hermes_token.h")
#include "hermes_token.h"   // git-ignored;HERMES_GADGET_TOKEN 编译期兜底
#endif
#ifndef HERMES_GADGET_TOKEN
#define HERMES_GADGET_TOKEN ""
#endif

#include "theme.h"
#include "settings.h"
#include "application.h"
#include "board.h"
#include "display.h"
#include "idle_dim.h"
#include "audio_codec.h"
#include "audio_service.h"
#include "cJSON.h"
#include <web_socket.h>

#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstring>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

LV_FONT_DECLARE(font_home_cn_16);
LV_FONT_DECLARE(font_pixel_clock_20);   // 点阵数字(主页时钟同源),配对码用
LV_IMAGE_DECLARE(img_hermes_avatar);    // hermes.png → RGB565A8 100x102

#define TAG "hermes"

// 深色底(同工具文件夹),文字走主题
#define C_BG theme::bg()
#define C_FG theme::fg()
#define C_DIM theme::dim()
#define C_HINT theme::hint()

// 头像描边配色(录音=红闪 播报=绿闪 未连接=橙常显 其余无边框)
static constexpr uint32_t kFaceRec = 0xFF453A;
static constexpr uint32_t kFaceWarn = 0xFF9F0A;
static constexpr uint32_t kFaceOk = 0x30D158;

// RefreshUi 的"上次已显示文本"(LVGL 线程独占;Create 清零——标签重进
// 是新建的空对象,缓存若残留旧文本会跳过更新)
static char s_last_status[96];
static char s_last_chat[768];
static bool s_last_pair = false;

// ── 省电与文字驻留 ──
// READY 态闲置 2 分钟 → 断开会话 + 背光 0(黑屏);任意按键唤醒重连。
// 闲置钟复用 IdleDim(按键按下/恢复亮度同一来源)。
constexpr uint32_t kIdleSaveMs = 2 * 60 * 1000;
constexpr uint32_t kTextHoldMs = 30 * 1000;   // 对话文字停留时长
static std::atomic<uint32_t> s_last_activity_ms{0};
static int64_t s_last_text_us = 0;            // s_ui_mu 保护
static bool s_screen_off = false;             // LVGL 线程独占
static uint8_t s_saved_bright = 0;

// 2026-12-06 定版统一公网链(免随网络切换);LAN 直连作为失败回退保留
// (wss 握手要一块 ~8.5K 连续堆收证书记录,堆碎时 LAN 明文是保底)。
// hub 门禁对两条路都查 hello.token。
static constexpr const char* kDefaultUrl = "wss://www.apisz.top/gadget";
static constexpr const char* kFallbackUrl = "ws://192.168.1.200:8765/gadget";
static constexpr const char* kLegacyLanUrl = kFallbackUrl;   // 12-06 前的旧默认
static constexpr const char* kDeviceName = "AI Passport";
static constexpr const char* kFirmware = "1.0.0";
static constexpr int kMicRingCap = 4096;   // 2 的幂;128ms @16k mono(上限)
static constexpr int kSpkRingCap = 4096;   // 128ms;服务端按实时节奏下发(上限)
// 阶梯上限 4096 起(2026-12-06 三次实锤:hermes UI ~9.6K 铺完最大块只剩
// ~3.5-9K,8192 环把它吃穿后 largest 必掉到 3584 被准入门槛拦下=用户
// 每次"内存不足")。4096=128ms,麦克风 10ms 一推、服务端按实时节奏下发,
// 想法录音同规格已实测完全可用;不够时降 2048(64ms)。
static int s_mic_ring_cap = kMicRingCap;
static int s_spk_ring_cap = kSpkRingCap;

// net 任务降级标志:8K 栈拿不出时用 4K 栈建任务——4K 栈做不了 wss 的
// TLS 握手(证书验签 SHA-512 深栈必溢出,2026-12-06 Stack protection
// fault 实锤),此时只走 LAN 明文链
static std::atomic<bool> s_net_stack_small{false};

// ── TTS 保证金已撤(f937e38 实测证伪,2026-12-06)──前提"ws 收包路径有
// 一笔 >8K 连续分配"不成立:hub 侧 TTS 本就按 40ms/1280B 分帧
// (AudioOut._frame_bytes),ml307 收包路径三笔分配(receive_buffer_/
// payload/current_message_)全部 ≤~4K。而 12K 保证金在真实堆况下
// (UI+环铺完最大块仅 7.6-9.2K)从未 malloc 成功过——是零保护的死代码。
// 会话准入门槛(largest≥3072)继续兜底;若 TTS 期再出 bad_alloc,
// 靠串口守护抓真实回溯定位分配点。
static constexpr size_t kMicFrameBytes = 1280;  // 40ms @16kHz PCM16

// ── 会话状态(文件级静态,单实例;生命周期见 hermes_app.h 注释) ──
enum HState {
    H_OFF = 0,        // 离线/重连中
    H_CONNECTING,
    H_HANDSHAKE,
    H_UNPAIRED,
    H_READY,
    H_RECORDING,
    H_THINKING,
    H_SPEAKING,
};

static std::atomic<bool> s_running{false};   // 网络任务存活(含收尾)
static std::atomic<bool> s_stop{false};
static std::atomic<bool> s_spk_exited{false};
static std::atomic<int> s_state{H_OFF};
static std::atomic<int> s_hb_s{20};
static std::atomic<uint32_t> s_last_rx_ms{0};
static std::atomic<uint8_t> s_stream_id{0};
static std::atomic<uint16_t> s_mic_seq{0};
static std::atomic<uint32_t> s_utt{0};
static std::atomic<bool> s_mic_open{false};   // 录音中(tap 推流开关)
static std::atomic<bool> s_mic_end{false};    // 停止:发完尾块→audio.end
static std::atomic<bool> s_mic_cancel{false}; // 取消:发 audio.cancel
static std::atomic<uint32_t> s_mic_dur_ms{0};
static std::atomic<uint64_t> s_utt_live{0};   // 在途 utterance id(audio.cancel 用)
static std::atomic<bool> s_welcomed{false};   // 已收到 welcome(握手完成)
static uint32_t s_rec_start_ms = 0;           // 录音起点(LVGL 线程独占写)
static std::atomic<bool> s_spk_active{false};
static std::atomic<bool> s_spk_eof{false};
static std::atomic<uint8_t> s_spk_stream{0};

static WebSocket* s_ws = nullptr;   // 仅网络任务创建/销毁;rx 回调经此发送

// 麦克风环:audio_input 任务(tap)写 → 网络任务读
static std::mutex s_mic_mu;
static uint8_t* s_mic_ring = nullptr;
static size_t s_mic_head = 0;
static size_t s_mic_tail = 0;

// 扬声器环:tcp rx 任务写 → spk 任务读(锁保护,abort 三方参与)
static std::mutex s_spk_mu;
static uint8_t* s_spk_ring = nullptr;
static size_t s_spk_head = 0;
static size_t s_spk_tail = 0;

// 出站文本 JSON 队列(LVGL/rx/网络任务均可入队,网络任务发)
static std::mutex s_tx_mu;
static std::deque<std::string> s_tx;

// UI 共享文本(rx 任务写,LVGL 300ms 定时读)
static std::mutex s_ui_mu;
static char s_user[224];      // "你: …"(不再上屏,仅清屏复位用)
static char s_reply[448];     // "H: …"(reply.delta 追加)

// 底部字幕=reply 全文流式显示(deltas 实时追加)+容器自动滚到底,
// 播完滞留 5s 清(用户定稿"显示全文滚动"方案)
static char s_note[96];       // 临时提示(音量/notice/错误)
static int64_t s_note_until_us = 0;
static char s_pair_code[16];
static char s_pair_cmd[96];

static uint32_t now_ms() { return (uint32_t)(esp_timer_get_time() / 1000ULL); }
static int64_t now_us() { return esp_timer_get_time(); }

static void TouchActivity() { s_last_activity_ms.store(now_ms()); }

static void SetNote(const char* text, int seconds) {
    std::lock_guard<std::mutex> lk(s_ui_mu);
    snprintf(s_note, sizeof(s_note), "%s", text);
    s_note_until_us = now_us() + (int64_t)seconds * 1000000LL;
}

static void SetUserText(const char* text) {
    std::lock_guard<std::mutex> lk(s_ui_mu);
    snprintf(s_user, sizeof(s_user), "你: %.180s", text);
    s_reply[0] = '\0';
    s_last_text_us = now_us();
}

static void SetReplyText(const char* text) {
    std::lock_guard<std::mutex> lk(s_ui_mu);
    snprintf(s_reply, sizeof(s_reply), "%.380s", text);
    s_last_text_us = now_us();
}

static void AppendReplyText(const char* text) {
    std::lock_guard<std::mutex> lk(s_ui_mu);
    size_t len = strlen(s_reply);
    snprintf(s_reply + len, sizeof(s_reply) - len, "%.80s", text);
    s_reply[sizeof(s_reply) - 1] = '\0';
    s_last_text_us = now_us();
}

static void EnqueueText(const std::string& s) {
    std::lock_guard<std::mutex> lk(s_tx_mu);
    s_tx.push_back(s);
}

// ── 环缓冲(容量 2 的幂,单调索引 + 掩码取位) ──
static inline size_t RingUsed(size_t head, size_t tail, size_t cap) {
    return head - tail;   // size_t 回绕天然正确
}

static void MicPush(const uint8_t* p, size_t len) {
    std::lock_guard<std::mutex> lk(s_mic_mu);
    if (s_mic_ring == nullptr) return;
    size_t used = s_mic_head - s_mic_tail;
    if ((size_t)s_mic_ring_cap - used < len) return;   // 满:丢新(录音期网络停顿才可能)
    size_t pos = s_mic_head & (s_mic_ring_cap - 1);
    size_t first = s_mic_ring_cap - pos;
    if (first > len) first = len;
    memcpy(s_mic_ring + pos, p, first);
    if (len > first) memcpy(s_mic_ring, p + first, len - first);
    s_mic_head += len;
}

static size_t MicPop(uint8_t* dst, size_t len) {
    std::lock_guard<std::mutex> lk(s_mic_mu);
    size_t used = s_mic_head - s_mic_tail;
    if (used < len) return 0;
    size_t pos = s_mic_tail & (s_mic_ring_cap - 1);
    size_t first = s_mic_ring_cap - pos;
    if (first > len) first = len;
    memcpy(dst, s_mic_ring + pos, first);
    if (len > first) memcpy(dst + first, s_mic_ring, len - first);
    s_mic_tail += len;
    return len;
}

static void MicFlush() {
    std::lock_guard<std::mutex> lk(s_mic_mu);
    s_mic_head = s_mic_tail = 0;
}

static void SpkPush(const uint8_t* p, size_t len) {
    std::lock_guard<std::mutex> lk(s_spk_mu);
    if (s_spk_ring == nullptr) return;
    size_t used = s_spk_head - s_spk_tail;
    if ((size_t)s_spk_ring_cap - used < len) return;   // 满:丢新(I2S 阻塞节流兜底)
    size_t pos = s_spk_head & (s_spk_ring_cap - 1);
    size_t first = s_spk_ring_cap - pos;
    if (first > len) first = len;
    memcpy(s_spk_ring + pos, p, first);
    if (len > first) memcpy(s_spk_ring, p + first, len - first);
    s_spk_head += len;
}

static void SpkAbort() {
    std::lock_guard<std::mutex> lk(s_spk_mu);
    s_spk_head = s_spk_tail = 0;
    s_spk_active.store(false);
    s_spk_eof.store(false);
}

// ── 麦克风 tap(AudioInputTask 每读 10ms 调一次;16kHz 单声道) ──
static void HermesMicTap(const int16_t* samples, size_t n, int channels) {
    if (!s_mic_open.load(std::memory_order_relaxed)) return;
    if (channels == 2) {
        // 双声道取左(本板 mono,防御分支)
        static int16_t mono[160];
        size_t cnt = n / 2;
        if (cnt > 160) cnt = 160;
        for (size_t i = 0; i < cnt; ++i) mono[i] = samples[i * 2];
        MicPush((const uint8_t*)mono, cnt * 2);
        return;
    }
    MicPush((const uint8_t*)samples, n * 2);
}

// ── 文本帧分发(tcp rx 任务上下文;cJSON 堆临时,会话期堆充裕) ──
static void HandleText(const char* data, size_t len) {
    // cJSON 要求零尾字符串
    static char buf[2048];
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    memcpy(buf, data, len);
    buf[len] = '\0';

    cJSON* root = cJSON_Parse(buf);
    if (root == nullptr) return;
    const cJSON* type_j = cJSON_GetObjectItem(root, "type");
    const char* type = cJSON_GetStringValue(type_j);
    if (type == nullptr) { cJSON_Delete(root); return; }

    if (strcmp(type, "challenge") == 0) {
        const char* nonce = cJSON_GetStringValue(cJSON_GetObjectItem(root, "nonce"));
        bool enrolled = cJSON_IsTrue(cJSON_GetObjectItem(root, "enrolled"));
        extern std::string HermesDeviceId();
        extern const uint8_t* HermesDeviceKey();
        cJSON* auth = cJSON_CreateObject();
        if (auth != nullptr) {
            cJSON_AddStringToObject(auth, "type", "auth");
            if (enrolled && nonce != nullptr) {
                std::string mac = hermes_crypto::auth_mac(
                    HermesDeviceKey(), 32, HermesDeviceId(), nonce);
                cJSON_AddStringToObject(auth, "mac", mac.c_str());
            } else {
                std::string kb64 = hermes_crypto::base64_encode(HermesDeviceKey(), 32);
                cJSON_AddStringToObject(auth, "key", kb64.c_str());
            }
            char* s = cJSON_PrintUnformatted(auth);
            if (s != nullptr) {
                if (s_ws != nullptr) s_ws->Send(std::string(s));
                cJSON_free(s);
            }
            cJSON_Delete(auth);
        }
        ESP_LOGI(TAG, "sent auth (enrolled=%d)", (int)enrolled);
    } else if (strcmp(type, "welcome") == 0) {
        const cJSON* hb = cJSON_GetObjectItem(root, "heartbeat_s");
        if (cJSON_IsNumber(hb) && hb->valueint >= 5) s_hb_s.store(hb->valueint);
        bool paired = cJSON_IsTrue(cJSON_GetObjectItem(root, "paired"));
        s_welcomed.store(true);
        s_state.store(paired ? H_READY : H_UNPAIRED);
        ESP_LOGI(TAG, "welcome: paired=%d hb=%ds", (int)paired, s_hb_s.load());
    } else if (strcmp(type, "ping") == 0) {
        const cJSON* ts = cJSON_GetObjectItem(root, "ts");
        std::string pong = "{\"type\":\"pong\"";
        if (ts != nullptr && cJSON_IsNumber(ts)) {
            char num[32];
            snprintf(num, sizeof(num), ",\"ts\":%lld", (long long)ts->valuedouble);
            pong += num;
        }
        pong += "}";
        if (s_ws != nullptr) s_ws->Send(pong);
    } else if (strcmp(type, "pairing") == 0) {
        const char* code = cJSON_GetStringValue(cJSON_GetObjectItem(root, "code"));
        const char* cmd = cJSON_GetStringValue(cJSON_GetObjectItem(root, "command"));
        std::lock_guard<std::mutex> lk(s_ui_mu);
        snprintf(s_pair_code, sizeof(s_pair_code), "%s", code ? code : "");
        snprintf(s_pair_cmd, sizeof(s_pair_cmd), "Pi: %.80s", cmd ? cmd : "");
        s_state.store(H_UNPAIRED);
        ESP_LOGI(TAG, "pairing code=%s", s_pair_code);
    } else if (strcmp(type, "paired") == 0) {
        {
            std::lock_guard<std::mutex> lk(s_ui_mu);
            s_pair_code[0] = '\0';
            s_pair_cmd[0] = '\0';
        }
        s_state.store(H_READY);
        SetNote("配对成功", 3);
        ESP_LOGI(TAG, "paired");
    } else if (strcmp(type, "unpaired") == 0) {
        s_state.store(H_UNPAIRED);
        const char* reason = cJSON_GetStringValue(cJSON_GetObjectItem(root, "reason"));
        SetNote(reason ? reason : "设备已解除配对", 5);
    } else if (strcmp(type, "transcript") == 0) {
        const char* text = cJSON_GetStringValue(cJSON_GetObjectItem(root, "text"));
        if (text != nullptr) {
            SetUserText(text);
            ESP_LOGI(TAG, "stt: %s", text);
        }
    } else if (strcmp(type, "reply.delta") == 0) {
        const char* text = cJSON_GetStringValue(cJSON_GetObjectItem(root, "text"));
        if (text != nullptr) AppendReplyText(text);
    } else if (strcmp(type, "reply") == 0) {
        const char* text = cJSON_GetStringValue(cJSON_GetObjectItem(root, "text"));
        if (text != nullptr) {
            SetReplyText(text);
            ESP_LOGI(TAG, "reply: %.80s", text);
        }
    } else if (strcmp(type, "notice") == 0) {
        const char* text = cJSON_GetStringValue(cJSON_GetObjectItem(root, "text"));
        SetNote(text ? text : "", 6);
    } else if (strcmp(type, "error") == 0) {
        const char* msg = cJSON_GetStringValue(cJSON_GetObjectItem(root, "message"));
        SetNote(msg ? msg : "服务器错误", 6);
    } else if (strcmp(type, "turn.start") == 0) {
        int cur = s_state.load();
        if (cur == H_READY || cur == H_SPEAKING) s_state.store(H_THINKING);
    } else if (strcmp(type, "turn.end") == 0) {
        int cur = s_state.load();
        if (cur == H_THINKING || cur == H_SPEAKING) s_state.store(H_READY);
    } else if (strcmp(type, "audio.start") == 0) {
        const cJSON* rate = cJSON_GetObjectItem(root, "rate");
        const cJSON* stream = cJSON_GetObjectItem(root, "stream");
        // 录音期丢弃迟到的 TTS(上一轮回答的尾段):C3 无 AEC,喇叭外放
        // 会灌进麦克风污染 STT(2026-12-05 实锤:tts stream=4 在 uid=4
        // 录音中到达)。说完后到的新回答正常播。
        if (s_mic_open.load()) {
            ESP_LOGI(TAG, "tts stream=%d dropped (recording)", stream ? stream->valueint : -1);
            cJSON_Delete(root);
            return;
        }
        // hello 只声明 16k pcm16,服务端按此转码下发
        if (cJSON_IsNumber(rate) && rate->valueint == 16000 && cJSON_IsNumber(stream)) {
            // 廉价防御(替代已撤的 12K 保证金):块紧张时异步清字形缓存腾
            // 连续块——必须在 LVGL/main 上下文跑,rx 任务只投递
            if (heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT) < 6144) {
                Application::GetInstance().Schedule([] {
                    Board::GetInstance().GetDisplay()->ReleaseCachesForMemory();
                });
            }
            {
                std::lock_guard<std::mutex> lk(s_spk_mu);
                s_spk_head = s_spk_tail = 0;
            }
            s_spk_stream.store((uint8_t)(stream->valueint & 0xFF));
            s_spk_eof.store(false);
            s_spk_active.store(true);
            int cur = s_state.load();
            if (cur == H_THINKING || cur == H_READY) s_state.store(H_SPEAKING);
            ESP_LOGI(TAG, "tts start stream=%d (free=%u largest=%u)", stream->valueint,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
        }
    } else if (strcmp(type, "audio.end") == 0) {
        s_spk_eof.store(true);
    } else if (strcmp(type, "audio.abort") == 0) {
        SpkAbort();
    }
    cJSON_Delete(root);
}

static void HermesOnWsData(const char* data, size_t len, bool binary) {
    s_last_rx_ms.store(now_ms());
    if (binary) {
        if (len < 5) return;
        if (data[0] == 0x01 && s_spk_active.load() &&
            (uint8_t)data[1] == s_spk_stream.load()) {
            SpkPush((const uint8_t*)data + 4, len - 4);
        }
        return;
    }
    HandleText(data, len);
}

// ── 设备身份(NVS "hermes": url / key,一次性生成) ──
static uint8_t s_device_key[32];
static std::string s_device_id;
static std::string s_server_url;

std::string HermesDeviceId() { return s_device_id; }
const uint8_t* HermesDeviceKey() { return s_device_key; }

static std::string s_access_token;

static void LoadIdentity() {
    if (!s_device_id.empty()) return;
    {
        Settings st("hermes", true);
        // 12-06 前的旧默认(LAN 直连)不再跟随:视为未配置,统一走定版公网链
        std::string url = st.GetString("url");
        if (url.empty() || url == kLegacyLanUrl) url = kDefaultUrl;
        s_server_url = url;
        // token:NVS 优先,空时回填编译期兜底(串口只报长度不报值)
        s_access_token = st.GetString("tok");
        if (s_access_token.empty() && HERMES_GADGET_TOKEN[0] != '\0') {
            s_access_token = HERMES_GADGET_TOKEN;
            st.SetString("tok", s_access_token);
        }
        std::string kb64 = st.GetString("key");
        std::vector<uint8_t> key;
        if (!kb64.empty()) hermes_crypto::base64_decode(kb64, key);
        if (key.size() != 32) {
            key.assign(32, 0);
            esp_fill_random(key.data(), 32);
            st.SetString("key", hermes_crypto::base64_encode(key.data(), 32));
        }
        memcpy(s_device_key, key.data(), 32);
    }
    s_device_id = hermes_crypto::device_id_for_key(s_device_key, 32);
    ESP_LOGI(TAG, "identity: %s @ %s (token %uB)", s_device_id.c_str(),
             s_server_url.c_str(), (unsigned)s_access_token.size());
}

static std::string BuildHello() {
    cJSON* h = cJSON_CreateObject();
    cJSON_AddStringToObject(h, "type", "hello");
    cJSON_AddNumberToObject(h, "proto", 1);
    cJSON_AddStringToObject(h, "device_id", s_device_id.c_str());
    cJSON_AddStringToObject(h, "name", kDeviceName);
    cJSON_AddStringToObject(h, "board", "folo-ai-passport");
    cJSON_AddStringToObject(h, "firmware", kFirmware);
    if (!s_access_token.empty()) {
        cJSON_AddStringToObject(h, "token", s_access_token.c_str());   // hub 门禁
    }

    cJSON* caps = cJSON_CreateObject();
    cJSON* disp = cJSON_CreateObject();
    cJSON_AddNumberToObject(disp, "width", 240);
    cJSON_AddNumberToObject(disp, "height", 320);
    cJSON_AddBoolToObject(disp, "color", true);
    cJSON_AddStringToObject(disp, "charset", "cjk");
    cJSON_AddNumberToObject(disp, "text_cols", 14);
    cJSON_AddNumberToObject(disp, "text_rows", 13);
    cJSON_AddItemToObject(caps, "display", disp);
    cJSON* mic = cJSON_CreateObject();
    cJSON_AddNumberToObject(mic, "rate", 16000);
    cJSON_AddStringToObject(mic, "format", "pcm16");
    cJSON_AddItemToObject(caps, "mic", mic);
    cJSON* spk = cJSON_CreateObject();
    cJSON_AddNumberToObject(spk, "rate", 16000);
    cJSON_AddStringToObject(spk, "format", "pcm16");
    cJSON_AddNumberToObject(spk, "buffer_ms", 2000);
    cJSON_AddItemToObject(caps, "speaker", spk);
    cJSON* inputs = cJSON_CreateArray();
    cJSON_AddItemToArray(inputs, cJSON_CreateString("talk"));
    cJSON_AddItemToArray(inputs, cJSON_CreateString("cancel"));
    cJSON_AddItemToObject(caps, "inputs", inputs);
    cJSON_AddStringToObject(caps, "talk_mode", "tap");
    cJSON_AddItemToObject(h, "caps", caps);
    cJSON_AddItemToObject(h, "actions", cJSON_CreateArray());

    char* s = cJSON_PrintUnformatted(h);
    std::string out(s ? s : "{}");
    cJSON_free(s);
    cJSON_Delete(h);
    return out;
}

// ── 麦克风泵:环数据 → 二进制帧;结束/取消收尾 ──
static void PumpMic(WebSocket* ws, uint8_t* frame) {
    if (s_mic_cancel.exchange(false)) {
        uint64_t uid = s_utt_live.load();
        char msg[96];
        snprintf(msg, sizeof(msg),
                 "{\"type\":\"audio.cancel\",\"id\":\"a%llu\",\"stream\":%d}",
                 (unsigned long long)uid, (int)s_stream_id.load());
        ws->Send(std::string(msg));
        MicFlush();
        return;
    }
    bool ending = s_mic_end.load();
    for (int burst = 0; burst < 6; ++burst) {
        size_t avail;
        {
            std::lock_guard<std::mutex> lk(s_mic_mu);
            avail = s_mic_head - s_mic_tail;
        }
        if (avail >= kMicFrameBytes) {
            size_t got = MicPop(frame + 4, kMicFrameBytes);
            if (got > 0) {
                frame[0] = 0x01;
                frame[1] = s_stream_id.load();
                uint16_t seq = s_mic_seq.load();
                frame[2] = (uint8_t)(seq & 0xFF);
                frame[3] = (uint8_t)(seq >> 8);
                s_mic_seq.store(seq + 1);
                if (!ws->Send(frame, 4 + got, true)) return;
            }
        } else if (ending && avail >= 2) {
            // 尾块(<1280B)一次发完
            size_t take = avail & ~(size_t)1;
            size_t got = MicPop(frame + 4, take);
            if (got > 0) {
                frame[0] = 0x01;
                frame[1] = s_stream_id.load();
                uint16_t seq = s_mic_seq.load();
                frame[2] = (uint8_t)(seq & 0xFF);
                frame[3] = (uint8_t)(seq >> 8);
                s_mic_seq.store(seq + 1);
                if (!ws->Send(frame, 4 + got, true)) return;
            }
            break;
        } else if (ending) {
            // 尾块送完 → audio.end
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "{\"type\":\"audio.end\",\"id\":\"a%llu\",\"stream\":%d,"
                     "\"duration_ms\":%lu}",
                     (unsigned long long)s_utt_live.load(),
                     (int)s_stream_id.load(),
                     (unsigned long)s_mic_dur_ms.load());
            ws->Send(std::string(msg));
            s_mic_end.store(false);
            ESP_LOGI(TAG, "audio.end dur=%lums", (unsigned long)s_mic_dur_ms.load());
            break;
        } else {
            break;
        }
    }
}

// ── 扬声器任务:环 → codec 直写(16k PCM;I2S 阻塞=节流) ──
static void HermesSpkTask(void* arg) {
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    static int16_t chunk[512];   // 1024B/次
    bool armed = false;
    ESP_LOGI(TAG, "spk task started");
    while (!s_stop.load()) {
        if (!s_spk_active.load() || s_spk_ring == nullptr) {
            if (armed) armed = false;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        size_t used;
        size_t take;
        {
            std::lock_guard<std::mutex> lk(s_spk_mu);
            used = s_spk_head - s_spk_tail;
            take = used < 1024 ? used : 1024;
            take &= ~(size_t)1;   // 恒偶数字节(16bit 对齐)
            if (take > 0) {
                size_t pos = s_spk_tail & (s_spk_ring_cap - 1);
                size_t first = s_spk_ring_cap - pos;
                if (first > take) first = take;
                memcpy(chunk, s_spk_ring + pos, first);
                if (take > first) {
                    memcpy((uint8_t*)chunk + first, s_spk_ring, take - first);
                }
                s_spk_tail += take;
            }
        }
        if (take == 0) {
            if (s_spk_eof.load()) {
                s_spk_active.store(false);
                int cur = s_state.load();
                if (cur == H_SPEAKING) s_state.store(H_READY);
                {
                    std::lock_guard<std::mutex> lk(s_ui_mu);
                    s_last_text_us = now_us();   // 字幕 5s 滞留起点
                }
                ESP_LOGI(TAG, "tts drained");
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (!armed) {
            // 起播水位 512B(16ms):服务端按实时节奏,环只为平滑抖动
            if (used < 512) {
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            codec->EnableOutput(true);
            armed = true;
        }
        codec->OutputData(chunk, take / 2);   // DMA 满则阻塞=节流
        Application::GetInstance().GetAudioService().NotifyExternalOutput();
    }
    s_spk_exited.store(true);
    ESP_LOGI(TAG, "spk task exited");
    vTaskDelete(nullptr);
}

// 双环分配(可重入):阶梯 8192→4096→2048,各档按大小留余量(任务栈+
// WS 缓冲)。退出→快速重进的窗口里协议还没拆完/接口任务还没退净,堆正处
// 谷底,一次分配失败很常见——失败不致命,调用方每轮重试,堆回来环就回来。
static bool EnsureHermesRings() {
    for (int cap : {kMicRingCap, 2048}) {
        if (s_mic_ring != nullptr) break;
        int reserve = cap >= 4096 ? 8192 : 6144;
        int free_now = (int)heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
        if (free_now - cap < reserve) continue;
        s_mic_ring = (uint8_t*)malloc(cap);
        if (s_mic_ring != nullptr) {
            s_mic_ring_cap = cap;
            ESP_LOGI(TAG, "mic ring %dB", cap);
        }
    }
    for (int cap : {kSpkRingCap, 2048}) {
        if (s_spk_ring != nullptr) break;
        int reserve = cap >= 4096 ? 8192 : 6144;
        int free_now = (int)heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
        if (free_now - cap < reserve) continue;
        s_spk_ring = (uint8_t*)malloc(cap);
        if (s_spk_ring != nullptr) {
            s_spk_ring_cap = cap;
            ESP_LOGI(TAG, "spk ring %dB", cap);
        }
    }
    return s_mic_ring != nullptr && s_spk_ring != nullptr;
}

// ── 网络任务:连接/握手/心跳/上行 ──
static void HermesNetTask(void* arg) {
    uint32_t backoff_ms = 2000;
    ESP_LOGI(TAG, "net task started -> %s", s_server_url.c_str());

    // 环在本任务分配/释放(生命周期单一);等协议真的拆完再分配大块——
    // ResetProtocol 是投递到主任务的,不是同步的。不能放 StartSession:
    // 它在 LVGL 锁内调用,vTaskDelay 会冻屏。
    for (int w = 0; w < 60 && !s_stop.load() &&
                     !Application::GetInstance().ProtocolReleased();
         ++w) {
        vTaskDelay(pdMS_TO_TICKS(50));   // 通常几十 ms 拆完;最多等 3s
    }
    uint32_t last_ring_try = 0;
    bool ring_noted = false;
    if (!EnsureHermesRings()) {
        SetNote("内存不足,语音不可用", 5);
        ring_noted = true;
    }
    ESP_LOGI(TAG, "rings: mic=%d(%uB) spk=%d(%uB) (free=%u largest=%u)",
             s_mic_ring != nullptr, (unsigned)s_mic_ring_cap,
             s_spk_ring != nullptr, (unsigned)s_spk_ring_cap,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));

    // 会话准入门槛:异常碎片化的堆上带病开会话,TTS 流一来就会 operator new
    // 抛 bad_alloc → abort 重启(2026-12-06"查询系统状态"实锤:free=13280/
    // largest=2944 进场,tts start 即崩)。连不上也能活,分配抛异常活不了。
    // 门槛在环分配之后量:关键是最大连续块。会话内最大单笔 new=WS 收包
    // 路径(hub 按 40ms/1280B 分帧,TCP 段 1500B → receive_buffer_/payload/
    // current_message_ 三笔全部 ≤~3K)。阈值 3072 而非 4096:8K net 栈
    // 多吃 4K 大块后,健康开机的余量就在这一档(4096 会把健康开机拦死)。
    // wss 发送路径的 4437B TLS 写缓冲不归门槛管——分配失败=Send 失败=
    // 优雅断线轮换 LAN,能自愈;free 只做兜底。
    // 门槛必须可重试(2026-12-06 实锤):开机 ~12s 直进 Hermes 时协议拆除
    // /接口任务退净还在进行,堆在谷底(largest 3584)被一次性拒死=用户
    // 看到"内存不足";实测 ~20s 后堆自愈。先重试 10×3s(期间补环+显示
    // 连接中),仍不行才拒——重启不再是唯一恢复路径。
    bool refused = false;
    {
        int gate_tries = 0;
        while (true) {
            uint32_t fr = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
            uint32_t lg = heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT);
            if (lg >= 3072 && fr >= 5000) break;
            if (s_stop.load() || ++gate_tries > 10) {
                ESP_LOGE(TAG, "heap too fragmented for a session (free=%u largest=%u), refusing",
                         (unsigned)fr, (unsigned)lg);
                if (!s_stop.load()) {   // 用户主动退出时不误报
                    SetNote("内存不足 · 重启后恢复", 8);
                }
                AudioService::SetInputTap(nullptr);
                Application::GetInstance().GetAudioService().ForceInputActive(false);
                s_stop.store(true);   // spk 任务据此退出,环走下方统一清理
                s_state.store(H_OFF);
                refused = true;
                break;
            }
            s_state.store(H_CONNECTING);   // 重试期间 UI 显示连接中,不吓人
            ESP_LOGI(TAG, "gate retry %d/10 (free=%u largest=%u)",
                     gate_tries, (unsigned)fr, (unsigned)lg);
            vTaskDelay(pdMS_TO_TICKS(3000));
            EnsureHermesRings();   // 堆回来了先把环补上再量
        }
    }

    const char* urls[2] = {s_server_url.c_str(), kFallbackUrl};
    int url_idx = 0;
    if (s_net_stack_small.load()) {
        // 4K 栈做不了 wss TLS 握手(必栈溢出):只轮换 LAN;堆若一直拿
        // 不出 8K,退出重进会话会再试一次 8K 栈
        urls[0] = kFallbackUrl;
        urls[1] = kFallbackUrl;
        ESP_LOGW(TAG, "net stack 4K: wss disabled, LAN only");
    } else if (s_server_url == kFallbackUrl) {
        urls[0] = kFallbackUrl;
        urls[1] = kDefaultUrl;
    }
    while (!s_stop.load() && !refused) {
        // 每轮重试补环:协议拆除/接口任务退净/轮询任务退出都会还堆,
        // 回来就补上(进入会话头几秒堆在谷底,一次失败很常见)
        if ((s_mic_ring == nullptr || s_spk_ring == nullptr) &&
            now_ms() - last_ring_try > 1000) {
            last_ring_try = now_ms();
            if (EnsureHermesRings()) {
                ESP_LOGI(TAG, "rings recovered: mic=%u spk=%u (free=%u largest=%u)",
                         (unsigned)s_mic_ring_cap, (unsigned)s_spk_ring_cap,
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
                         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
                if (ring_noted) {
                    SetNote("语音已可用", 2);
                    ring_noted = false;
                }
            }
        }
        s_state.store(H_CONNECTING);
        std::unique_ptr<WebSocket> ws = Board::GetInstance().GetNetwork()->CreateWebSocket(2);
        if (ws == nullptr) {
            ESP_LOGW(TAG, "create ws failed");
            s_state.store(H_OFF);
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        ws->SetHeader("Sec-WebSocket-Protocol", "hermes-gadget.v1");
        ws->SetReceiveBufferSize(4096);
        ws->OnData(HermesOnWsData);

        if (!ws->Connect(urls[url_idx])) {
            ESP_LOGW(TAG, "ws connect failed: %s", urls[url_idx]);
            // 公网链失败(含 wss 握手撞上 8.5K 连续堆墙)→ 下一轮换 LAN 直连,
            // 再失败再换回来:两条链轮换,直到某条连上
            url_idx = 1 - url_idx;
            ws.reset();
            s_state.store(H_OFF);
            for (int w = 0; w < (int)backoff_ms / 100 && !s_stop.load(); ++w) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            backoff_ms = backoff_ms * 2 < 10000 ? backoff_ms * 2 : 10000;
            continue;
        }
        backoff_ms = 2000;
        s_ws = ws.get();
        s_last_rx_ms.store(now_ms());
        s_welcomed.store(false);
        s_state.store(H_HANDSHAKE);
        ws->Send(BuildHello());
        ESP_LOGI(TAG, "hello sent");

        uint32_t hs_start = now_ms();
        uint8_t frame[4 + kMicFrameBytes];

        while (!s_stop.load() && ws->IsConnected()) {
            // 1. 控制文本帧
            for (;;) {
                std::string msg;
                {
                    std::lock_guard<std::mutex> lk(s_tx_mu);
                    if (s_tx.empty()) break;
                    msg = s_tx.front();
                    s_tx.pop_front();
                }
                if (!ws->Send(msg)) break;
            }
            if (!ws->IsConnected()) break;

            // 2. 麦克风帧
            PumpMic(ws.get(), frame);
            if (!ws->IsConnected()) break;

            // 3. 握手超时 / 心跳超时
            uint32_t now = now_ms();
            if (!s_welcomed.load() && now - hs_start > 10000) {
                ESP_LOGW(TAG, "handshake timeout");
                break;
            }
            if (s_welcomed.load() && now - s_last_rx_ms.load() > (uint32_t)s_hb_s.load() * 3000) {
                ESP_LOGW(TAG, "server silent, reconnect");
                break;
            }

            vTaskDelay(pdMS_TO_TICKS(15));
        }

        s_ws = nullptr;
        bool clean_stop = s_stop.load();
        ws.reset();   // EspTcp 析构 join rx 任务,回调不会再进来
        SpkAbort();
        Application::GetInstance().GetAudioService().ForceInputActive(false);
        s_mic_open.store(false);
        s_mic_end.store(false);
        s_mic_cancel.store(false);
        s_state.store(H_OFF);
        if (!clean_stop) {
            ESP_LOGW(TAG, "disconnected, retry in %ums", backoff_ms);
            for (int w = 0; w < (int)backoff_ms / 100 && !s_stop.load(); ++w) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
        }
    }

    // 收尾:等扬声器任务退净后释放环(环由本任务分配/释放,生命周期单一)
    for (int i = 0; i < 100 && !s_spk_exited.load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    free(s_mic_ring); s_mic_ring = nullptr;
    free(s_spk_ring); s_spk_ring = nullptr;
    s_running.store(false);
    ESP_LOGI(TAG, "net task exited");
    vTaskDelete(nullptr);
}

// ═══════════════════════ HermesApp ══════════════════════════════

HermesApp& HermesApp::Get() {
    static HermesApp instance;
    return instance;
}

void HermesApp::Create(lv_obj_t* parent) {
    if (root_ != nullptr) return;

    s_last_status[0] = '\0';
    s_last_chat[0] = '\0';
    s_last_pair = false;

    root_ = lv_obj_create(parent);
    if (root_ == nullptr) return;   // 堆见底:失败回退,Enter 判空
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
    lv_label_set_text(status_label_, "Hermes");
    lv_obj_align(status_label_, LV_ALIGN_TOP_MID, 0, 8);

    // ── 头像(hermes.png,RGB565A8 透明底;描边=状态色,动效见 AnimTick) ──
    avatar_ = lv_image_create(root_);
    if (avatar_ == nullptr) { fail(); return; }
    lv_image_set_src(avatar_, &img_hermes_avatar);
    lv_obj_set_pos(avatar_, 77, 22);
    lv_obj_set_style_border_width(avatar_, 2, 0);
    lv_obj_set_style_border_color(avatar_, lv_color_hex(kFaceWarn), 0);
    lv_obj_set_style_border_opa(avatar_, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(avatar_, 0, 0);
    lv_obj_set_scrollbar_mode(avatar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(avatar_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(avatar_, LV_OBJ_FLAG_CLICKABLE);

    chat_label_ = lv_label_create(root_);
    if (chat_label_ == nullptr) { fail(); return; }
    // 底部字幕:滚动容器 + 自动高度标签(全文流式,滚到最新)
    chat_box_ = lv_obj_create(root_);
    if (chat_box_ == nullptr) { fail(); return; }
    lv_obj_set_size(chat_box_, 216, 64);
    lv_obj_set_pos(chat_box_, 12, 224);
    lv_obj_set_style_bg_opa(chat_box_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(chat_box_, 0, 0);
    lv_obj_set_style_pad_all(chat_box_, 0, 0);
    lv_obj_set_scrollbar_mode(chat_box_, LV_SCROLLBAR_MODE_OFF);

    chat_label_ = lv_label_create(chat_box_);
    if (chat_label_ == nullptr) { fail(); return; }
    lv_obj_set_width(chat_label_, 208);   // 出生即最终宽度(渲染大坑)
    lv_label_set_long_mode(chat_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(chat_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(chat_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(chat_label_, "");

    pair_label_ = lv_label_create(root_);
    if (pair_label_ == nullptr) { fail(); return; }
    lv_obj_set_style_text_font(pair_label_, &font_pixel_clock_20, 0);
    lv_obj_set_style_text_color(pair_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(pair_label_, "");
    lv_obj_align(pair_label_, LV_ALIGN_TOP_MID, 0, 136);
    lv_obj_add_flag(pair_label_, LV_OBJ_FLAG_HIDDEN);

    hint_label_ = lv_label_create(root_);
    if (hint_label_ == nullptr) { fail(); return; }
    lv_obj_set_style_text_font(hint_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(hint_label_, lv_color_hex(C_DIM), 0);
    lv_label_set_text(hint_label_, "OK 说话 · 上下音量 · 长按退出");
    lv_obj_align(hint_label_, LV_ALIGN_BOTTOM_MID, 0, -6);

    // UI 轮询定时器(150ms:状态文本 + 头像动画;rx 任务不直接碰 LVGL)
    ui_timer_ = lv_timer_create([](lv_timer_t*) {
        HermesApp::Get().RefreshUi();
        HermesApp::Get().AnimTick();
    }, 150, nullptr);
    lv_timer_pause(ui_timer_);

    lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
}

void HermesApp::fail() {
    // Create 分阶段判空回退(radio/flappy 模板)
    ESP_LOGE(TAG, "create failed (free=%u largest=%u)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
    if (root_ != nullptr) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    status_label_ = chat_label_ = pair_label_ = hint_label_ = nullptr;
    chat_box_ = nullptr;
    avatar_ = nullptr;
}

void HermesApp::AnimTick() {
    // 边框语义(用户定稿):录音=红闪 播报=绿闪 未连接=橙常显 其余无边框。
    // 动效仅 set_pos/样式(border_width 变更走样式刷新,tools 行高亮同款已
    // 验证);位置没变不重绘。
    if (root_ == nullptr || avatar_ == nullptr) return;
    static int s_phase = 0;
    static int s_last_x = -1, s_last_y = -1;
    static bool s_border_on = false;
    static bool s_border_lit = false;   // 闪烁当前亮/灭(含常显=真)
    static uint32_t s_last_col = 0;
    ++s_phase;
    uint32_t now = now_ms();
    int st = s_state.load();

    // ── 边框状态 ──
    bool on;
    bool blink;
    uint32_t col = 0;
    if (st == H_RECORDING) {
        on = true; blink = true; col = kFaceRec;
    } else if (st == H_SPEAKING) {
        on = true; blink = true; col = kFaceOk;
    } else if (st == H_OFF || st == H_UNPAIRED) {
        on = true; blink = false; col = kFaceWarn;
    } else {
        on = false; blink = false;
    }

    if (!on) {
        if (s_border_on) {
            lv_obj_set_style_border_width(avatar_, 0, 0);
            s_border_on = false;
        }
    } else {
        if (!s_border_on) {
            lv_obj_set_style_border_width(avatar_, 2, 0);
            s_border_on = true;
            s_last_col = 0;   // 强制颜色刷新
        }
        bool lit = !blink || (s_phase & 1);
        if (col != s_last_col) {
            lv_obj_set_style_border_color(avatar_, lv_color_hex(col), 0);
            s_last_col = col;
        }
        if (lit != s_border_lit) {
            lv_obj_set_style_border_opa(
                avatar_, lit ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
            s_border_lit = lit;
        }
    }

    // ── 动效:说话/录音上下轻点,思考左右轻晃,静息静止 ──
    int x = 77, y = 22;
    if (st == H_SPEAKING || st == H_RECORDING) {
        y = 22 + (s_phase & 1);
    } else if (st == H_THINKING) {
        x = 77 + ((s_phase / 2) % 2);
    }
    if (x != s_last_x || y != s_last_y) {
        lv_obj_set_pos(avatar_, x, y);
        s_last_x = x;
        s_last_y = y;
    }
}

void HermesApp::RefreshUi() {
    if (root_ == nullptr || status_label_ == nullptr) return;

    char status[96];
    char chat[768];
    bool show_pair = false;
    const char* pair_text = "";
    {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        int64_t now = now_us();
        // 对话文字驻留 30s 后自动清空(回复不必一直占屏)
        if ((s_user[0] != '\0' || s_reply[0] != '\0') &&
            now - s_last_text_us > (int64_t)kTextHoldMs * 1000) {
            s_user[0] = '\0';
            s_reply[0] = '\0';
        }
        if (s_note[0] != '\0' && now < s_note_until_us) {
            snprintf(status, sizeof(status), "%s", s_note);
        } else {
            // 顶部只在没连上时提示;已连接各状态由头像表达(底部已有键位提示)
            int st = s_state.load();
            if (st == H_OFF || st == H_UNPAIRED) {
                snprintf(status, sizeof(status), "未连接");
            } else {
                status[0] = '\0';
            }
        }
        if (s_state.load() == H_UNPAIRED && s_pair_code[0] != '\0') {
            show_pair = true;
            pair_text = s_pair_code;
            snprintf(chat, sizeof(chat), "%s", s_pair_cmd);
        } else {
            // 底部字幕:全文流式显示(deltas 实时到→文字实时长),容器滚到
            // 底=始终看最新;播完滞留 5s 清(小智同款跟读感)
            int st = s_state.load();
            bool linger = (st == H_READY && s_last_text_us != 0 &&
                           now - s_last_text_us < 5 * 1000000LL);
            if (s_reply[0] != '\0' && (st == H_THINKING || st == H_SPEAKING || linger)) {
                snprintf(chat, sizeof(chat), "H: %s", s_reply);
            } else {
                chat[0] = '\0';
            }
        }
    }

    if (strcmp(status, s_last_status) != 0) {
        lv_label_set_text(status_label_, status);
        snprintf(s_last_status, sizeof(s_last_status), "%s", status);
    }
    if (strcmp(chat, s_last_chat) != 0) {
        lv_label_set_text(chat_label_, chat);
        snprintf(s_last_chat, sizeof(s_last_chat), "%s", chat);
        if (chat_box_ != nullptr) {
            lv_obj_scroll_to_y(chat_box_, LV_COORD_MAX, LV_ANIM_OFF);   // 跟最新
        }
    }
    if (show_pair != s_last_pair) {
        if (show_pair) {
            lv_obj_clear_flag(pair_label_, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(pair_label_, pair_text);
        } else {
            lv_obj_add_flag(pair_label_, LV_OBJ_FLAG_HIDDEN);
        }
        s_last_pair = show_pair;
    } else if (show_pair && strcmp(pair_text, lv_label_get_text(pair_label_)) != 0) {
        lv_label_set_text(pair_label_, pair_text);
    }
}

// ── 会话启停 ──
void HermesApp::StartSession() {
    if (s_running.load()) return;
    s_stop.store(false);
    s_spk_exited.store(false);
    s_state.store(H_OFF);

    // 分时共存:小智协议(MQTT/TLS 15-25K)与小机会话互斥——
    // 进会话先拆协议(异步 Schedule,net 任务起播前 600ms 错峰),
    // 顺手释放懒建解码器;退出路径在 restore 定时器里重建(9f22d6b 组合)
    Board::GetInstance().GetDisplay()->ReleaseCachesForMemory();
    Application::GetInstance().ResetProtocol();
    // Opus 解码器/重采样器改常驻(同 idea):碎堆上释放后再也建不回来,
    // 退出后小智 TTS 会哑(2026-12-06 decoder precreated FAILED 实锤)
    AudioService::SetInputTap(&HermesMicTap);

    MicFlush();
    {
        std::lock_guard<std::mutex> lk(s_spk_mu);
        s_spk_head = s_spk_tail = 0;
    }
    s_mic_open.store(false);
    s_mic_end.store(false);
    s_mic_cancel.store(false);
    s_hb_s.store(20);
    {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        s_user[0] = s_reply[0] = s_note[0] = s_pair_code[0] = s_pair_cmd[0] = '\0';
        s_note_until_us = 0;
    }
    s_running.store(true);
    // wss 公网链的 TLS 握手是深栈路径(回溯:WebSocket::Connect→EspSsl→
    // mbedtls_ssl_handshake→x509 证书验签→SHA-512),4K 栈必溢出——
    // 2026-12-06 f937e38 上机 Stack protection fault 三连实锤,结构解法
    // 抬高堆后 wss 首次真正走到验签才暴露。本项目 TLS 任务 ≥8K 是老结论
    // (idea APP 同款:4K 时栈溢出伪装成 x509 ALLOC)。8K 拿不出(开机
    // 早期/碎堆)降 4K+仅 LAN,退出重进再试。
    BaseType_t net_ok = xTaskCreate(HermesNetTask, "hermes_net", 8192, nullptr, 2, nullptr);
    if (net_ok != pdPASS) {
        s_net_stack_small.store(true);
        net_ok = xTaskCreate(HermesNetTask, "hermes_net", 4096, nullptr, 2, nullptr);
        ESP_LOGW(TAG, "net 8K stack unavailable, fallback 4K + LAN only "
                      "(free=%u largest=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
    } else {
        s_net_stack_small.store(false);
    }
    BaseType_t spk_ok = pdPASS;
    if (net_ok == pdPASS) {
        spk_ok = xTaskCreate(HermesSpkTask, "hermes_spk", 3072, nullptr, 1, nullptr);
    }
    if (net_ok != pdPASS || spk_ok != pdPASS) {
        ESP_LOGE(TAG, "task create failed (net=%d spk=%d)", (int)net_ok, (int)spk_ok);
        AudioService::SetInputTap(nullptr);
        s_stop.store(true);
        if (net_ok != pdPASS) {
            s_running.store(false);   // 没有网络任务来收尾,只能自己清
        }
        // 网络任务在、扬声器任务没建起来:s_running 留给网络任务退出时清——
        // 它退出会释放全局环,提前清掉的话新一轮会话可能和它抢环
        SetNote("任务创建失败", 5);
    }
}

bool HermesApp::SessionRunning() {
    return s_running.load();
}

void HermesApp::StopSession() {
    AudioService::SetInputTap(nullptr);
    Application::GetInstance().GetAudioService().ForceInputActive(false);
    s_stop.store(true);
    s_mic_open.store(false);
    s_spk_active.store(false);
    s_state.store(H_OFF);

    // 退出收尾交给 Application 的 1Hz 服务(RequestProtocolRestore):
    // 它等本 APP 的任务退净、释放录音环后收尾。2026-12-06 起退出不再重连
    // 小智协议(小智入口懒重建)——避免拆建 churn 把堆打到谷底。
    // Destroy 不等待(LVGL 锁内等待会饿死 taskLVGL);也不在本 APP 挂
    // LVGL 定时器——Destroy 会清本 APP 的定时器,想法就是这么把恢复弄丢的。
    Application::GetInstance().RequestProtocolRestore();
}

// ── 对讲控制 ──
// 开麦错峰定时器:StartTalk 瞬间的麦克风重开(I2S disable/enable+ES8311
// I2C 重配,ReadAudioData 唤醒即 ReopenInput)与 WiFi 发送同刻互踩会打死
// TX——53f96a4 想法 APP 同款 gremlin,2026-12-06 Hermes 实锤(audio.start
// 发出后 hub 零入站,net 任务冻死在阻塞 send(),TCP 队列憋 ~8K 堆)。
// 开麦延迟 300ms,让 audio.start 与首发帧先干净发出。
static esp_timer_handle_t s_mic_arm_timer = nullptr;
static void MicArmTimerCb(void*) {
    if (s_mic_open.load() && !s_stop.load()) {
        Application::GetInstance().GetAudioService().ForceInputActive(true);
    }
}

static void StartTalk() {
    if (s_state.load() != H_READY && s_state.load() != H_THINKING &&
        s_state.load() != H_SPEAKING) return;
    if (s_mic_ring == nullptr || s_spk_ring == nullptr) {
        SetNote("内存不足,语音不可用", 4);
        return;
    }
    SpkAbort();
    uint32_t uid = s_utt.fetch_add(1) + 1;
    s_utt_live.store(uid);
    uint8_t sid = s_stream_id.fetch_add(1) + 1;
    if (s_stream_id.load() == 0) s_stream_id.store(1);
    s_mic_seq.store(0);
    s_mic_dur_ms.store(0);
    MicFlush();
    s_mic_cancel.store(false);
    s_mic_end.store(false);
    s_mic_open.store(true);
    s_rec_start_ms = now_ms();
    {
        std::lock_guard<std::mutex> lk(s_ui_mu);
        s_reply[0] = '\0';
        s_user[0] = '\0';
    }
    char msg[160];
    snprintf(msg, sizeof(msg),
             "{\"type\":\"audio.start\",\"id\":\"a%lu\",\"stream\":%d,"
             "\"rate\":16000,\"format\":\"pcm16\",\"mode\":\"tap\"}",
             (unsigned long)uid, (int)sid);
    EnqueueText(msg);
    // 无唤醒词模型:输入任务默认挂起,录音期强制读麦(tap 才有数据)。
    // 开麦(重开风暴)延迟 300ms 错峰——见 s_mic_arm_timer 注释。
    if (s_mic_arm_timer == nullptr) {
        const esp_timer_create_args_t t = {
            .callback = MicArmTimerCb, .arg = nullptr, .name = "hermes_mic_arm"};
        esp_timer_create(&t, &s_mic_arm_timer);
    }
    if (s_mic_arm_timer != nullptr) {
        esp_timer_stop(s_mic_arm_timer);   // 快速连按防重入
        esp_timer_start_once(s_mic_arm_timer, 300 * 1000);
    } else {
        Application::GetInstance().GetAudioService().ForceInputActive(true);
    }
    s_state.store(H_RECORDING);
    ESP_LOGI(TAG, "talk start uid=%lu sid=%d", (unsigned long)uid, (int)sid);
}

static void StopTalk(bool send) {
    if (!s_mic_open.exchange(false)) return;
    if (s_mic_arm_timer != nullptr) esp_timer_stop(s_mic_arm_timer);
    Application::GetInstance().GetAudioService().ForceInputActive(false);
    uint32_t dur = now_ms() - s_rec_start_ms;
    s_mic_dur_ms.store(dur);
    if (send && dur >= 250) {
        s_mic_end.store(true);   // 网络任务发尾块+audio.end
        s_state.store(H_THINKING);
        ESP_LOGI(TAG, "talk stop -> send (dur=%lums)", (unsigned long)dur);
    } else {
        s_mic_cancel.store(true);
        if (send) SetNote("太短了,再按一次说话", 3);
        s_state.store(H_READY);
        ESP_LOGI(TAG, "talk cancelled (dur=%lums)", (unsigned long)dur);
    }
}

static void CancelTurn() {
    bool was_rec = s_mic_open.load();
    if (was_rec) StopTalk(false);
    EnqueueText("{\"type\":\"cancel\"}");
    SpkAbort();
    SetNote("已取消", 2);
    if (!was_rec && s_state.load() != H_READY) s_state.store(H_READY);
}

static void AdjustVolume(int delta) {
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    int v = codec->output_volume() + delta;
    if (v < 1) v = 1;
    if (v > 100) v = 100;
    codec->SetOutputVolume(v);
    char note[32];
    snprintf(note, sizeof(note), "音量 %d", v);
    SetNote(note, 1);
}

void HermesApp::Enter() {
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

    // 首次进入:加载身份(NVS)后开会话;旧会话收尾中则等退净再开
    LoadIdentity();
    if (s_running.load()) {
        if (enter_timer_ == nullptr) {
            enter_timer_ = lv_timer_create([](lv_timer_t* t) {
                HermesApp& app = HermesApp::Get();
                lv_timer_delete(t);
                app.enter_timer_ = nullptr;
                if (app.Active() && !s_running.load()) app.StartSession();
            }, 300, nullptr);
        } else {
            lv_timer_reset(enter_timer_);
        }
        return;
    }
    StartSession();
}

void HermesApp::Leave() {
    // 仅隐藏(UI);会话由 Destroy 结束(SwitchApp/退出均走 Destroy)
    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
        if (root_ != nullptr && active_) {
            lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
            active_ = false;
            if (ui_timer_ != nullptr) lv_timer_pause(ui_timer_);
        }
        lvgl_port_unlock();
    }
}

void HermesApp::Destroy() {
    Leave();
    StopSession();
    if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        if (ui_timer_ != nullptr) { lv_timer_delete(ui_timer_); ui_timer_ = nullptr; }
        if (enter_timer_ != nullptr) { lv_timer_delete(enter_timer_); enter_timer_ = nullptr; }
        if (root_ != nullptr) {
            lv_obj_delete(root_);
            root_ = nullptr;
        }
        status_label_ = chat_label_ = pair_label_ = hint_label_ = nullptr;
        lvgl_port_unlock();
    }
}

void HermesApp::Wake() {
    // 闲置黑屏后的按键唤醒:亮屏+重开会话。主任务(Schedule)调用。
    TouchActivity();
    if (s_screen_off) {
        s_screen_off = false;
        auto* backlight = Board::GetInstance().GetBacklight();
        if (backlight != nullptr) {
            uint8_t target = s_saved_bright != 0 ? s_saved_bright : 75;
            backlight->SetBrightness(target, false);
            ESP_LOGI(TAG, "wake: brightness %u", target);
        }
    }
    if (!s_running.load()) {
        StartSession();   // 内部自清 s_stop;s_running 期间(收尾中)跳过
    }
}

void HermesApp::HandleKey(int key) {
    if (!active_ || root_ == nullptr) return;
    TouchActivity();
    switch (key) {
        case 0: AdjustVolume(+10); break;    // UP:音量+
        case 1: AdjustVolume(-10); break;    // DOWN:音量-
        case 2:                              // OK:说话/发送
            if (s_mic_open.load()) StopTalk(true);
            else StartTalk();
            break;
        case 5: CancelTurn(); break;         // DOWN 长按:取消当前对话
        default: break;
    }
}
