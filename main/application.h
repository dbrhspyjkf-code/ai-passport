#ifndef _APPLICATION_H_
#define _APPLICATION_H_

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <esp_timer.h>

#include <atomic>
#include <string>
#include <mutex>
#include <deque>
#include <memory>
#include <functional>
#include <cstdint>
#include <vector>

#include "protocol.h"
#include "ota.h"
#include "audio_service.h"
#include "device_state.h"
#include "device_state_machine.h"
#include "notify/notify_player.h"

// Main event bits
#define MAIN_EVENT_SCHEDULE             (1 << 0)
#define MAIN_EVENT_SEND_AUDIO           (1 << 1)
#define MAIN_EVENT_WAKE_WORD_DETECTED   (1 << 2)
#define MAIN_EVENT_VAD_CHANGE           (1 << 3)
#define MAIN_EVENT_ERROR                (1 << 4)
#define MAIN_EVENT_ACTIVATION_DONE      (1 << 5)
#define MAIN_EVENT_CLOCK_TICK           (1 << 6)
#define MAIN_EVENT_NETWORK_CONNECTED    (1 << 7)
#define MAIN_EVENT_NETWORK_DISCONNECTED (1 << 8)
#define MAIN_EVENT_TOGGLE_CHAT          (1 << 9)
#define MAIN_EVENT_START_LISTENING      (1 << 10)
#define MAIN_EVENT_STOP_LISTENING       (1 << 11)
#define MAIN_EVENT_STATE_CHANGED        (1 << 12)
#define MAIN_EVENT_PLAYBACK_DRAINED     (1 << 13)


enum AecMode {
    kAecOff,
    kAecOnDeviceSide,
    kAecOnServerSide,
};

class Application {
public:
    static Application& GetInstance() {
        static Application instance;
        return instance;
    }
    // Delete copy constructor and assignment operator
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    /**
     * Initialize the application
     * This sets up display, audio, network callbacks, etc.
     * Network connection starts asynchronously.
     */
    void Initialize();

    /**
     * Run the main event loop
     * This function runs in the main task and never returns.
     * It handles all events including network, state changes, and user interactions.
     */
    void Run();

    DeviceState GetDeviceState() const { return state_machine_.GetState(); }
    bool IsVoiceDetected() const { return audio_service_.IsVoiceDetected(); }
    
    /**
     * Request state transition
     * Returns true if transition was successful
     */
    bool SetDeviceState(DeviceState state);

    /**
     * Schedule a callback to be executed in the main task
     */
    void Schedule(std::function<void()>&& callback);

    /**
     * Alert with status, message, emotion and optional sound
     */
    void Alert(const char* status, const char* message, const char* emotion = "", const std::string_view& sound = "");
    void DismissAlert();

    void AbortSpeaking(AbortReason reason);

    /**
     * Toggle chat state (event-based, thread-safe)
     * Sends MAIN_EVENT_TOGGLE_CHAT to be handled in Run()
     */
    void ToggleChatState();

    /**
     * Start listening (event-based, thread-safe)
     * Sends MAIN_EVENT_START_LISTENING to be handled in Run()
     */
    void StartListening();

    /**
     * Stop listening (event-based, thread-safe)
     * Sends MAIN_EVENT_STOP_LISTENING to be handled in Run()
     */
    void StopListening();

    void Reboot();
    void WakeWordInvoke(const std::string& wake_word);
    bool UpgradeFirmware(const std::string& url, const std::string& version = "");
    bool CanEnterSleepMode();
    void SendMcpMessage(const std::string& payload);
    void RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback);
    void SetAecMode(AecMode mode);
    AecMode GetAecMode() const { return aec_mode_; }
    void PlaySound(const std::string_view& sound);
    // 在 Application 主任务中安排一次本机计时提示音；不依赖 Home Assistant。
    void PlayTimerSound();
    AudioService& GetAudioService() { return audio_service_; }
    
    /**
     * Reset protocol resources (thread-safe)
     * Can be called from any task to release resources allocated after network connected
     * This includes closing audio channel, resetting protocol and ota objects
     */
    void ResetProtocol();
    // 分时共存(Hermes/想法 ↔ 小智):进语音 APP 时 ResetProtocol 拆掉 MQTT/TLS,
    // 退出时 RequestProtocolRestore。恢复由主任务 1Hz tick 驱动
    // (ServiceProtocolRestore):等语音 APP 的任务全部退净,再预热解码器 + 重建协议。
    // 不用 APP 自己的 LVGL 定时器——想法曾在 Destroy 里把刚建的恢复定时器删掉,
    // 协议永不重建(2026-12-06 实锤:"退出想法后小智打不开")。恢复连不上也不致命:
    // 对话入口 ConnectProtocolForChat 会按需重建。
    void RequestProtocolRestore();
    // ResetProtocol 的拆除是否已执行完。APP 分配大块(环/任务栈)前等它:
    // 协议没拆完就分配=凭空少 20 多 K(2026-12-06 日志:进想法那一刻 free 仅 25K)
    bool ProtocolReleased() const { return !protocol_release_pending_.load(); }

    /**
     * TLS 重连软木塞:MQTT 健康时持有 11K 连续块(碎片化免疫的
     * "备用洞");检测到 MQTT 掉线瞬间释放,TLS 握手的 2×4.7K 缓冲
     * 落进洞内,重连成功后重新持有。根治碎片化堆上 MQTT 掉线无法
     * 自愈的不治之症(2026-10-18 记录,10-24 实装)。
     */
    void UpdateTlsCork();
    // 收音机等大流量外部播放期间调用:临时释放软木塞给 TCP pbuf/
    // HTTP 缓冲让路(收音机走局域网明文 HTTP 不需要 TLS 塞);
    // 退出后 UpdateTlsCork 的每分钟重试自动重新持有。
    void ReleaseTlsCork();

private:
    Application();
    ~Application();

    std::mutex mutex_;
    std::deque<std::function<void()>> main_tasks_;
    std::unique_ptr<Protocol> protocol_;
    // 分时共存的协议状态(见 ResetProtocol / RequestProtocolRestore 注释)
    std::atomic<bool> protocol_release_pending_{false};   // 已请求拆除、尚未执行完
    std::atomic<bool> protocol_restore_pending_{false};   // 语音 APP 退出后待恢复
    uint8_t* tls_cork_ = nullptr;   // TLS 重连软木塞(见 UpdateTlsCork)
    EventGroupHandle_t event_group_ = nullptr;
    esp_timer_handle_t clock_timer_handle_ = nullptr;
    DeviceStateMachine state_machine_;
    ListeningMode listening_mode_ = kListeningModeAutoStop;
    AecMode aec_mode_ = kAecOff;
    std::string last_error_message_;
    AudioService audio_service_;
    NotifyPlayer notify_player_;
    uint32_t notification_playback_id_ = 0;
    std::unique_ptr<Ota> ota_;

    bool timer_sound_restore_pending_ = false;

    std::function<void(const std::string&)> mcp_broadcast_callback_;

    bool has_server_time_ = false;
    bool aborted_ = false;
    bool assets_version_checked_ = false;
    bool play_popup_on_listening_ = false;  // Flag to play popup sound after state changes to listening
    bool pending_listening_start_ = false;  // Waiting for playback to drain before starting listening (auto mode)
    int clock_ticks_ = 0;
    TaskHandle_t activation_task_handle_ = nullptr;
    DeviceState prev_state_ = kDeviceStateUnknown;   // 上一次状态(对话结束探针用)
    bool boot_probe_done_ = false;                   // 内存探针:开机快照只打一次
    int64_t task_probe_at_us_ = 0;                   // >0=到点打对话后的任务栈水位


    // Event handlers
    void HandleStateChangedEvent();
    void HandleToggleChatEvent();
    void HandleStartListeningEvent();
    void HandleStopListeningEvent();
    void HandleNetworkConnectedEvent();
    void HandleNetworkDisconnectedEvent();
    void HandleActivationDoneEvent();
    void HandleWakeWordDetectedEvent();
    void ContinueOpenAudioChannel(ListeningMode mode);
    void BeginWakeWordInvoke(const std::string& wake_word);
    void ContinueWakeWordInvoke(const std::string& wake_word);
    void StartListeningAudio();
    void ConfigureWakeWordForListening();
    void StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles);
    void StopNotification();
    void HandleNotificationFinished(uint32_t playback_id, bool success);

    // Activation task (runs in background)
    void ActivationTask();

    // 分时共存的协议生命周期(均为主任务上下文,除 ResetProtocol 可跨任务调用)
    void ResetProtocolNow();            // 真正拆协议:ResetProtocol 投递过来的那半截
    void ServiceProtocolRestore();      // 1Hz:语音 APP 退出后等任务退净再恢复
    void MakeRoomForHandshake();        // 堆碎到握不了手:先让出 poller 栈/字形缓存
    bool ConnectProtocolForChat();      // 对话入口:懒重建/按需重连;碎堆下仍失败则重启
    void ServiceMemoryProbes();         // 1Hz:开机/对话后的内存快照

    // Helper methods
    void CheckAssetsVersion();
    void CheckNewVersion();
    void InitializeProtocol();
    void ShowActivationCode(const std::string& code, const std::string& message);
    void SetListeningMode(ListeningMode mode);
    ListeningMode GetDefaultListeningMode() const;
    
    // State change handler called by state machine
    void OnStateChanged(DeviceState old_state, DeviceState new_state);
};


class TaskPriorityReset {
public:
    TaskPriorityReset(BaseType_t priority) {
        original_priority_ = uxTaskPriorityGet(NULL);
        vTaskPrioritySet(NULL, priority);
    }
    ~TaskPriorityReset() {
        vTaskPrioritySet(NULL, original_priority_);
    }

private:
    BaseType_t original_priority_;
};

#endif // _APPLICATION_H_
