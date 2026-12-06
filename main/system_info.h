#ifndef _SYSTEM_INFO_H_
#define _SYSTEM_INFO_H_

#include <string>

#include <esp_err.h>
#include <freertos/FreeRTOS.h>

class SystemInfo {
public:
    static size_t GetFlashSize();
    static size_t GetMinimumFreeHeapSize();
    static size_t GetFreeHeapSize();
    static std::string GetMacAddress();
    static std::string GetChipModelName();
    static std::string GetUserAgent();
    static esp_err_t PrintTaskCpuUsage(TickType_t xTicksToWait);
    // label 用来说明快照时机(开机/对话结束后…);Stack 列=历史最小剩余栈,字节
    static void PrintTaskList(const char* label);
    static void PrintHeapStats();
    static void PrintPmLocks();
    // 内存地图探针:打一行 free / 最大连续块 / 空闲块数 / 历史最低。
    // largest 与 freeblk 一起看碎片化(free 不小但 largest 小、freeblk 多=碎了)。
    static void PrintMemoryMap(const char* stage);
    // 把前 16 个探针(开机各阶段)整表补打,带相邻两行的 free 差值。
    // USB 串口硬复位后要重新枚举,开机的行常常没接住,靠它补。
    static void PrintMemoryMapTable();
};

#endif // _SYSTEM_INFO_H_
