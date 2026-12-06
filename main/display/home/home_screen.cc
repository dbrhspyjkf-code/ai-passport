// home_screen.cc —— 菜单版主页(menu-home,见 .h 注释)。
// 视觉移植自全功能版 home_screen.cc(头像眨眼/点阵时钟/日期/农历/启动栏);
// 模式切换逻辑沿用分时共存版(Hermes 15/小智 16/想法 17)。

#include "home_screen.h"
#include "hermes_app.h"
#include "idea_app.h"
#include "theme.h"
#include "application.h"
#include "board.h"
#include "display.h"
#include "lunar_calendar.h"
#include "media_app.h"
#include "player_app.h"
#include "radio_app.h"
#include "material_symbols.h"

#include "esp_lvgl_port.h"
#include "esp_log.h"

#include <cstdio>
#include <cstring>
#include <ctime>

LV_FONT_DECLARE(font_home_cn_16);
LV_FONT_DECLARE(font_home_small_16);
LV_FONT_DECLARE(font_pixel_clock_20);
LV_IMAGE_DECLARE(img_wifi);
LV_IMAGE_DECLARE(img_home_avatar);
LV_IMAGE_DECLARE(img_home_avatar_blink);
LV_FONT_DECLARE(font_material_symbols_20_4);

#define C_BG theme::bg()
#define C_FG theme::fg()
#define C_DIM theme::dim()
#define C_HINT theme::hint()

static const char* TAG_MENU = "menu";

HomeScreen& HomeScreen::Get() {
    static HomeScreen instance;
    return instance;
}

// Create 分阶段判空回退(radio/flappy 模板):删定时器+root,清全部指针
void HomeScreen::Fail() {
    if (blink_timer_ != nullptr) {
        lv_timer_delete(blink_timer_);
        blink_timer_ = nullptr;
    }
    if (root_ != nullptr) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    clock_label_ = date_label_ = lunar_label_ = app_name_label_ = nullptr;
    battery_text_ = battery_frame_ = battery_fill_ = nullptr;
    avatar_img_ = nullptr;
    for (int i = 0; i < kLauncherCount; i++) launcher_items_[i] = nullptr;
    visible_ = false;
}

// 局部小矩形(启动栏图标用;共享思路:少量对象,批量创建须过堆预算)
static lv_obj_t* MkRect(lv_obj_t* parent, int w, int h, uint32_t color, int x, int y, int r) {
    lv_obj_t* o = lv_obj_create(parent);
    if (o == nullptr) return nullptr;
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_radius(o, r, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_scrollbar_mode(o, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(o, x, y);
    return o;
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

    // ---- 顶栏:WiFi | ····· 电量% + 像素电池(全功能版版式) ----
    lv_obj_t* top = lv_obj_create(root_);
    if (top == nullptr) { Fail(); return; }
    lv_obj_set_size(top, LV_HOR_RES, 26);
    lv_obj_set_style_bg_color(top, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(top, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(top, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(top, lv_color_hex(C_HINT), 0);
    lv_obj_set_style_border_width(top, 2, LV_PART_MAIN);
    lv_obj_set_style_pad_all(top, 0, 0);
    lv_obj_set_style_pad_left(top, 8, 0);
    lv_obj_set_style_pad_right(top, 8, 0);
    lv_obj_set_scrollbar_mode(top, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(top, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(top, LV_ALIGN_TOP_MID, 0, 0);

    lv_obj_t* wifi_icon = lv_image_create(top);
    if (wifi_icon == nullptr) { Fail(); return; }
    lv_image_set_src(wifi_icon, &img_wifi);
    lv_obj_align(wifi_icon, LV_ALIGN_LEFT_MID, 0, 0);

    battery_text_ = lv_label_create(top);
    if (battery_text_ == nullptr) { Fail(); return; }
    lv_obj_set_style_text_font(battery_text_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(battery_text_, lv_color_hex(C_FG), 0);
    lv_label_set_text(battery_text_, "--%");
    lv_obj_align(battery_text_, LV_ALIGN_RIGHT_MID, -28, 0);

    battery_frame_ = lv_obj_create(top);
    if (battery_frame_ == nullptr) { Fail(); return; }
    lv_obj_set_size(battery_frame_, 24, 12);
    lv_obj_set_style_bg_color(battery_frame_, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(battery_frame_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(battery_frame_, lv_color_hex(C_FG), 0);
    lv_obj_set_style_border_width(battery_frame_, 1, 0);
    lv_obj_set_style_radius(battery_frame_, 0, 0);
    lv_obj_set_style_pad_all(battery_frame_, 1, 0);
    lv_obj_set_scrollbar_mode(battery_frame_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(battery_frame_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(battery_frame_, LV_ALIGN_RIGHT_MID, -3, 0);

    lv_obj_t* nub = MkRect(top, 2, 6, C_FG, 0, 0, 0);
    if (nub == nullptr) { Fail(); return; }
    lv_obj_align(nub, LV_ALIGN_RIGHT_MID, 0, 0);

    battery_fill_ = lv_obj_create(battery_frame_);
    if (battery_fill_ == nullptr) { Fail(); return; }
    lv_obj_set_height(battery_fill_, LV_PCT(100));
    lv_obj_set_width(battery_fill_, LV_PCT(100));
    lv_obj_set_style_bg_color(battery_fill_, lv_color_hex(C_FG), 0);
    lv_obj_set_style_bg_opa(battery_fill_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(battery_fill_, 0, 0);
    lv_obj_set_style_radius(battery_fill_, 0, 0);
    lv_obj_set_scrollbar_mode(battery_fill_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(battery_fill_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(battery_fill_, LV_ALIGN_LEFT_MID, 0, 0);

    // ---- 左栏:像素头像(10s 眨一次眼,150ms 闭眼帧) ----
    lv_obj_t* avatar_box = lv_obj_create(root_);
    if (avatar_box == nullptr) { Fail(); return; }
    lv_obj_set_size(avatar_box, 100, 100);
    lv_obj_set_style_bg_color(avatar_box, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(avatar_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(avatar_box, lv_color_hex(C_DIM), 0);
    lv_obj_set_style_border_width(avatar_box, 1, 0);
    lv_obj_set_style_pad_all(avatar_box, 1, 0);
    lv_obj_set_style_radius(avatar_box, 16, 0);
    lv_obj_set_scrollbar_mode(avatar_box, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(avatar_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(avatar_box, LV_ALIGN_TOP_LEFT, 6, 34);

    avatar_img_ = lv_image_create(avatar_box);
    if (avatar_img_ == nullptr) { Fail(); return; }
    lv_image_set_src(avatar_img_, &img_home_avatar);
    lv_obj_set_style_radius(avatar_img_, 15, 0);   // 四角裁圆(clip_corner)
    lv_obj_center(avatar_img_);

    blink_timer_ = lv_timer_create([](lv_timer_t* t) {
        auto* self = static_cast<HomeScreen*>(lv_timer_get_user_data(t));
        self->blink_closed_ = !self->blink_closed_;
        if (self->avatar_img_ != nullptr) {
            lv_image_set_src(self->avatar_img_,
                             self->blink_closed_ ? &img_home_avatar_blink : &img_home_avatar);
        }
        lv_timer_set_period(t, self->blink_closed_ ? 150 : 10000);
    }, 10000, this);

    // ---- 右栏:点阵时钟 + 日期 + 农历 ----
    clock_label_ = lv_label_create(root_);
    if (clock_label_ == nullptr) { Fail(); return; }
    lv_obj_set_style_text_font(clock_label_, &font_pixel_clock_20, 0);
    lv_obj_set_style_text_color(clock_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(clock_label_, "--:--");
    lv_obj_align(clock_label_, LV_ALIGN_TOP_MID, 53, 36);   // 头像框右缘~屏右缘居中

    date_label_ = lv_label_create(root_);
    if (date_label_ == nullptr) { Fail(); return; }
    lv_obj_set_style_text_font(date_label_, &font_home_small_16, 0);
    lv_obj_set_style_text_color(date_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(date_label_, "");
    lv_obj_align(date_label_, LV_ALIGN_TOP_MID, 53, 66);

    lunar_label_ = lv_label_create(root_);
    if (lunar_label_ == nullptr) { Fail(); return; }
    lv_obj_set_style_text_font(lunar_label_, &font_home_small_16, 0);
    lv_obj_set_style_text_color(lunar_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(lunar_label_, "");
    lv_obj_align(lunar_label_, LV_ALIGN_TOP_MID, 53, 88);

    // ---- 底部:分隔线 + 启动栏 3 钮(图标在横线上方,名字提示在下方) ----
    lv_obj_t* divider = lv_obj_create(root_);
    if (divider == nullptr) { Fail(); return; }
    lv_obj_set_size(divider, LV_HOR_RES, 1);
    lv_obj_set_style_bg_color(divider, lv_color_hex(C_HINT), 0);
    lv_obj_set_style_bg_opa(divider, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(divider, 0, 0);
    lv_obj_set_style_radius(divider, 0, 0);
    lv_obj_set_scrollbar_mode(divider, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(divider, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(divider, LV_ALIGN_BOTTOM_MID, 0, -31);

    // 槽位:0 想法 1 Hermes 2 小智 3 播放夹(4 格 32px,40px 间距:x0=(240-152)/2=44)
    for (int i = 0; i < kLauncherCount; i++) {
        launcher_items_[i] = lv_obj_create(root_);
        if (launcher_items_[i] == nullptr) { Fail(); return; }
        lv_obj_set_size(launcher_items_[i], 32, 32);
        lv_obj_set_style_bg_color(launcher_items_[i], lv_color_hex(C_BG), 0);
        lv_obj_set_style_bg_opa(launcher_items_[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(launcher_items_[i], lv_color_hex(C_DIM), 0);
        lv_obj_set_style_border_width(launcher_items_[i], 1, 0);
        lv_obj_set_style_radius(launcher_items_[i], 6, 0);
        lv_obj_set_style_pad_all(launcher_items_[i], 0, 0);
        lv_obj_set_scrollbar_mode(launcher_items_[i], LV_SCROLLBAR_MODE_OFF);
        lv_obj_clear_flag(launcher_items_[i], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_pos(launcher_items_[i], 44 + i * 40, 248);
    }
    {   // 想法图标:灯泡(黄圆+两道底座,全功能版同款)
        if (MkRect(launcher_items_[0], 15, 15, 0xF5C542, 8, 5, 7) == nullptr ||
            MkRect(launcher_items_[0], 9, 2, 0x8a8a8a, 11, 21, 1) == nullptr ||
            MkRect(launcher_items_[0], 9, 2, 0x8a8a8a, 11, 24, 1) == nullptr) { Fail(); return; }
    }
    {   // Hermes 图标:青绿圆脸+双眼+嘴(全功能版同款)
        if (MkRect(launcher_items_[1], 20, 20, 0x36CFC9, 6, 6, 10) == nullptr ||
            MkRect(launcher_items_[1], 4, 4, 0x081120, 10, 11, 2) == nullptr ||
            MkRect(launcher_items_[1], 4, 4, 0x081120, 16, 11, 2) == nullptr ||
            MkRect(launcher_items_[1], 6, 2, 0x081120, 12, 17, 1) == nullptr) { Fail(); return; }
    }
    {   // 小智图标:方脸机器人(青蓝圆角方+双眼+嘴;程序化矩形)
        if (MkRect(launcher_items_[2], 18, 18, 0x8ae0f7, 7, 6, 4) == nullptr ||
            MkRect(launcher_items_[2], 3, 3, 0x081120, 11, 12, 1) == nullptr ||
            MkRect(launcher_items_[2], 3, 3, 0x081120, 18, 12, 1) == nullptr ||
            MkRect(launcher_items_[2], 6, 2, 0x081120, 13, 19, 1) == nullptr) { Fail(); return; }
    }
    {   // 播放夹图标:♪ 音符(Material Symbols,同全功能版播放夹)
        lv_obj_t* note = lv_label_create(launcher_items_[3]);
        if (note == nullptr) { Fail(); return; }
        lv_obj_set_style_text_font(note, &font_material_symbols_20_4, 0);
        lv_obj_set_style_text_color(note, lv_color_hex(C_FG), 0);
        lv_label_set_text(note, MATERIAL_SYMBOLS_MUSIC_NOTE);
        lv_obj_center(note);
    }

    app_name_label_ = lv_label_create(root_);
    if (app_name_label_ == nullptr) { Fail(); return; }
    lv_obj_set_style_text_font(app_name_label_, &font_home_cn_16, 0);
    lv_obj_set_style_text_color(app_name_label_, lv_color_hex(C_FG), 0);
    lv_label_set_text(app_name_label_, "");
    lv_obj_align(app_name_label_, LV_ALIGN_BOTTOM_MID, 0, -6);

    LauncherHighlight();
    RefreshClock();

    lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);   // 与菜单版一致:建好先藏,Show 出场
}

void HomeScreen::LauncherHighlight() {
    static const char* kNames[kLauncherCount] = {"想法", "Hermes", "小智", "播放"};
    for (int i = 0; i < kLauncherCount; i++) {
        if (launcher_items_[i] == nullptr) continue;
        lv_obj_set_style_border_color(launcher_items_[i],
            lv_color_hex(i == sel_ ? C_FG : C_DIM), 0);
        lv_obj_set_style_border_width(launcher_items_[i],
            i == sel_ ? 2 : 1, 0);
    }
    if (app_name_label_ != nullptr && sel_ < kLauncherCount) {
        lv_label_set_text_fmt(app_name_label_, "%s · OK 开", kNames[sel_]);
    }
}

void HomeScreen::Show() {
    // APP 前台时主页绝不出头(1Hz RefreshStatus 路径也调 Show,无守卫会
    // 把 APP 盖死——062f8dc 实锤);小智对话中由非 Idle 分支隐藏。
    if (current_app_ >= 0) return;
    if (root_ == nullptr) return;
    lv_obj_clear_flag(root_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(root_);
    visible_ = true;
    LauncherHighlight();
    RefreshClock();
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
            sel_ = (sel_ + kLauncherCount - 1) % kLauncherCount;
            LauncherHighlight();
            return true;
        case 1:
            sel_ = (sel_ + 1) % kLauncherCount;
            LauncherHighlight();
            return true;
        case 2: {
            // 槽位→APP:想法17 / Hermes15 / 小智16(伪索引) / 播放夹10
            static const int kSlotApp[kLauncherCount] = {17, 15, 16, 10};
            SwitchApp(kSlotApp[sel_]);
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
    // ── 播放家族:10=播放文件夹(夹) 3=音乐播放器 8=收音机(夹的子 APP) ──
    if (idx == 3 || idx == 8 || idx == 10) {
        bool alive = idx == 3   ? PlayerApp::Get().Active()
                   : idx == 8   ? RadioApp::Get().Active()
                                : MediaApp::Get().Active();
        if (idx == current_app_ && alive) return;
        if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
            if (current_app_ == 15) HermesApp::Get().Destroy();
            if (current_app_ == 17) IdeaApp::Get().Destroy();
            if (current_app_ == 3 && idx != 3) PlayerApp::Get().Destroy();
            if (current_app_ == 8 && idx != 8) RadioApp::Get().Destroy();
            if (current_app_ == 10 && idx != 10) MediaApp::Get().Destroy();
            // 销毁老 APP → 建立新 APP 全程同锁,无渲染间隙
            current_app_ = idx;
            Hide();
            if (idx == 3) {
                PlayerApp::Get().Create(lv_screen_active());
                PlayerApp::Get().Enter();
            } else if (idx == 8) {
                RadioApp::Get().Create(lv_screen_active());
                RadioApp::Get().Enter();
            } else {
                MediaApp::Get().Create(lv_screen_active());
                MediaApp::Get().Enter();
            }
            lvgl_port_unlock();
        }
        return;
    }
    if (idx != 15) return;
    if (idx == current_app_ && HermesApp::Get().Active()) return;
    if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        if (current_app_ == 15) HermesApp::Get().Destroy();
        if (current_app_ == 17) IdeaApp::Get().Destroy();
        // 同上:销毁老 APP → 建立新 APP 全程同锁
        current_app_ = idx;
        Hide();   // 主页让位(Show() 有 current_app_ 守卫,双保险)
        HermesApp::Get().Create(lv_screen_active());
        HermesApp::Get().Enter();
        lvgl_port_unlock();
    }
}

void HomeScreen::EnterXiaozhiChat() {
    // Hermes 会话必须已停(从主页进入时用户必然已长按退出;保险再收一次)
    if (HermesApp::Get().Active()) {
        HermesApp::Get().Destroy();
    }
    auto& app = Application::GetInstance();
    // 重建让位(menu-home v7):想法/Hermes 会话的栈churn把堆切碎后,
    // MQTT TLS 重建要 8K 连续块(PSA 验签+4437B 写缓冲,实测 -141/alloc
    // failed)——先清字形缓存腾块
    Board::GetInstance().GetDisplay()->ReleaseCachesForMemory();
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
        if (idx == 3) PlayerApp::Get().Destroy();
        if (idx == 8) RadioApp::Get().Destroy();
        if (idx == 10) MediaApp::Get().Destroy();
        current_app_ = -1;
        if (idx == 3 || idx == 8) {
            // 播放器/收音机退出→回播放文件夹:嵌套锁(lvgl_port_lock 递归)
            // 内连续 Hide+建夹,销毁与显示之间无渲染间隙(不闪主页)
            SwitchApp(10);
        } else {
            // 同锁内恢复主页:销毁与 Show 之间不能让 LVGL 渲染,否则露出
            // 一帧底下的小智空闲页(用户看到的"闪一下小智")
            Show();
        }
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
        if (blink_timer_ != nullptr) {
            lv_timer_delete(blink_timer_);   // 定时器独立于对象树,手动删
            blink_timer_ = nullptr;
        }
        lv_obj_delete(root_);
        root_ = nullptr;
        // 子指针已随 root 删除,全部置空防悬空
        clock_label_ = date_label_ = lunar_label_ = app_name_label_ = nullptr;
        battery_text_ = battery_frame_ = battery_fill_ = nullptr;
        avatar_img_ = nullptr;
        for (int i = 0; i < kLauncherCount; i++) launcher_items_[i] = nullptr;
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
    if (battery_text_ != nullptr) {
        char buf[16];
        snprintf(buf, sizeof(buf), charging ? "%d%%+" : "%d%%", battery);
        if (strcmp(buf, lv_label_get_text(battery_text_)) != 0) {
            lv_label_set_text(battery_text_, buf);
        }
    }
    if (battery_fill_ != nullptr) {
        int pct = battery < 0 ? 0 : (battery > 100 ? 100 : battery);
        // 框内可用宽约 20px(24 - 2*1 边框 - 2*1 内边距)
        lv_obj_set_width(battery_fill_, 1 + pct * 19 / 100);
    }
}

// 文本没变就不重设:lv_label_set_text 每次都 strdup+free 再 invalidate。
// 主页每秒刷 3 个 label,是堆上永不停歇的小块折腾(碎片化的帮凶)
static void SetLabelIfChanged(lv_obj_t* label, const char* text) {
    if (strcmp(lv_label_get_text(label), text) != 0) {
        lv_label_set_text(label, text);
    }
}

void HomeScreen::RefreshClock() {
    if (root_ == nullptr) return;
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    if (tm_now.tm_year < 2025 - 1900) {
        SetLabelIfChanged(clock_label_, "--:--");
        SetLabelIfChanged(date_label_, "");
        SetLabelIfChanged(lunar_label_, "");
        return;
    }
    char buf[48];
    snprintf(buf, sizeof(buf), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
    SetLabelIfChanged(clock_label_, buf);

    static const char* weekdays[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    snprintf(buf, sizeof(buf), "%d月%d日 %s", tm_now.tm_mon + 1, tm_now.tm_mday,
             weekdays[tm_now.tm_wday]);
    SetLabelIfChanged(date_label_, buf);

    // 农历(表驱动 1900-2099)
    char lunar[24];
    if (SolarToLunarCn(tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                       lunar, sizeof(lunar))) {
        SetLabelIfChanged(lunar_label_, lunar);
    } else {
        SetLabelIfChanged(lunar_label_, "");
    }
}
