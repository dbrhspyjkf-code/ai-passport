// hermes_app.cc —— Hermes 对讲(hermes-gadget.v1 客户端)。
// 协议参考 M5Tab5 app_hermes(与 OrangePi gadget 网关实测互通):
//   ws(/gadget) → hello → challenge{nonce} → auth{mac|key} → welcome{paired}
//   语音: audio.start(tap) → 二进制帧[4B头:0x01,stream,seq_le16 + PCM16] → audio.end
//   下行: audio.start{rate=16000} → 二进制帧 → audio.end;文本: transcript/reply.delta/reply
//
// C3 资源纪律(全部为实测教训):
//   - 会话期单住户:ResetProtocol 拆 MQTT/TLS(15-25K)+ReleaseRadioMemory(opus 解码器)
//     +Poller Stop;退出后延时恢复(等任务退净,见 restore_timer_)
//   - LVGL 对象 5 个,文本只 set_text(渲染大坑:出生后改宽度不渲染)
//   - 任务栈 net=4096/spk=3072(radio_stream 同级);环 8K×2 且堆不足则不分配
//   - Destroy 不等任务(持 LVGL 锁等待会饿死 taskLVGL);任务自退后 free 环

#include "hermes_app.h"
#include "hermes_crypto.h"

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

#define TAG "hermes"

// 深色底(同工具文件夹),文字走主题
#define C_BG theme::bg()
#define C_FG theme::fg()
#define C_DIM theme::dim()
#define C_HINT theme::hint()

// 头像配色(Tab5 orb 语义:青=常态 红=录音 橙=待配对 绿=开心 暗=离线)
static constexpr uint32_t kFaceAccent = 0x36CFC9;
static constexpr uint32_t kFaceRec = 0xFF453A;
static constexpr uint32_t kFaceWarn = 0xFF9F0A;
static constexpr uint32_t kFaceOk = 0x30D158;

// 开心窗(收到完整回答后微笑 1.6s;rx 任务写,LVGL 读)
static std::atomic<uint32_t> s_happy_until_ms{0};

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

static constexpr const char* kDefaultUrl = "ws://192.168.1.200:8765/gadget";
static constexpr const char* kDeviceName = "AI Passport";
static constexpr const char* kFirmware = "1.0.0";
static constexpr int kMicRingCap = 8192;   // 2 的幂;256ms @16k mono
static constexpr int kSpkRingCap = 8192;   // 256ms;服务端按实时节奏下发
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
static char s_user[224];      // "你: …"
static char s_reply[448];     // "H: …"(reply.delta 追加)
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
    if (kMicRingCap - used < len) return;   // 满:丢新(录音期网络停顿才可能)
    size_t pos = s_mic_head & (kMicRingCap - 1);
    size_t first = kMicRingCap - pos;
    if (first > len) first = len;
    memcpy(s_mic_ring + pos, p, first);
    if (len > first) memcpy(s_mic_ring, p + first, len - first);
    s_mic_head += len;
}

static size_t MicPop(uint8_t* dst, size_t len) {
    std::lock_guard<std::mutex> lk(s_mic_mu);
    size_t used = s_mic_head - s_mic_tail;
    if (used < len) return 0;
    size_t pos = s_mic_tail & (kMicRingCap - 1);
    size_t first = kMicRingCap - pos;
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
    if (kSpkRingCap - used < len) return;   // 满:丢新(I2S 阻塞节流兜底)
    size_t pos = s_spk_head & (kSpkRingCap - 1);
    size_t first = kSpkRingCap - pos;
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
            s_happy_until_ms.store(now_ms() + 1600);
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
            {
                std::lock_guard<std::mutex> lk(s_spk_mu);
                s_spk_head = s_spk_tail = 0;
            }
            s_spk_stream.store((uint8_t)(stream->valueint & 0xFF));
            s_spk_eof.store(false);
            s_spk_active.store(true);
            int cur = s_state.load();
            if (cur == H_THINKING || cur == H_READY) s_state.store(H_SPEAKING);
            ESP_LOGI(TAG, "tts start stream=%d", stream->valueint);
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

static void LoadIdentity() {
    if (!s_device_id.empty()) return;
    {
        Settings st("hermes", true);
        s_server_url = st.GetString("url", kDefaultUrl);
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
    ESP_LOGI(TAG, "identity: %s @ %s", s_device_id.c_str(), s_server_url.c_str());
}

static std::string BuildHello() {
    cJSON* h = cJSON_CreateObject();
    cJSON_AddStringToObject(h, "type", "hello");
    cJSON_AddNumberToObject(h, "proto", 1);
    cJSON_AddStringToObject(h, "device_id", s_device_id.c_str());
    cJSON_AddStringToObject(h, "name", kDeviceName);
    cJSON_AddStringToObject(h, "board", "folo-ai-passport");
    cJSON_AddStringToObject(h, "firmware", kFirmware);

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
                size_t pos = s_spk_tail & (kSpkRingCap - 1);
                size_t first = kSpkRingCap - pos;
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

// ── 网络任务:连接/握手/心跳/上行 ──
static void HermesNetTask(void* arg) {
    uint32_t backoff_ms = 2000;
    ESP_LOGI(TAG, "net task started -> %s", s_server_url.c_str());

    // 环在本任务分配/释放(生命周期单一);等协议拆除落地再分配
    // 大块(radio 同款错峰)。不能放 StartSession:它在 LVGL 锁内调用,
    // vTaskDelay 会冻屏。
    for (int w = 0; w < 6 && !s_stop.load(); ++w) vTaskDelay(pdMS_TO_TICKS(100));
    if (s_mic_ring == nullptr) {
        int free_now = (int)heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
        s_mic_ring = (free_now - kMicRingCap >= 10240)
                         ? (uint8_t*)malloc(kMicRingCap) : nullptr;
    }
    if (s_spk_ring == nullptr) {
        int free_now = (int)heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
        s_spk_ring = (free_now - kSpkRingCap >= 10240)
                         ? (uint8_t*)malloc(kSpkRingCap) : nullptr;
    }
    ESP_LOGI(TAG, "rings: mic=%d spk=%d (free=%u largest=%u)",
             s_mic_ring != nullptr, s_spk_ring != nullptr,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
    if (s_mic_ring == nullptr || s_spk_ring == nullptr) {
        SetNote("内存不足,语音不可用", 5);
    }

    while (!s_stop.load()) {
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

        if (!ws->Connect(s_server_url.c_str())) {
            ESP_LOGW(TAG, "ws connect failed");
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

    // ── 动画头像(Tab5 orb 脸;全部出生即终尺寸,动效只动位置/显隐/色) ──
    orb_ring_ = lv_obj_create(root_);
    if (orb_ring_ == nullptr) { fail(); return; }
    lv_obj_set_size(orb_ring_, 68, 68);
    lv_obj_set_pos(orb_ring_, 86, 26);
    lv_obj_set_style_radius(orb_ring_, 34, 0);
    lv_obj_set_style_bg_opa(orb_ring_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(orb_ring_, 3, 0);
    lv_obj_set_style_border_color(orb_ring_, lv_color_hex(kFaceAccent), 0);
    lv_obj_set_style_border_opa(orb_ring_, LV_OPA_30, 0);
    lv_obj_set_style_pad_all(orb_ring_, 0, 0);
    lv_obj_set_scrollbar_mode(orb_ring_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(orb_ring_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(orb_ring_, LV_OBJ_FLAG_CLICKABLE);

    orb_ = lv_obj_create(root_);
    if (orb_ == nullptr) { fail(); return; }
    lv_obj_set_size(orb_, 56, 56);
    lv_obj_set_pos(orb_, 92, 32);
    lv_obj_set_style_radius(orb_, 28, 0);
    lv_obj_set_style_bg_color(orb_, lv_color_hex(0x10263A), 0);
    lv_obj_set_style_bg_opa(orb_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(orb_, 2, 0);
    lv_obj_set_style_border_color(orb_, lv_color_hex(kFaceAccent), 0);
    lv_obj_set_style_pad_all(orb_, 0, 0);
    lv_obj_set_scrollbar_mode(orb_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(orb_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(orb_, LV_OBJ_FLAG_CLICKABLE);

    auto mk_part = [this](lv_obj_t*& part, lv_obj_t* parent, int w, int h, int x, int y, int r) {
        part = lv_obj_create(parent);
        if (part == nullptr) { fail(); return false; }
        lv_obj_set_size(part, w, h);
        lv_obj_set_pos(part, x, y);
        lv_obj_set_style_radius(part, r, 0);
        lv_obj_set_style_bg_color(part, lv_color_hex(kFaceAccent), 0);
        lv_obj_set_style_bg_opa(part, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(part, 0, 0);
        lv_obj_set_style_pad_all(part, 0, 0);
        lv_obj_set_scrollbar_mode(part, LV_SCROLLBAR_MODE_OFF);
        lv_obj_clear_flag(part, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(part, LV_OBJ_FLAG_CLICKABLE);
        return true;
    };
    if (!mk_part(eye_l_, orb_, 6, 9, 16, 17, 3)) return;
    if (!mk_part(eye_r_, orb_, 6, 9, 34, 17, 3)) return;
    if (!mk_part(mouth_, orb_, 16, 5, 20, 37, 2)) return;
    if (!mk_part(mouth_open_, orb_, 12, 10, 22, 32, 4)) return;
    if (!mk_part(mouth_smile_, orb_, 24, 8, 16, 34, 4)) return;
    lv_obj_add_flag(mouth_open_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(mouth_smile_, LV_OBJ_FLAG_HIDDEN);

    chat_label_ = lv_label_create(root_);
    if (chat_label_ == nullptr) { fail(); return; }
    // 出生即最终尺寸(渲染大坑);固定 216×176(≈9 行),超长截断加
    // 省略号——不与底部键位提示重叠
    lv_obj_set_size(chat_label_, 216, 176);
    lv_label_set_long_mode(chat_label_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(chat_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(chat_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(chat_label_, "");
    lv_obj_align(chat_label_, LV_ALIGN_TOP_LEFT, 12, 104);

    pair_label_ = lv_label_create(root_);
    if (pair_label_ == nullptr) { fail(); return; }
    lv_obj_set_style_text_font(pair_label_, &font_pixel_clock_20, 0);
    lv_obj_set_style_text_color(pair_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(pair_label_, "");
    lv_obj_align(pair_label_, LV_ALIGN_TOP_MID, 0, 150);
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
    orb_ring_ = orb_ = eye_l_ = eye_r_ = nullptr;
    mouth_ = mouth_open_ = mouth_smile_ = nullptr;
}

void HermesApp::AnimTick() {
    // C3 纪律:仅 set_pos / 显隐 / 样式色与透明度(set_size 不渲染)。
    // 静态变量仅本函数访问,且只在 LVGL 任务运行(单实例)。
    if (root_ == nullptr || orb_ == nullptr) return;

    // ── 深度省电:READY 态闲置 2 分钟 → 断开会话 + 黑屏 ──
    // 闲置钟用 IdleDim(按键同一来源);对话中(RECORDING/THINKING/
    // SPEAKING)不算闲置,turn.end 后若总闲置已超时则随之触发。
    if (!s_screen_off && s_state.load() == H_READY && s_running.load() &&
        IdleDim::Get().idle_ms() >= kIdleSaveMs) {
        auto* backlight = Board::GetInstance().GetBacklight();
        if (backlight != nullptr) {
            uint8_t cur = backlight->brightness();
            s_saved_bright = cur > 8 ? cur : 75;   // 与 IdleDim 兜底一致
            backlight->SetBrightness(0, false);
            s_screen_off = true;
            StopSession();   // 断 WS+收任务+释放环(状态→OFF)
            ESP_LOGI(TAG, "idle %us: disconnect + screen off",
                     (unsigned)(IdleDim::Get().idle_ms() / 1000));
        }
    }

    static uint32_t s_next_blink_ms = 0;
    static uint32_t s_blink_until_ms = 0;
    static int s_phase = 0;
    ++s_phase;
    uint32_t now = now_ms();
    int st = s_state.load();

    // ── 状态色(Tab5 语义) ──
    uint32_t col = kFaceAccent;
    if (st == H_RECORDING) col = kFaceRec;
    else if (st == H_UNPAIRED) col = kFaceWarn;
    else if (st == H_OFF) col = C_DIM;
    if (st == H_READY && now < s_happy_until_ms.load()) col = kFaceOk;
    lv_color_t c = lv_color_hex(col);
    lv_obj_set_style_border_color(orb_, c, 0);
    lv_obj_set_style_border_color(orb_ring_, c, 0);
    lv_obj_set_style_bg_color(eye_l_, c, 0);
    lv_obj_set_style_bg_color(eye_r_, c, 0);
    lv_obj_set_style_bg_color(mouth_, c, 0);
    lv_obj_set_style_bg_color(mouth_open_, c, 0);
    lv_obj_set_style_bg_color(mouth_smile_, c, 0);

    // ── 呼吸环:活跃态脉冲,静息低透明 ──
    bool busy = (st == H_RECORDING || st == H_THINKING || st == H_SPEAKING);
    lv_obj_set_style_border_opa(
        orb_ring_, busy ? ((s_phase & 1) ? LV_OPA_70 : LV_OPA_20) : LV_OPA_30, 0);

    // ── 眼睛:眨眼(静息态)/思考游移/录音微抬 ──
    if (s_next_blink_ms == 0) s_next_blink_ms = now + 2000;
    if (!busy) {
        if (now >= s_next_blink_ms) {
            s_blink_until_ms = now + 140;
            s_next_blink_ms = now + 2200 + (esp_random() % 2200);
        }
    } else {
        s_blink_until_ms = 0;
    }
    bool blink_now = (!busy && s_blink_until_ms != 0 && now < s_blink_until_ms);
    int ex = 16, ey = 17;
    if (st == H_RECORDING) ey = 14;
    if (st == H_THINKING) {
        int p = (s_phase / 2) % 3;   // ~900ms 一轮
        ex = 16 + (p == 0 ? -3 : (p == 1 ? 3 : 0));
    }
    lv_obj_set_pos(eye_l_, ex, ey);
    lv_obj_set_pos(eye_r_, ex + 18, ey);
    if (blink_now) {
        lv_obj_add_flag(eye_l_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(eye_r_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_clear_flag(eye_l_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(eye_r_, LV_OBJ_FLAG_HIDDEN);
    }

    // ── 嘴:说话/录音开合,答毕微笑,其余小嘴 ──
    bool m_small = true, m_open = false, m_smile = false;
    if (st == H_SPEAKING || st == H_RECORDING) {
        m_small = (s_phase & 1);
        m_open = !m_small;
    } else if (st == H_READY && now < s_happy_until_ms.load()) {
        m_small = false;
        m_smile = true;
    }
    if (m_small) lv_obj_clear_flag(mouth_, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(mouth_, LV_OBJ_FLAG_HIDDEN);
    if (m_open) lv_obj_clear_flag(mouth_open_, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(mouth_open_, LV_OBJ_FLAG_HIDDEN);
    if (m_smile) lv_obj_clear_flag(mouth_smile_, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(mouth_smile_, LV_OBJ_FLAG_HIDDEN);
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
        } else if (s_user[0] == '\0' && s_reply[0] == '\0') {
            chat[0] = '\0';
        } else if (s_reply[0] == '\0') {
            snprintf(chat, sizeof(chat), "%s", s_user);
        } else if (s_user[0] == '\0') {
            snprintf(chat, sizeof(chat), "H: %s", s_reply);
        } else {
            snprintf(chat, sizeof(chat), "%s\nH: %s", s_user, s_reply);
        }
    }

    if (strcmp(status, s_last_status) != 0) {
        lv_label_set_text(status_label_, status);
        snprintf(s_last_status, sizeof(s_last_status), "%s", status);
    }
    if (strcmp(chat, s_last_chat) != 0) {
        lv_label_set_text(chat_label_, chat);
        snprintf(s_last_chat, sizeof(s_last_chat), "%s", chat);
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
    Application::GetInstance().GetAudioService().ReleaseRadioMemory();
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
    if (xTaskCreate(HermesNetTask, "hermes_net", 4096, nullptr, 2, nullptr) != pdPASS ||
        xTaskCreate(HermesSpkTask, "hermes_spk", 3072, nullptr, 1, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        AudioService::SetInputTap(nullptr);
        s_stop.store(true);
        s_running.store(false);
        SetNote("任务创建失败", 5);
    }
}

void HermesApp::StopSession() {
    AudioService::SetInputTap(nullptr);
    Application::GetInstance().GetAudioService().ForceInputActive(false);
    s_stop.store(true);
    s_mic_open.store(false);
    s_spk_active.store(false);
    s_state.store(H_OFF);

    // 退出收尾:等任务退净(环释放后堆才干净)→ 预热解码器 + 重建小智
    // 协议(趁堆干净,MQTT/TLS 抢占前;radio 时代验证过的顺序)。
    // Destroy 不等待(LVGL 锁内等待会饿死 taskLVGL),用定时器轮询。
    if (restore_timer_ != nullptr) return;
    restore_timer_ = lv_timer_create([](lv_timer_t* t) {
        HermesApp& app = HermesApp::Get();
        if (s_running.load()) return;   // 任务收尾中(net 任务最多 Connect 超时 10s)
        lv_timer_delete(t);
        app.restore_timer_ = nullptr;
        Application::GetInstance().GetAudioService().PrecreateDecoder();
        Application::GetInstance().ReinitProtocolForRadio();
        ESP_LOGI(TAG, "protocol restored for xiaozhi");
    }, 800, nullptr);
}

// ── 对讲控制 ──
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
    // 无唤醒词模型:输入任务默认挂起,录音期强制读麦(tap 才有数据)
    Application::GetInstance().GetAudioService().ForceInputActive(true);
    s_state.store(H_RECORDING);
    ESP_LOGI(TAG, "talk start uid=%lu sid=%d", (unsigned long)uid, (int)sid);
}

static void StopTalk(bool send) {
    if (!s_mic_open.exchange(false)) return;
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
