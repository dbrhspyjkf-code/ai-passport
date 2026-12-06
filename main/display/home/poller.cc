// poller.cc —— 统一数据拉取 task(触发式,2026-12-06 定版:打开才连接)。
// 不再周期自转:只在"打开"事件跑一轮——开机首轮 / 亮屏唤醒沿
// (RequestRefresh,lvgl_display 仲裁)/ 打开 APP 的强制请求
// (Opi/Health/Lottery force)。agenda+金融/weather/IPO 都在轮里,受
// 12K 堆防护栏约束。失败 60s 补试一次,仍失败等下次触发,杜绝
// Pi 离线时的重试长转。息屏期间 arbiter 直接整停本任务。
#include "poller.h"
#include "assets/lang_config.h"
#include "application.h"
#include "board.h"
#include "display.h"

#include <chrono>
#include <cstdio>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "agenda_service.h"
#include "finance_app.h"
#include "home_screen.h"
#include "opi_service.h"
#include "ipo_service.h"
#include "health_service.h"
#include "lottery_service.h"
#include "weather_service.h"
#include "system_info.h"

static const char* TAG = "poller";

// 各项配置(由 lvgl_display 创建主页时写入)
static std::string s_weather_url;
static int s_weather_interval = 10;
static std::string s_agenda_url;
static int s_agenda_interval = 5;
static std::string s_opi_url;   // OrangePi 状态:无周期,仅 APP 打开/OK 的 force 拉取
static std::string s_health_url;   // 健康:同 force 模式(iPhone 推送,数据低频)

void PollerConfig(const std::string& weather_url, int weather_min,
                  const std::string& agenda_url, int agenda_min,
                  const std::string& opi_url,
                  const std::string& health_url) {
    s_weather_url = weather_url;
    s_weather_interval = weather_min;
    s_agenda_url = agenda_url;
    s_agenda_interval = agenda_min;
    s_opi_url = opi_url;
    s_health_url = health_url;
}

Poller& Poller::Get() {
    static Poller instance;
    return instance;
}

void Poller::RequestRefresh() {
    ESP_LOGI(TAG, "refresh requested");
    refresh_now_.store(true);
}

void Poller::Pause() {
    if (!paused_.exchange(true)) ESP_LOGI(TAG, "paused (foreground app holds network)");
}
// Loop 尾部:vTaskDelete 自删(Stop 释放栈的机制)
void Poller::Stop() {
    // 真停:代际 +1 且 running_=false 后,Loop 在下一个检测点(≤1s)退出并自删
    // 任务,释放 12KB 栈(Pause 只是空转仍占内存,播放器/对话需要这块内存)。
    // generation 必须自增:否则 Stop 后立刻 Start 会让老任务看到 running_
    // 重新为真而永不退出,造成两个 poller 并存。
    generation_.fetch_add(1);
    running_.exchange(false);
}
void Poller::Resume() {
    if (paused_.exchange(false)) ESP_LOGI(TAG, "resumed");
}

// 看门狗心跳:任何可能阻塞的 HTTP 调用前、每轮开始、空闲等待循环内都要打。
void Poller::Beat() {
    beat_ms_.store((uint32_t)(esp_timer_get_time() / 1000));
}

// 心跳停滞判定吊死。典型场景:Wi-Fi 瞬断后 esp_http_client 落入 lwIP/ARP
// 黑洞永久阻塞(timeout_ms 覆盖不到),poller 单任务随之吊死,所有数据源
// 永久停更。整机重启是对"任务卡在系统调用里"唯一可靠的恢复:xiaozhi
// 与 Wi-Fi 秒级重连,代价可接受。
void Poller::WatchdogLoop() {
    const uint32_t kTimeoutMs = 150000;   // 正常一轮最坏 ~90s(各服务超时串行)
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(15000));
        if (!running_.load() || paused_.load()) continue;   // 主动暂停/停止不算吊死
        uint32_t beat = beat_ms_.load();
        uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
        if (beat != 0 && (now - beat) > kTimeoutMs) {
            ESP_LOGE(TAG, "poller heartbeat lost for %u ms (HTTP wedged?), restarting system",
                     (unsigned)(now - beat));
            vTaskDelay(pdMS_TO_TICKS(300));   // 让日志写完
            esp_restart();
        }
    }
}

void Poller::Loop() {
    task_alive_.store(true);
    const uint32_t my_gen = generation_.load();   // Stop 后若被快速 Start,老任务凭此严格退出
    auto now_min = []() { return (uint32_t)(esp_timer_get_time() / 1000000ULL / 60); };
    uint32_t last_weather = 0, last_ipo = 0, last_round = 0;
    bool first_round = true;

    // 等 Wi-Fi 获得 IP(否则首个 HTTP 在无网络时发起会永久阻塞——
    // 系统默认时间已 ≥2025,旧的 SNTP 等待被跳过导致 5 秒就发请求)。
    // 最多等 90 秒;之后再等 SNTP(HTTPS 证书需要)最多 60 秒。
    for (int i = 0; i < 180; i++) {
        Beat();
        esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        esp_netif_ip_info_t ip = {};
        if (netif != nullptr &&
            esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    for (int i = 0; i < 120; i++) {
        Beat();
        time_t t = time(NULL);
        struct tm tm_now;
        localtime_r(&t, &tm_now);
        if (tm_now.tm_year >= 2026 - 1900) break;   // 真实时间(SNTP 后)
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    // 开机冷静期:让开 MQTT/OTA/音频引擎/主页字形渲染的内存高峰。
    // 2026-10-25 复测:上述初始化在 4.2s 已全部完成(poller 4.6s 才启动),
    // 且各数据源均为 hermes LAN 纯 HTTP(~2.5K 瞬时客户端,无 TLS)——
    // 老的固定 10s 把首帧数据拖到 16.5s。现改为:基础 2s 覆盖主页字形
    // 渲染,空闲堆 <15K 时逐秒让路,总上限仍 10s(保留老保护语义)。
    if (esp_timer_get_time() < 60000000ULL) {
        for (int i = 0; i < 2; i++) {
            Beat();
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        for (int i = 0; i < 8; i++) {
            uint32_t free_now = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
            if (free_now >= 15360) break;
            ESP_LOGI(TAG, "boot cooldown: heap low (%u B), wait 1s", (unsigned)free_now);
            Beat();
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        ESP_LOGI(TAG, "first round ready: free=%u largest=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
    }

    for (;;) {
        if (!running_.load() || generation_.load() != my_gen) break;   // Stop:退出并自删(释放栈)
        if (paused_.load()) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        uint32_t now = now_min();
        Beat();
        // 2026-11-02: 各服务间加 200ms 间隔 + 低内存防护栏
        // 实锤: 连续 HTTP 挤压堆 → LVGL 画字形临时缓冲分配失败 → bad_alloc abort
        auto heap_guard = []() -> bool {
            return heap_caps_get_free_size(MALLOC_CAP_DEFAULT) > 12288;   // <12KB 跳过
        };
        // agenda + 金融:每轮(5 分钟)都刷新。2026-12-06 起同受防护栏约束:
        // 金融列表画满后空闲堆只剩 ~11KB,这时再起一轮 HTTP 会占掉留给小智
        // TLS 写缓冲(整块 4.4KB)的空间 → MQTT 断线且重连(4.8KB)不上。
        // 跳过算本轮失败:30 秒后再试,内存回来(退出金融)即恢复。
        static bool retried = false;   // 本触发周期内失败已补试过(下一触发重置)
        bool agenda_ok = false;
        if (heap_guard()) {
            ESP_LOGI(TAG, "round start (t=%us, refresh=%d)", (unsigned)(esp_timer_get_time() / 1000000ULL),
                     (int)refresh_now_.load());
            Beat();
            agenda_ok = AgendaService::Get().Poll();   // 内含金融三 tab
        }
        last_round = now;
        vTaskDelay(pdMS_TO_TICKS(200));   // 让堆呼吸

        bool weather_ok = true;
        bool due = first_round || (now - last_weather >= (uint32_t)s_weather_interval);
        if (due && heap_guard()) {
            Beat();
            weather_ok = WeatherService::Get().Poll();
            last_weather = weather_ok ? now_min() : last_weather;
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        // 新股申购(主页常显,数据日级):触发轮内限 60 分钟一次
        if ((first_round || now - last_ipo >= 60) && heap_guard()) {
            Beat();
            IpoService::Get().Poll();
            last_ipo = now_min();
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        // OrangePi 状态:仅按需(APP 打开/OK 刷新),无后台周期
        if (OpiService::Get().ConsumeForce()) {
            Beat();
            OpiService::Get().Poll();
        }
        // 健康:同 force 模式(iPhone 快捷指令推送,数据分钟级低频)
        if (HealthService::Get().ConsumeForce()) {
            Beat();
            HealthService::Get().Poll();
        }
        if (LotteryService::Get().ConsumeForce()) {
            Beat();
            LotteryService::Get().Poll();
        }
        if (first_round) {
            SystemInfo::PrintMemoryMap("poller round1");   // 首轮 HTTP+cJSON 之后的稳态
        }
        first_round = false;
        last_weather = last_weather;  // no-op,保持变量活跃

        // 触发式等待(2026-12-06):成功后无限等触发,不再周期自转;
        // 失败 60s 补试一次,仍失败等下次触发(Pi 离线时不搞重试长转)
        bool round_ok = agenda_ok && weather_ok;
        (void)last_round;
        if (round_ok || retried) {
            for (;;) {
                if (!running_.load() || generation_.load() != my_gen) break;
                if (refresh_now_.exchange(false)) { retried = false; break; }
                if (OpiService::Get().ForcePending()) { retried = false; break; }
                if (HealthService::Get().ForcePending()) { retried = false; break; }
                if (LotteryService::Get().ForcePending()) { retried = false; break; }
                Beat();   // 空闲等待也算存活,否则会被看门狗误判
                vTaskDelay(pdMS_TO_TICKS(500));
            }
        } else {
            for (int i = 0; i < 120; i++) {   // 60s
                if (!running_.load() || generation_.load() != my_gen) break;
                if (refresh_now_.exchange(false)) { retried = false; break; }
                if (OpiService::Get().ForcePending()) { retried = false; break; }
                if (HealthService::Get().ForcePending()) { retried = false; break; }
                if (LotteryService::Get().ForcePending()) { retried = false; break; }
                Beat();
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            retried = true;
        }
    }
    task_alive_.store(false);
    vTaskDelete(NULL);   // Stop 后自删(释放栈)
}

void Poller::Start() {
    if (running_.load()) return;
    // 配置默认值(2026-12-06 结构解法后 PollerConfig 无人调:poller 由 APP
    // 按需 Start,配置在这里兜底;天气 240min 触发轮内年龄门)
    if (s_weather_url.empty()) {
        PollerConfig(WEATHER_API_URL, 240, HOME_AGENDA_BASE_URL, 5,
                     HOME_OPI_BASE_URL, HOME_HEALTH_BASE_URL);
    }
    // 把配置传导给各服务实例(否则其 URL/key 为空,请求全部无效)
    WeatherService::Get().Start(s_weather_url, s_weather_interval);
    AgendaService::Get().Start(s_agenda_url, s_agenda_interval);
    OpiService::Get().Start(s_opi_url);
    IpoService::Get().Start(s_opi_url);   // 同 hermes 基址
    HealthService::Get().Start(s_health_url);
    LotteryService::Get().Start(s_health_url);   // 同 hermes 基址
    running_.store(true);
    // 5KB 栈:实测峰值 2.8KB(全数据源局域网纯 HTTP,cJSON 解析),
    // 栈小一号也更容易在内存碎片化后重建(见下方失败重启)。
    // 仲裁会以 ~1Hz 重试 Start;连续 ~10s 建不出任务说明内存已碎到
    // 无法服务(看门狗对"想跑跑不起来"是盲区),整机重启自愈。
    static int s_start_failures = 0;
    if (xTaskCreate([](void* arg) { static_cast<Poller*>(arg)->Loop(); },
                    "poller", 5120, this, 3, nullptr) != pdPASS) {
        running_.store(false);
        if (++s_start_failures >= 10) {
            ESP_LOGE(TAG, "poller task create failed x%d, heap too fragmented, restarting system",
                     s_start_failures);
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        }
        ESP_LOGE(TAG, "poller task create failed (%d/10)", s_start_failures);
        return;
    }
    s_start_failures = 0;
    // 看门狗只建一次(Stop/Start 重建 poller 时复用同一监控任务)
    // 实测峰值仅 ~300B,1KB 栈足够
    static bool s_watchdog_started = false;
    if (!s_watchdog_started) {
        if (xTaskCreate([](void* arg) { static_cast<Poller*>(arg)->WatchdogLoop(); },
                        "poller_wd", 1024, this, 2, nullptr) == pdPASS) {
            s_watchdog_started = true;
            ESP_LOGI(TAG, "watchdog started (150s heartbeat timeout)");
        } else {
            ESP_LOGE(TAG, "poller watchdog create failed");
        }
    }
}
