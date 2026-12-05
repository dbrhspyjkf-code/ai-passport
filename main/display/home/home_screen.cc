// home_screen.cc —— Hermes 专用固件极简主页(见 .h 注释)。

#include "home_screen.h"
#include "hermes_app.h"
#include "theme.h"

#include "esp_lvgl_port.h"

LV_FONT_DECLARE(font_home_cn_16);

#define C_BG theme::bg()
#define C_FG theme::fg()
#define C_DIM theme::dim()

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
    if (title_label_ == nullptr) {
        lv_obj_delete(root_);
        root_ = nullptr;
        return;
    }
    lv_obj_set_style_text_font(title_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(title_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(title_label_, "Hermes 对讲");
    lv_obj_align(title_label_, LV_ALIGN_CENTER, 0, -14);

    hint_label_ = lv_label_create(root_);
    if (hint_label_ == nullptr) {
        lv_obj_delete(root_);
        root_ = nullptr;
        return;
    }
    lv_obj_set_style_text_font(hint_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(hint_label_, lv_color_hex(C_DIM), 0);
    lv_label_set_text(hint_label_, "OK 打开 · 长按 OK 退出");
    lv_obj_align(hint_label_, LV_ALIGN_CENTER, 0, 14);

    lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
}

void HomeScreen::Show() {
    // APP 前台时主页绝不出头:UpdateStatusBar 每秒都会调 Show(),
    // 无条件 move_foreground 会把 Hermes 盖死(录音/文字全"失明",
    // 2026-12-05 实锤:全功能版旧实现有 current_app_ 守卫,stub 漏了)。
    if (current_app_ >= 0) return;
    if (root_ == nullptr) return;
    lv_obj_clear_flag(root_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(root_);
    visible_ = true;
}

void HomeScreen::Hide() {
    if (root_ == nullptr) return;
    lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
    visible_ = false;
}

bool HomeScreen::HandleLauncherKey(int key) {
    if (root_ == nullptr) return false;
    if (key == 2) {
        SwitchApp(15);
        return true;
    }
    return false;
}

void HomeScreen::SwitchApp(int idx) {
    // 仅 Hermes(15)。重复进入且存活则跳过。
    if (idx != 15) return;
    if (idx == current_app_ && HermesApp::Get().Active()) return;
    if (current_app_ >= 0) {
        if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
            if (current_app_ == 15) HermesApp::Get().Destroy();
            lvgl_port_unlock();
        }
    }
    current_app_ = idx;
    Hide();   // 主页让位(Show() 有 current_app_ 守卫,双保险)
    HermesApp::Get().Create(lv_screen_active());
    HermesApp::Get().Enter();
}

bool HomeScreen::ExitCurrentApp() {
    if (current_app_ < 0) return false;
    int idx = current_app_;
    if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        if (idx == 15) HermesApp::Get().Destroy();
        lvgl_port_unlock();
    }
    last_exited_app_ = idx;
    current_app_ = -1;
    return true;
}

void HomeScreen::RebuildTheme() {
    // 主题切换:删 root 重新 Create(HERMES APP 打开时自取新主题色)
    bool was_visible = visible_;
    if (root_ != nullptr && lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        lv_obj_delete(root_);
        root_ = nullptr;
        title_label_ = hint_label_ = nullptr;
        lvgl_port_unlock();
    }
    visible_ = false;
    lv_obj_t* parent = lv_screen_active();
    Create(parent, home_font_);
    if (was_visible) Show();
}
