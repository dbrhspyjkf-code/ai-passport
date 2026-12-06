#pragma once

// idea_app —— 想法(菜单第 3 行,SwitchApp 17)。ECS noteserver
// (oneapp.apisz.top,Bearer token 在 git-ignored 的 idea_token.h)。
//   - 列表: GET /v1/notes (text+voice,时间倒序;每条一个框,7 行窗口滚动)
//   - 录音: 双击 OK 开始/结束,不限时(上限 160s=ECS 单条 5MB);raw PCM
//     分段定长 POST 到 Pi 中转(每段 5s),Pi 拼接后转投 ECS
//   - 播放: OK 在语音条目上=经 Pi 中转流式播放(仅 audio/wav)
//   - 删除: DOWN 长按在条目上=DELETE /v1/notes/<id>
//   - 会话期拆小智协议(ResetProtocol),退出后 RequestProtocolRestore,由
//     Application 主任务等本 APP 任务退净后重建(hermes 同款)

#include "lvgl.h"

LV_IMAGE_DECLARE(img_mic);
LV_IMAGE_DECLARE(img_spk);
LV_IMAGE_DECLARE(img_spk_wave);

class IdeaApp {
public:
    static const int kViewRows = 7;       // 可见行数(每条记录一个框)
    static const int kMaxEnts = 20;       // 最多缓存条目

    static IdeaApp& Get();

    void Create(lv_obj_t* parent);
    bool Active() const { return active_; }
    void Enter();
    void Leave();
    void Destroy();
    // 0=UP 1=DOWN(选择) 2=OK(播放/停止) 5=DOWN长按(删除) 6=双击OK(录音)
    void HandleKey(int key);
    // 会话任务(拉取/录音/播放/删除)是否还有活着的。Application 的协议恢复
    // 靠它判断"退净了没"
    static bool TasksAlive();
    // 会话结束还回录音环(8K)。调用前提:APP 不在前台且 TasksAlive()==false
    static void ReleaseSessionMemory();

private:
    IdeaApp() = default;

    bool active_ = false;
    lv_obj_t* root_ = nullptr;
    lv_obj_t* status_label_ = nullptr;
    lv_obj_t* box_ = nullptr;                        // 列表区(无框,仅定位)
    lv_obj_t* rows_[kViewRows] = {};                 // 每条记录一个框(同主页菜单行)
    lv_obj_t* labels_[kViewRows] = {};               // 框内文字
    lv_obj_t* hint_label_ = nullptr;
    lv_obj_t* osd_ = nullptr;            // 录音 OSD(中央框:MIC 图标+计时)
    lv_obj_t* osd_time_ = nullptr;       // OSD 计时文字(osd digits 字体)
    lv_obj_t* play_osd_ = nullptr;       // 播放 OSD(喇叭图标+计时+进度条)
    lv_obj_t* play_wave_ = nullptr;      // 播放声波层(闪烁=播放动画)
    lv_obj_t* play_time_ = nullptr;      // 播放计时文字
    lv_obj_t* play_bar_ = nullptr;       // 播放进度条(lv_bar)
    lv_obj_t* view_ = nullptr;           // 文字查看 OSD(整条内容)
    lv_obj_t* view_scroll_ = nullptr;    // 查看区滚动容器
    lv_obj_t* view_label_ = nullptr;     // 查看区全文标签
    lv_timer_t* ui_timer_ = nullptr;

    int sel_ = 0;                        // 当前选中条目
    int top_ = 0;                        // 窗口首条
    bool rec_pending_ = false;           // 播放停净后再开录

    void StartSession();
    void StartRecording();
    void StopSession();
    void RefreshUi();
    void fail();
};
