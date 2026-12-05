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
    // 闲置黑屏断连后任意按键唤醒:亮屏+重开会话(主任务调用)
    void Wake();

private:
    HermesApp() = default;

    bool active_ = false;
    lv_obj_t* root_ = nullptr;
    lv_obj_t* status_label_ = nullptr;
    lv_obj_t* chat_label_ = nullptr;    // "你: … / H: …"(出生即 216px 宽)
    lv_obj_t* pair_label_ = nullptr;    // 配对码大字(点阵数字)
    lv_obj_t* hint_label_ = nullptr;
    // 动画头像(Tab5 orb 脸移植;C3 纪律:出生即终尺寸,动效只靠
    // set_pos/隐藏切换/样式色,禁 set_size——本机改宽度不渲染)
    lv_obj_t* orb_ring_ = nullptr;      // 外呼吸环(透明底,状态色描边)
    lv_obj_t* orb_ = nullptr;           // 圆脸
    lv_obj_t* eye_l_ = nullptr;
    lv_obj_t* eye_r_ = nullptr;
    lv_obj_t* mouth_ = nullptr;         // 闭/小嘴(常驻尺寸)
    lv_obj_t* mouth_open_ = nullptr;    // 张嘴(说话/录音期与小嘴交替)
    lv_obj_t* mouth_smile_ = nullptr;   // 笑(收到回答后 1.6s)
    lv_timer_t* ui_timer_ = nullptr;    // 150ms:刷文本 + 头像动画
    lv_timer_t* restore_timer_ = nullptr;  // 退出收尾:等任务退净→重建协议/poller
    lv_timer_t* enter_timer_ = nullptr;    // 重入:等旧会话退净→StartSession

    void StartSession();
    void StopSession();
    void RefreshUi();
    void AnimTick();
    void fail();   // Create 分阶段判空回退(radio/flappy 模板)
};
