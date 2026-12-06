#pragma once

// home_screen —— 菜单版主页(menu-home)。
//
// 视觉 = 全功能版老主页移植(2026-12-06):顶栏 WiFi/像素电池、像素头像
// (10s 眨一次眼)、点阵时钟 + 日期 + 农历、底部启动栏。启动栏只放 3 钮:
// 想法(17) / Hermes(15) / 小智对话(16,伪索引) / 播放夹(10:播放器3+收音机8)。
// 逻辑 = 分时共存版原样(Hermes 会话拆 MQTT/TLS,退出自动重建;公共 API
// 与 board/lvgl_display 的契约不变,外部零改动)。

#include <string>

// hermes 服务(Pi 8766)基础 URL:播放器封面等资产走它(全功能版同款)
#define HOME_AGENDA_BASE_URL "http://192.168.1.200:8766"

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

    // 时钟/日期/农历刷新(1Hz,lvgl_display 空闲分支驱动;TZ 在 app_main 设置)。
    void RefreshClock();
    // 全功能版的邮件刷新;本固件无邮件,空操作。
    void SetMailUnread(int count) {}
    // 顶栏电量(1Hz,lvgl_display 驱动):右下 %文本 + 像素电池填充。
    void RefreshStatus(int rssi, int battery, bool charging);

    // 启动栏键:0=UP 1=DOWN 2=OK_CLICK 3=OK_LONG。返回 true 表示已消费。
    bool HandleLauncherKey(int key);
    void SwitchApp(int idx);   // 15=Hermes;16=小智对话(伪索引);17=想法
    bool ExitCurrentApp();     // 退出即销毁当前 APP,无 APP 则 false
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

    static const int kLauncherCount = 4;   // 想法/Hermes/小智/播放(夹)
    lv_obj_t* root_ = nullptr;
    lv_obj_t* clock_label_ = nullptr;
    lv_obj_t* date_label_ = nullptr;
    lv_obj_t* lunar_label_ = nullptr;
    lv_obj_t* app_name_label_ = nullptr;
    lv_obj_t* launcher_items_[kLauncherCount] = {};
    lv_obj_t* battery_text_ = nullptr;
    lv_obj_t* battery_frame_ = nullptr;
    lv_obj_t* battery_fill_ = nullptr;
    lv_obj_t* avatar_img_ = nullptr;
    lv_timer_t* blink_timer_ = nullptr;   // 独立于对象树,RebuildTheme 手动删
    bool blink_closed_ = false;
    int sel_ = 0;
    bool visible_ = false;

    void EnterXiaozhiChat();
    void Fail();               // Create 分阶段判空回退(删 root 清指针)
};
