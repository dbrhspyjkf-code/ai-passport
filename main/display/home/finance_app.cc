// finance_app.cc —— 金融 APP 实现。
// 后台 poller task 一轮内顺序拉取三个端点(每 tab 一次 HTTP),三个都拉完
// 再持锁换入数据、重建列表一次。解析走 finance_parse.h(零树,不建 cJSON)。
#include "theme.h"
#include "finance_app.h"

#include <cstdio>
#include <cstring>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"

#include "poller_http.h"
#include "poller.h"
#include "agenda_service.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char* TAG = "finance";

// 配色与主页一致
#define C_BG theme::bg()
#define C_FG theme::fg()
#define C_DIM theme::dim()
#define C_HINT theme::hint()
#define C_UP 0xe5493f     // 涨-红
#define C_DOWN 0x2fa653   // 跌-绿

static const char* kBaseUrls[3] = {
    "http://192.168.1.200:8766/api/stocks/indices",
    "http://192.168.1.200:8766/api/stocks/portfolio",
    "http://192.168.1.200:8766/api/market/overview",
};
static const char* kTabNames[3] = {"指数", "自选", "市场"};

// 全量中文字体(GB2312+ASCII,1bpp 16px):金融列表/任意动态中文专用
LV_FONT_DECLARE(font_home_cn_16);

FinanceApp& FinanceApp::Get() {
    static FinanceApp instance;
    return instance;
}

// 拉取失败日志统一带堆水位:C3 上拉取失败几乎都是堆不够或太碎
static void LogFail(const char* what, const char* url) {
    const char* leaf = strrchr(url, '/');
    ESP_LOGW(TAG, "%s: %s (free=%u largest=%u)", what, leaf ? leaf + 1 : url,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
}

void FinanceApp::RefreshAll() {
    if (root_ == nullptr) return;   // APP 已销毁,Poller 调用直接跳过
    static const bool kPortfolioStyle[3] = {false, true, false};
    std::vector<FinItem> got[3];
    bool ok[3] = {false, false, false};
    for (int tab = 0; tab < 3; tab++) {
        if (tab > 0) vTaskDelay(pdMS_TO_TICKS(200));   // 各请求间让堆呼吸(poller 惯例)
        ok[tab] = FetchItems(kBaseUrls[tab], &got[tab], kPortfolioStyle[tab]);
        ESP_LOGI(TAG, "tab %d(%s): %s (%d items)", tab, kTabNames[tab],
                 ok[tab] ? "OK" : "失败", (int)got[tab].size());
    }
    if (!lvgl_port_lock(pdMS_TO_TICKS(1000))) return;
    // 拉取的这几秒里用户可能已退出 APP(对象已销毁):持锁后复查再碰 UI
    if (root_ != nullptr) {
        for (int tab = 0; tab < 3; tab++) {
            if (ok[tab]) {
                data_[tab].swap(got[tab]);   // swap:旧数据留到锁外释放
                tab_failed_[tab] = false;
            } else {
                tab_failed_[tab] = true;
            }
        }
        // 数据到达即重建:进入时/切页时看到的总是最新内容
        RebuildList();
    }
    lvgl_port_unlock();
}

bool FinanceApp::FetchItems(const char* url, std::vector<FinItem>* out, bool portfolio_style) {
    char* body = poller_http::body;   // 仅 poller 任务调用(RefreshAll←AgendaService::Poll),串行安全
    const int kBodyCap = (int)sizeof(poller_http::body);
    int len = 0;
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.method = HTTP_METHOD_GET;
    cfg.timeout_ms = 10000;
    // 收包缓冲 512 即可(响应头 ~230B;正文经它中转读进 body)。默认 2048 要
    // 一整块 2KB 连续堆,堆碎时 init 直接失败、请求都发不出去(2026-12-06
    // 排查"自选/市场拉取失败":服务端只收到指数一个请求)。
    cfg.buffer_size = 512;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    bool ok = false;
    if (client == nullptr) {
        LogFail("http init NULL", url);
    } else {
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            char what[48];
            snprintf(what, sizeof(what), "open fail %s", esp_err_to_name(err));
            LogFail(what, url);
        } else {
            esp_http_client_fetch_headers(client);
            int n;
            while ((n = esp_http_client_read(client, body + len, kBodyCap - len - 1)) > 0) {
                len += n;
                if (len >= kBodyCap - 1) break;
            }
            body[len] = '\0';
            int status = esp_http_client_get_status_code(client);
            if (status == 200 && len > 0) {
                ok = true;
            } else {
                char what[32];
                snprintf(what, sizeof(what), "http %d len=%d", status, len);
                LogFail(what, url);
            }
        }
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    if (!ok) return false;
    if (!FinanceParseItems(body, portfolio_style, out)) {
        LogFail("parse fail", url);
        return false;
    }
    return true;
}

void FinanceApp::Create(lv_obj_t* parent, const lv_font_t* list_font) {
    if (root_ != nullptr) return;
    // 忽略传入的主题字体(子集缺字);金融数据是动态中文,用全量字体
    (void)list_font;
    list_font_ = &font_home_cn_16;

    root_ = lv_obj_create(parent);
    lv_obj_set_size(root_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(root_, lv_color_hex(C_BG), 0);
    lv_obj_set_style_border_width(root_, 0, 0);
    lv_obj_set_style_radius(root_, 0, 0);
    lv_obj_set_style_pad_all(root_, 0, 0);
    lv_obj_set_scrollbar_mode(root_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    // 标题 + Tab 标签(当前高亮)
    for (int i = 0; i < 3; i++) {
        tab_labels_[i] = lv_label_create(root_);
        lv_obj_set_style_text_font(tab_labels_[i], list_font_, 0);
        lv_obj_set_style_text_color(tab_labels_[i], lv_color_hex(C_DIM), 0);
        lv_label_set_text(tab_labels_[i], kTabNames[i]);
        lv_obj_align(tab_labels_[i], LV_ALIGN_TOP_MID, (i - 1) * 72, 8);
    }

    // 当前 Tab 高亮指示条
    // (简化:选中的 tab 文字用前景色,未选中用暗色;SelectTab 里切换颜色)

    // 列表容器(可滚动)
    list_box_ = lv_obj_create(root_);
    lv_obj_set_size(list_box_, LV_HOR_RES, LV_VER_RES - 44 - 24);
    lv_obj_set_style_bg_color(list_box_, lv_color_hex(C_BG), 0);
    lv_obj_set_style_border_width(list_box_, 0, 0);
    lv_obj_set_style_pad_all(list_box_, 4, 0);
    lv_obj_set_flex_flow(list_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list_box_, 6, 0);
    lv_obj_set_scrollbar_mode(list_box_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(list_box_, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_align(list_box_, LV_ALIGN_TOP_MID, 0, 44);

    // 底部提示
    lv_obj_t* hint = lv_label_create(root_);
    lv_obj_set_style_text_font(hint, list_font_, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(C_HINT), 0);
    lv_label_set_text(hint, "上下 滚动 · 长按 切页 · OK 刷新");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -4);

    SelectTab(0);
}

void FinanceApp::SelectTab(int idx) {
    if (idx < 0 || idx > 2) return;
    current_tab_ = idx;
    if (root_ == nullptr) return;
    for (int i = 0; i < 3; i++) {
        lv_obj_set_style_text_color(tab_labels_[i],
            lv_color_hex(i == idx ? C_FG : C_HINT), 0);
    }
    RebuildList();
}

void FinanceApp::RebuildList() {
    if (root_ == nullptr || list_box_ == nullptr) return;
    ESP_LOGI(TAG, "rebuild: tab=%d items=%d", current_tab_,
             (int)data_[current_tab_].size());
    lv_obj_clean(list_box_);
    auto& items = data_[current_tab_];
    if (items.empty()) {
        lv_obj_t* empty = lv_label_create(list_box_);
        if (empty == nullptr) return;   // 堆不足:留空,下次重建再试
        lv_obj_set_style_text_font(empty, list_font_, 0);
        lv_obj_set_style_text_color(empty, lv_color_hex(C_DIM), 0);
        lv_label_set_text(empty, tab_failed_[current_tab_] ? "获取失败 · OK 重试" : "加载中…");
        return;
    }
    // 护栏(2026-12-06 实锤):行对象都是几百字节的小分配,会把最大连续块
    // 切碎——小智 MQTT 的 TLS 写缓冲要一整块 4.4KB,自选 15 行画满后它拿
    // 不到就断线(重连要 4.8KB,更难)。建列表前先扣住一块 4.6KB,画完再还,
    // 给它留位;扣不到(堆已碎)则空闲低于 6KB 就不再加行。
    void* keep = heap_caps_malloc(4608, MALLOC_CAP_DEFAULT);
    const uint32_t kMinFree = keep != nullptr ? 2560 : 6144;
    int built = 0;
    bool truncated = false;
    for (auto& it : items) {
        if (heap_caps_get_free_size(MALLOC_CAP_DEFAULT) < kMinFree) {
            truncated = true;   // 堆太低:画出多少算多少,不跟小智抢内存
            break;
        }
        // 双行卡片(flex 排版):第一行名称;第二行价格+涨跌
        lv_obj_t* row = lv_obj_create(list_box_);
        if (row == nullptr) { truncated = true; break; }
        lv_obj_set_size(row, LV_HOR_RES - 16, 24);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(C_HINT), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* name = lv_label_create(row);
        if (name == nullptr) { truncated = true; break; }
        lv_obj_set_style_text_font(name, list_font_, 0);
        lv_obj_set_style_text_color(name, lv_color_hex(C_FG), 0);
        lv_label_set_text(name, it.name.c_str());
        lv_obj_set_width(name, 104);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 0, 0);

        lv_obj_t* val = lv_label_create(row);
        if (val == nullptr) { truncated = true; break; }
        lv_obj_set_style_text_font(val, list_font_, 0);
        lv_obj_set_style_text_color(val, lv_color_hex(C_FG), 0);
        lv_label_set_text(val, it.value.c_str());
        lv_obj_align(val, LV_ALIGN_RIGHT_MID, -64, 0);

        char pctbuf[16];
        snprintf(pctbuf, sizeof(pctbuf), "%+.2f%%", it.pct);
        lv_obj_t* pct = lv_label_create(row);
        if (pct == nullptr) { truncated = true; break; }
        lv_obj_set_style_text_font(pct, list_font_, 0);
        lv_obj_set_style_text_color(pct, lv_color_hex(
            it.pct > 0 ? C_UP : (it.pct < 0 ? C_DOWN : C_DIM)), 0);
        lv_label_set_text(pct, pctbuf);
        lv_obj_align(pct, LV_ALIGN_RIGHT_MID, 0, 0);
        ++built;
    }
    if (keep != nullptr) heap_caps_free(keep);
    if (truncated) {
        ESP_LOGW(TAG, "list truncated: %d/%d items (free=%u largest=%u)", built,
                 (int)items.size(),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
    }
}

void FinanceApp::Enter() {
    // LVGL 操作必须持锁;带超时——拿不到锁放弃本次(绝不卡 main task)
    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
        if (root_ != nullptr && !active_) {
            lv_obj_clear_flag(root_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(root_);
            active_ = true;
            ESP_LOGI(TAG, "enter: tab=%d items=%d", current_tab_,
                     (int)data_[current_tab_].size());
            RebuildList();  // 立即展示缓存数据(可能为空/失败态)
        }
        lvgl_port_unlock();
    }
    // 数据由统一轮询 task 常驻维护,进入即显示缓存并请求立即刷新
    Poller::Get().RequestRefresh();
}

void FinanceApp::Destroy() {
    Leave();   // active_=false + 隐藏
    if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        if (root_ != nullptr) {
            lv_obj_delete(root_);   // 递归删子对象
            root_ = nullptr;
            // 子对象已随 root_ 销毁:清引用,防 poller 侧晚到的重建用上悬空指针
            list_box_ = nullptr;
            for (int i = 0; i < 3; i++) tab_labels_[i] = nullptr;
        }
        lvgl_port_unlock();
    }
}

void FinanceApp::Leave() {
    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
        if (root_ != nullptr && active_) {
            lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
            active_ = false;
        }
        lvgl_port_unlock();
    }
    // 数据留在内存,再次进入立即可见;后台 task 常驻轮询但频率低
}

void FinanceApp::HandleKey(Key key) {
    // 调用约定:持 LVGL 锁的调用方才允许进入(board 侧已包锁)
    if (!active_ || root_ == nullptr) return;
    switch (key) {
        case KEY_UP: {
            // 轻按:向上滚动(按剩余可滚量钳位,不越界)
            int32_t top = lv_obj_get_scroll_top(list_box_);
            int32_t dy = top < 72 ? top : 72;
            lv_obj_scroll_by(list_box_, 0, dy, LV_ANIM_ON);
            break;
        }
        case KEY_DOWN: {
            // 轻按:向下滚动(按剩余可滚量钳位,不越界)
            int32_t bottom = lv_obj_get_scroll_bottom(list_box_);
            int32_t dy = bottom < 72 ? bottom : 72;
            lv_obj_scroll_by(list_box_, 0, -dy, LV_ANIM_ON);
            break;
        }
        case KEY_OK:
            // 手动刷新:清当前页进入加载态并唤醒轮询 task
            tab_failed_[0] = tab_failed_[1] = tab_failed_[2] = false;
            data_[current_tab_].clear();
            RebuildList();
            Poller::Get().RequestRefresh();
            break;
        case KEY_OK_LONG:
            Leave();
            break;
        case KEY_UP_LONG:
            SelectTab((current_tab_ + 2) % 3);
            break;
        case KEY_DOWN_LONG:
            SelectTab((current_tab_ + 1) % 3);
            break;
    }
}
