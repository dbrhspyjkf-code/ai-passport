#pragma once

// hermes_app —— Hermes 对讲(OrangePi gadget 网关客户端,SwitchApp 15)。
// 参考 M5Tab5 app_hermes(hermes-gadget.v1 协议)裁剪到 C3 资源红线:
//   - 语音对讲:OK 说话/再按发送,服务端 STT→LLM→TTS,TTS 16k PCM 直写 codec
//   - 麦克风上行 = AudioService::SetInputTap 观察钩子(唤醒词照常运行)
//   - 配对码屏 + 通知/错误文本;无文字输入(无键盘)
//   - 会话期"单住户模式":ResetProtocol 拆 MQTT/TLS + ReleaseRadioMemory
//     + poller Stop(参考收音机 MP3 时代),退出后延时恢复
// 复用 ml307 WebSocket(与 xiaozhi 协议同栈,connect_id=2 多实例共存)。

#include "lvgl.h"

class HermesApp {
public:
    static HermesApp& Get();

    void Create(lv_obj_t* parent);
    bool Active() const { return active_; }
    void Enter();
    void Leave();
    void Destroy();
    // 0=UP 1=DOWN 2=OK 5=DOWN长按(取消当前对话)
    void HandleKey(int key);

private:
    HermesApp() = default;

    bool active_ = false;
    lv_obj_t* root_ = nullptr;
    lv_obj_t* status_label_ = nullptr;
    lv_obj_t* chat_label_ = nullptr;    // "你: … / H: …"(出生即 216px 宽)
    lv_obj_t* pair_label_ = nullptr;    // 配对码大字(montserrat48)
    lv_obj_t* hint_label_ = nullptr;
    lv_timer_t* ui_timer_ = nullptr;    // 300ms 轮询会话状态刷文本
    lv_timer_t* restore_timer_ = nullptr;  // 退出收尾:等任务退净→重建协议/poller
    lv_timer_t* enter_timer_ = nullptr;    // 重入:等旧会话退净→StartSession

    void StartSession();
    void StopSession();
    void RefreshUi();
    void fail();   // Create 分阶段判空回退(radio/flappy 模板)
};
