#pragma once

// home_screen —— 分时共存固件的模式菜单。
//
// 两行:Hermes 对讲(SwitchApp 15)/ 小智对话(伪索引 16,非 APP——
// 确保协议已建后直接 ToggleChatState 进小智原生对话 UI)。
// 两模式互斥:Hermes 会话期拆 MQTT/TLS,退出后自动重建(hermes_app)。
// 开机落在本菜单,不自动进任何模式。公共 API 与全功能版保持一致。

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

    // 全功能版的时钟/邮件刷新;本固件为空操作。
    void RefreshClock() {}
    void SetMailUnread(int count) {}
    // 菜单顶行状态:左 WiFi 信号条 / 右电量(lvgl_display 1Hz 调)
    void RefreshStatus(int rssi, int battery, bool charging);

    // 菜单键:0=UP 1=DOWN 2=OK_CLICK 3=OK_LONG。返回 true 表示已消费。
    bool HandleLauncherKey(int key);
    void SwitchApp(int idx);   // 15=Hermes;16=小智对话(伪索引);17=想法
    bool ExitCurrentApp();     // 退出即销毁当前 APP(Hermes),无 APP 则 false
    int current_app_index() const { return current_app_; }
    int last_exited_app() const { return last_exited_app_; }
    void RebuildTheme();       // 主题切换后重建(删 root 重新 Create)
    void LauncherHighlight();
    int launcher_selected() const { return sel_; }

private:
    int current_app_ = -1;   // 当前 APP 索引(-1=无);16=小智对话中不记录
    int last_exited_app_ = -1;
    const lv_font_t* home_font_ = nullptr;
    HomeScreen() = default;

    static const int kModeCount = 4;   // Hermes/小智/想法/收音机
    lv_obj_t* root_ = nullptr;
    lv_obj_t* title_label_ = nullptr;
    lv_obj_t* wifi_icon_ = nullptr;   // WiFi 扇形图标(左)
    lv_obj_t* battery_label_ = nullptr;  // 电量(右)
    lv_obj_t* rows_[kModeCount] = {};
    lv_obj_t* hint_label_ = nullptr;
    int sel_ = 0;
    bool visible_ = false;

    void EnterXiaozhiChat();
};
