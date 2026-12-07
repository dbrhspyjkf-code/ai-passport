// home_screen.cc —— 分时共存固件的模式菜单(见 .h 注释)。

#include "home_screen.h"
#include "hermes_app.h"
#include "idea_app.h"
#include "radio_app.h"
#include "theme.h"
#include "application.h"

#include "esp_lvgl_port.h"
#include "esp_log.h"

LV_FONT_DECLARE(font_home_cn_16);
LV_IMAGE_DECLARE(img_wifi);

#define C_BG theme::bg()
#define C_FG theme::fg()
#define C_DIM theme::dim()

static const char* TAG_MENU = "menu";

HomeScreen& HomeScreen::Get() {
    static HomeScreen instance;
    return instance;
}

void HomeScreen::Create(lv_obj_t* parent, const lv_font_t* content_font) {
    if (root_ != nullptr) return;
    home_font_ = content_font;

    root_ = lv_obj_create(parent);
    if (root_ == nullptr) return;
    lv_obj_set_size(root_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(root_, lv_color_hex(C_BG), 0);
    lv_obj_set_style_border_width(root_, 0, 0);
    lv_obj_set_style_radius(root_, 0, 0);
    lv_obj_set_style_pad_all(root_, 0, 0);
    lv_obj_set_scrollbar_mode(root_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    title_label_ = lv_label_create(root_);
    if (title_label_ == nullptr) { lv_obj_delete(root_); root_ = nullptr; return; }
    lv_obj_set_style_text_font(title_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(title_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(title_label_, "语音助手");
    lv_obj_align(title_label_, LV_ALIGN_TOP_MID, 0, 14);

    // 顶行左:WiFi 扇形图标(小智同款,强度换图);右:电量文本
    wifi_icon_ = lv_image_create(root_);
    if (wifi_icon_ == nullptr) { lv_obj_delete(root_); root_ = nullptr; return; }
    lv_image_set_src(wifi_icon_, &img_wifi);
    lv_obj_set_pos(wifi_icon_, 8, 10);
    battery_label_ = lv_label_create(root_);
    if (battery_label_ == nullptr) { lv_obj_delete(root_); root_ = nullptr; return; }
    lv_obj_set_style_text_font(battery_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(battery_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(battery_label_, "");
    lv_obj_align(battery_label_, LV_ALIGN_TOP_RIGHT, -10, 12);

    // 两行模式行(与全功能版工具夹同款样式:图标左+名称,52px 高)
    static const char* kNames[kModeCount] = {"Hermes", "小智", "想法", "收音机"};
    for (int i = 0; i < kModeCount; i++) {
        lv_obj_t* row = lv_obj_create(root_);
        if (row == nullptr) { lv_obj_delete(root_); root_ = nullptr; return; }
        lv_obj_set_size(row, 208, 52);
        lv_obj_set_style_bg_color(row, lv_color_hex(theme::card()), 0);
        lv_obj_set_style_border_color(row, lv_color_hex(C_DIM), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_radius(row, 6, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_align(row, LV_ALIGN_TOP_MID, 0, 46 + i * 62);   // 4 行:46/108/170/232(底 284,不压提示)
        rows_[i] = row;

        lv_obj_t* name = lv_label_create(row);
        if (name == nullptr) { lv_obj_delete(root_); root_ = nullptr; return; }
        lv_obj_set_style_text_font(name, &font_home_cn_16, 0);
        lv_obj_set_style_text_color(name, lv_color_hex(C_FG), 0);
        lv_label_set_text(name, kNames[i]);
        lv_obj_align(name, LV_ALIGN_CENTER, 0, 0);
    }

    hint_label_ = lv_label_create(root_);
    if (hint_label_ == nullptr) { lv_obj_delete(root_); root_ = nullptr; return; }
    lv_obj_set_style_text_font(hint_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(hint_label_, lv_color_hex(C_DIM), 0);
    lv_label_set_text(hint_label_, "上下选 · OK 进入");
    lv_obj_align(hint_label_, LV_ALIGN_BOTTOM_MID, 0, -6);

    lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
}

void HomeScreen::LauncherHighlight() {
    for (int i = 0; i < kModeCount; i++) {
        if (rows_[i] == nullptr) continue;
        lv_obj_set_style_border_color(rows_[i],
            lv_color_hex(i == sel_ ? C_FG : C_DIM), 0);
        lv_obj_set_style_border_width(rows_[i], i == sel_ ? 2 : 1, 0);
    }
}

void HomeScreen::Show() {
    // APP 前台时主页绝不出头(UpdateStatusBar 每秒调 Show,无守卫会把
    // APP 盖死——062f8dc 实锤);小智对话中由非 Idle 分支隐藏。
    if (current_app_ >= 0) return;
    if (root_ == nullptr) return;
    lv_obj_clear_flag(root_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(root_);
    visible_ = true;
    LauncherHighlight();
}

void HomeScreen::Hide() {
    if (root_ == nullptr) return;
    lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
    visible_ = false;
}

bool HomeScreen::HandleLauncherKey(int key) {
    if (root_ == nullptr) return false;
    switch (key) {
        case 0:
            sel_ = (sel_ + kModeCount - 1) % kModeCount;
            LauncherHighlight();
            return true;
        case 1:
            sel_ = (sel_ + 1) % kModeCount;
            LauncherHighlight();
            return true;
        case 2: {
            static const int kSelApp[kModeCount] = {15, 16, 17, 8};
            SwitchApp(kSelApp[sel_]);
            return true;
        }
        default:
            return false;
    }
}

void HomeScreen::SwitchApp(int idx) {
    if (idx == 17) {
        if (idx == current_app_ && IdeaApp::Get().Active()) return;
        if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
            if (current_app_ == 15) HermesApp::Get().Destroy();
            // 销毁老 APP → 建立新 APP 全程同锁,无渲染间隙
            current_app_ = idx;
            Hide();
            IdeaApp::Get().Create(lv_screen_active());
            IdeaApp::Get().Enter();
            lvgl_port_unlock();
        }
        return;
    }
    if (idx == 16) {
        // 小智对话:非 overlay APP——确保协议就绪后直接进对话。
        // Reinit 内部 Schedule 若 protocol_ 为空则初始化;随后同队列
        // 的 ToggleChatState(见下)必然在协议就绪后执行(FIFO)。
        EnterXiaozhiChat();
        return;
    }
    if (idx == 8) {
        if (idx == current_app_ && RadioApp::Get().Active()) return;
        if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
            if (current_app_ == 15) HermesApp::Get().Destroy();
            if (current_app_ == 17) IdeaApp::Get().Destroy();
            current_app_ = idx;
            Hide();
            RadioApp::Get().Create(lv_screen_active());
            RadioApp::Get().Enter();
            lvgl_port_unlock();
        }
        return;
    }
    if (idx != 15) return;
    if (idx == current_app_ && HermesApp::Get().Active()) return;
    if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        if (current_app_ == 15) HermesApp::Get().Destroy();
        if (current_app_ == 17) IdeaApp::Get().Destroy();
        if (current_app_ == 8) RadioApp::Get().Destroy();
        // 同上:销毁老 APP → 建立新 APP 全程同锁
        current_app_ = idx;
        Hide();   // 主页让位(Show() 有 current_app_ 守卫,双保险)
        HermesApp::Get().Create(lv_screen_active());
        HermesApp::Get().Enter();
        lvgl_port_unlock();
    }
}

void HomeScreen::EnterXiaozhiChat() {
    // Hermes 会话必须已停(从菜单进入时用户必然已长按退出;保险再收一次)
    if (HermesApp::Get().Active()) {
        HermesApp::Get().Destroy();
    }
    auto& app = Application::GetInstance();
    app.ReinitProtocolForRadio();   // 内部 Schedule:protocol_ 空则重建
    app.Schedule([&app]() {
        app.ToggleChatState();      // 同队列后执行 → 协议必已就绪
    });
    ESP_LOGI(TAG_MENU, "enter xiaozhi chat");
}

bool HomeScreen::ExitCurrentApp() {
    if (current_app_ < 0) return false;
    int idx = current_app_;
    if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        if (idx == 15) HermesApp::Get().Destroy();
        if (idx == 17) IdeaApp::Get().Destroy();
        if (idx == 8) RadioApp::Get().Destroy();
        // 同锁内恢复主页:销毁与 Show 之间不能让 LVGL 渲染,否则露出一帧
        // 底下的小智空闲页(用户看到的"闪一下小智")
        current_app_ = -1;
        Show();
        lvgl_port_unlock();
    } else {
        current_app_ = -1;
    }
    last_exited_app_ = idx;
    return true;
}

void HomeScreen::RebuildTheme() {
    bool was_visible = visible_;
    if (root_ != nullptr && lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        lv_obj_delete(root_);
        root_ = nullptr;
        title_label_ = hint_label_ = battery_label_ = nullptr;
        wifi_icon_ = nullptr;
        for (int i = 0; i < kModeCount; i++) rows_[i] = nullptr;
        lvgl_port_unlock();
    }
    visible_ = false;
    lv_obj_t* parent = lv_screen_active();
    Create(parent, home_font_);
    if (was_visible) Show();
}

void HomeScreen::RefreshStatus(int rssi, int battery, bool charging) {
    if (root_ == nullptr) return;
    (void)rssi;   // WiFi 图标为静态定稿造型(点+2弧),不随强度变化
    if (battery_label_ != nullptr) {
        char buf[16];
        snprintf(buf, sizeof(buf), charging ? "%d%%+" : "%d%%", battery);
        if (strcmp(buf, lv_label_get_text(battery_label_)) != 0) {
            lv_label_set_text(battery_label_, buf);
        }
    }
}
