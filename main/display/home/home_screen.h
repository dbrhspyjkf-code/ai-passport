#pragma once

// home_screen —— Hermes 专用固件的极简主页 stub。
//
// 本固件只保留 Hermes 对讲 APP(SwitchApp 15),主页仅一行提示,
// 开机后由 lvgl_display 自动进入 Hermes。公共 API 与全功能版保持
// 一致(lvgl_display/板级按键零改动接入):时钟/电量/邮件等接口
// 保留为空操作。全功能版见 git 9f22d6b 之前的实现。

#include <string>

#include "lvgl.h"

class HomeScreen {
public:
    const lv_font_t* HomeFont() const { return home_font_; }
    static HomeScreen& Get();

    // 创建 LVGL 对象(必须在持 LVGL 锁时调用)。content_font 为正文字体。
    void Create(lv_obj_t* parent, const lv_font_t* content_font);

    // 显示/隐藏主页(带 LVGL 锁由调用方持有)。
    void Show();
    void Hide();
    bool Visible() const { return visible_; }

    // 全功能版的时钟/电量/邮件刷新;Hermes 专用固件为空操作。
    void RefreshClock() {}
    void RefreshBattery(int level, bool charging) {}
    void SetMailUnread(int count) {}

    // Launcher:主页底部 APP 栏。返回 true 表示已消费该键。
    // key: 0=UP 1=DOWN 2=OK_CLICK 3=OK_LONG
    bool HandleLauncherKey(int key);
    void SwitchApp(int idx);   // 切换 APP(销毁上一个);仅 15=Hermes
    bool ExitCurrentApp();     // 退出即销毁当前 APP,无 APP 则 false
    int current_app_index() const { return current_app_; }
    int last_exited_app() const { return last_exited_app_; }
    void RebuildTheme();       // 主题切换后重建(删 root 重新 Create)
    void LauncherHighlight() {}
    int launcher_selected() const { return 0; }

private:
    int current_app_ = -1;   // 当前 APP 索引(-1=无)
    int last_exited_app_ = -1;
    const lv_font_t* home_font_ = nullptr;
    HomeScreen() = default;

    lv_obj_t* root_ = nullptr;
    lv_obj_t* title_label_ = nullptr;
    lv_obj_t* hint_label_ = nullptr;
    bool visible_ = false;
};
