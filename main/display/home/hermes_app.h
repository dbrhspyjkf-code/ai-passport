#pragma once

// hermes_app —— Hermes 对讲(OrangePi gadget 网关客户端,SwitchApp 15)。
// 参考 M5Tab5 app_hermes(hermes-gadget.v1 协议)裁剪到 C3 资源红线:
//   - 语音对讲:OK 说话/再按发送,服务端 STT→LLM→TTS,TTS 16k PCM 直写 codec
//   - 麦克风上行 = AudioService::SetInputTap 观察钩子(唤醒词照常运行)
//   - 配对码屏 + 通知/错误文本;无文字输入(无键盘)
//   - 会话期"单住户模式":ResetProtocol 拆 MQTT/TLS + poller Stop(参考收音机
//     MP3 时代),退出后延时恢复;进会话释放 Opus 解码器但立刻整块占位(arena),
//     退出 free 后原址建回——洞不被切碎,小智 TTS 不会没解码器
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
    void ScrollSubtitle(int dy);   // 字幕滚动(长按上下查看全文,dy 像素)
    void HandleKey(int key);
    // 闲置黑屏断连后任意按键唤醒:亮屏+重开会话(主任务调用)
    void Wake();

private:
    HermesApp() = default;

    bool active_ = false;
    lv_obj_t* root_ = nullptr;
    lv_obj_t* status_label_ = nullptr;
    lv_obj_t* chat_box_ = nullptr;      // 底部滚动容器(全文跟随语音)
    lv_obj_t* chat_label_ = nullptr;    // "H: …"(宽度出生即定,高度随文本)
    lv_obj_t* pair_label_ = nullptr;    // 配对码大字(点阵数字)
    lv_obj_t* hint_label_ = nullptr;
    // 头像(hermes.png → RGB565A8 资源)。动效纪律:set_pos/样式色/透明度
    // 可用(描边状态色+说话抖动),禁 set_size——本机改尺寸不渲染。
    lv_obj_t* avatar_ = nullptr;
    lv_timer_t* ui_timer_ = nullptr;    // 150ms:刷文本 + 头像动画
    lv_timer_t* restore_timer_ = nullptr;  // 退出收尾:等任务退净→重建协议/poller
    lv_timer_t* enter_timer_ = nullptr;    // 重入:等旧会话退净→StartSession

    void StartSession();
    void StopSession();
    void RefreshUi();
    void AnimTick();
    void fail();   // Create 分阶段判空回退(radio/flappy 模板)
};
