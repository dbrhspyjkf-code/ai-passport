#include <esp_log.h>
#include <esp_err.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <driver/gpio.h>
#include <esp_event.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdlib>
#include "application.h"

#define TAG "main"

extern "C" void app_main(void)
{
    // 时区一次性设置(必须在任何并发任务首次 localtime/tzset 之前:并发
    // 首次 setenv/tzset + 另一任务 localtime_r 会死锁 newlib 环境锁——
    // 2026-12-05 想法 APP 冻结实锤,fetch 卡 setenv、LVGL 卡 localtime_r)
    setenv("TZ", "CST-8", 1);
    tzset();

    // Initialize NVS flash for WiFi configuration
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS flash to fix corruption");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Initialize and run the application
    auto& app = Application::GetInstance();
    app.Initialize();
    app.Run();  // This function runs the main event loop and never returns
}
