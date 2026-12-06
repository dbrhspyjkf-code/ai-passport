#include "system_info.h"

#include <freertos/task.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <esp_flash.h>
#include <cstdio>
#include <esp_mac.h>
#include <esp_system.h>
#include <esp_partition.h>
#include <esp_app_desc.h>
#include <esp_ota_ops.h>
#include <esp_pm.h>
#if CONFIG_IDF_TARGET_ESP32P4 && !CONFIG_XIAOZHI_NETWORK_ETHERNET
#include "esp_wifi_remote.h"
#endif

#define TAG "SystemInfo"

size_t SystemInfo::GetFlashSize() {
    uint32_t flash_size;
    if (esp_flash_get_size(NULL, &flash_size) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get flash size");
        return 0;
    }
    return (size_t)flash_size;
}

size_t SystemInfo::GetMinimumFreeHeapSize() {
    return esp_get_minimum_free_heap_size();
}

size_t SystemInfo::GetFreeHeapSize() {
    return esp_get_free_heap_size();
}

std::string SystemInfo::GetMacAddress() {
    uint8_t mac[6];
#if CONFIG_XIAOZHI_NETWORK_ETHERNET
    esp_read_mac(mac, ESP_MAC_ETH);
#elif CONFIG_IDF_TARGET_ESP32P4
    esp_wifi_get_mac(WIFI_IF_STA, mac);
#else
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
#endif
    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return std::string(mac_str);
}

std::string SystemInfo::GetChipModelName() {
    return std::string(CONFIG_IDF_TARGET);
}

std::string SystemInfo::GetUserAgent() {
    auto app_desc = esp_app_get_description();
    auto user_agent = std::string(BOARD_NAME "/") + app_desc->version;
    return user_agent;
}

esp_err_t SystemInfo::PrintTaskCpuUsage(TickType_t xTicksToWait) {
    #define ARRAY_SIZE_OFFSET 5
    TaskStatus_t *start_array = NULL, *end_array = NULL;
    UBaseType_t start_array_size, end_array_size;
    configRUN_TIME_COUNTER_TYPE start_run_time, end_run_time;
    esp_err_t ret;
    uint32_t total_elapsed_time;

    //Allocate array to store current task states
    start_array_size = uxTaskGetNumberOfTasks() + ARRAY_SIZE_OFFSET;
    start_array = (TaskStatus_t*)malloc(sizeof(TaskStatus_t) * start_array_size);
    if (start_array == NULL) {
        ret = ESP_ERR_NO_MEM;
        goto exit;
    }
    //Get current task states
    start_array_size = uxTaskGetSystemState(start_array, start_array_size, &start_run_time);
    if (start_array_size == 0) {
        ret = ESP_ERR_INVALID_SIZE;
        goto exit;
    }

    vTaskDelay(xTicksToWait);

    //Allocate array to store tasks states post delay
    end_array_size = uxTaskGetNumberOfTasks() + ARRAY_SIZE_OFFSET;
    end_array = (TaskStatus_t*)malloc(sizeof(TaskStatus_t) * end_array_size);
    if (end_array == NULL) {
        ret = ESP_ERR_NO_MEM;
        goto exit;
    }
    //Get post delay task states
    end_array_size = uxTaskGetSystemState(end_array, end_array_size, &end_run_time);
    if (end_array_size == 0) {
        ret = ESP_ERR_INVALID_SIZE;
        goto exit;
    }

    //Calculate total_elapsed_time in units of run time stats clock period.
    total_elapsed_time = (end_run_time - start_run_time);
    if (total_elapsed_time == 0) {
        ret = ESP_ERR_INVALID_STATE;
        goto exit;
    }

    printf("| Task | Run Time | Percentage\n");
    //Match each task in start_array to those in the end_array
    for (int i = 0; i < start_array_size; i++) {
        int k = -1;
        for (int j = 0; j < end_array_size; j++) {
            if (start_array[i].xHandle == end_array[j].xHandle) {
                k = j;
                //Mark that task have been matched by overwriting their handles
                start_array[i].xHandle = NULL;
                end_array[j].xHandle = NULL;
                break;
            }
        }
        //Check if matching task found
        if (k >= 0) {
            uint32_t task_elapsed_time = end_array[k].ulRunTimeCounter - start_array[i].ulRunTimeCounter;
            uint32_t percentage_time = (task_elapsed_time * 100UL) / (total_elapsed_time * CONFIG_FREERTOS_NUMBER_OF_CORES);
            printf("| %-16s | %8lu | %4lu%%\n", start_array[i].pcTaskName, task_elapsed_time, percentage_time);
        }
    }

    //Print unmatched tasks
    for (int i = 0; i < start_array_size; i++) {
        if (start_array[i].xHandle != NULL) {
            printf("| %s | Deleted\n", start_array[i].pcTaskName);
        }
    }
    for (int i = 0; i < end_array_size; i++) {
        if (end_array[i].xHandle != NULL) {
            printf("| %s | Created\n", end_array[i].pcTaskName);
        }
    }
    ret = ESP_OK;

exit:    //Common return path
    free(start_array);
    free(end_array);
    return ret;
}

namespace {

// 探针流水账。USB 串口在硬复位后要重新枚举,守护进程接上时开机头几秒
// 的行已经丢了——所以每个探针除即时打印外再记一行,等串口连上后整表补打
struct MemMapRow {
    int64_t t_ms;
    uint32_t free_bytes;
    uint32_t largest;
    uint32_t free_blocks;
    uint32_t min_ever;
    char stage[24];
};
MemMapRow g_memmap_rows[16];
int g_memmap_count = 0;

}  // namespace

void SystemInfo::PrintTaskList(const char* label) {
    char buffer[2048];   // ~30 任务 × 48B/行,1000B 会溢出(vTaskList 无长度参数)
    vTaskList(buffer);
    // 本平台 portSTACK_TYPE 是 uint8_t,Stack 列即"历史最小剩余栈"的字节数
    ESP_LOGI(TAG, "Task list [%s] (Stack = min free bytes): \n%s", label, buffer);
}

void SystemInfo::PrintMemoryMap(const char* stage) {
    multi_heap_info_t info;
    heap_caps_get_info(&info, MALLOC_CAP_DEFAULT);
    ESP_LOGI("memmap", "%-22s free=%6u largest=%5u freeblk=%3u min_ever=%u", stage,
             (unsigned)info.total_free_bytes, (unsigned)info.largest_free_block,
             (unsigned)info.free_blocks, (unsigned)info.minimum_free_bytes);
    if (g_memmap_count < (int)(sizeof(g_memmap_rows) / sizeof(g_memmap_rows[0]))) {
        MemMapRow& row = g_memmap_rows[g_memmap_count++];
        row.t_ms = esp_timer_get_time() / 1000;
        row.free_bytes = info.total_free_bytes;
        row.largest = info.largest_free_block;
        row.free_blocks = info.free_blocks;
        row.min_ever = info.minimum_free_bytes;
        snprintf(row.stage, sizeof(row.stage), "%s", stage);
    }
}

void SystemInfo::PrintMemoryMapTable() {
    // 相邻两行之差=上一阶段那块东西的占用
    uint32_t prev_free = 0;
    for (int i = 0; i < g_memmap_count; i++) {
        const MemMapRow& row = g_memmap_rows[i];
        int delta = prev_free ? (int)prev_free - (int)row.free_bytes : 0;
        ESP_LOGI("memmap", "[%7lld ms] %-22s free=%6u (%+6d) largest=%5u freeblk=%3u min_ever=%u",
                 (long long)row.t_ms, row.stage, (unsigned)row.free_bytes, delta,
                 (unsigned)row.largest, (unsigned)row.free_blocks, (unsigned)row.min_ever);
        prev_free = row.free_bytes;
    }
}

void SystemInfo::PrintHeapStats() {
    int free_sram = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    int min_free_sram = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    int largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    ESP_LOGI(TAG, "free sram: %u minimal sram: %u largest blk: %u",
             free_sram, min_free_sram, largest);
}

void SystemInfo::PrintPmLocks() {
    esp_pm_dump_locks(stdout);
}
