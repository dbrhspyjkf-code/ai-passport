#pragma once

// idea_app —— 想法(菜单第 3 行,SwitchApp 17)。Pi 本地想法库(车机 car.html
// 同源,hermes /api/idea/*,免 token):
//   - 列表: GET /api/idea/all → 文字+语音条目,时间倒序前 10 条
//   - 录音上传: OK=录 10s(16k mono PCM),边录边 chunked POST
//     voice-upload?id&dur=10&mime=audio/wav&cat=idea&ts (IDF 原生 chunked,
//     零大缓冲——C3 无 PSRAM,Tab5 的 1.9MB 攒盘方案不可用;提前停止补静音)
// 会话期拆小智协议(ResetProtocol,同 hermes_app),退出重建。

#include "lvgl.h"

class IdeaApp {
public:
    static IdeaApp& Get();

    void Create(lv_obj_t* parent);
    bool Active() const { return active_; }
    void Enter();
    void Leave();
    void Destroy();
    // 0=UP(刷新) 1=DOWN(无) 2=OK(录音/停止) 5=DOWN长按(丢弃当前录音)
    void HandleKey(int key);
    void Wake();   // 闲置黑屏后按键唤醒(重开协议拆解流程)

private:
    IdeaApp() = default;

    bool active_ = false;
    lv_obj_t* root_ = nullptr;
    lv_obj_t* status_label_ = nullptr;
    lv_obj_t* list_label_ = nullptr;    // 条目列表(出生即 216×176,LONG_DOT)
    lv_obj_t* hint_label_ = nullptr;
    lv_timer_t* ui_timer_ = nullptr;    // 300ms 状态刷新
    lv_timer_t* restore_timer_ = nullptr;  // 退出收尾:等任务退净→重建协议

    void StartSession();
    void StopSession();
    void RefreshUi();
    void fail();
};
