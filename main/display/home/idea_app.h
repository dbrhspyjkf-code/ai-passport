#pragma once

// idea_app —— 想法(菜单第 3 行,SwitchApp 17)。ECS noteserver
// (oneapp.apisz.top,Oneapp 账户 leenzhou,Bearer token)。
//   - 列表: GET /v1/notes (text+voice,时间倒序,边框列表可上下选择)
//   - 录音: 第 0 行「＋ 录音」,OK=开始/停止,chunked 边录边传,时长可选
//     (DOWN 短按在该行轮换 10/30/60/180/300s,最长 5 分钟,提前停补静音)
//   - 播放: OK 在语音条目上=流式下载播放(wav 直解;webm/mp4 不支持)
//   - 删除: DOWN 长按在条目上=DELETE /v1/notes/<id>
//   - 会话期拆小智协议(ResetProtocol),退出重建(hermes 同款)

#include "lvgl.h"

class IdeaApp {
public:
    static IdeaApp& Get();

    void Create(lv_obj_t* parent);
    bool Active() const { return active_; }
    void Enter();
    void Leave();
    void Destroy();
    // 0=UP 1=DOWN(选择) 2=OK(播放) 5=DOWN长按(删除) 6=双击OK(录音) 7=UP长按(时长)
    void HandleKey(int key);

private:
    IdeaApp() = default;

    static const int kMaxRows = 10;   // 行 0=录音入口,行 1..9=条目

    bool active_ = false;
    lv_obj_t* root_ = nullptr;
    lv_obj_t* status_label_ = nullptr;
    lv_obj_t* box_ = nullptr;           // 记录列表边框容器
    lv_obj_t* rows_[kMaxRows] = {};     // 每行一个标签
    lv_obj_t* hint_label_ = nullptr;
    lv_timer_t* ui_timer_ = nullptr;
    lv_timer_t* restore_timer_ = nullptr;

    int sel_ = 0;                       // 当前选中行

    void StartSession();
    void StopSession();
    void RefreshUi();
    void fail();
};
