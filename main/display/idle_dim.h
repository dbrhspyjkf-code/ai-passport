#pragma once

// idle_dim —— 闲置自动降亮度 + 息屏 + WiFi 省电联动。
//
// 规则:设备处于 idle(无对话/配网)且连续 2 分钟无任何按键交互时,
// 背光降到 kDimBrightness;再过 1 分钟息屏(背光 0),同时 WiFi 进省电
// (MAX_MODEM);任意按键按下立即恢复原亮度并退出 WiFi 省电。
// —— 省电跟随屏幕状态(用户 2026-12-05 拍板),替代旧"空闲即省电"。
//
// 亮度只做运行期临时调整(permanent=false),不写 Settings,
// 因此不会覆盖用户在 MCP/配网里设置的永久亮度。

#include <atomic>
#include <cstdint>

class IdleDim {
public:
    static IdleDim& Get();

    // 记录一次用户交互(按键按下)。若当前处于降亮度状态,立即恢复。
    void Notify();

    // 当前已闲置毫秒数(Hermes 深度省电判断用)。
    uint32_t idle_ms() const;

    // 是否已息屏(阶段 2)。息屏时主页没人看,后台轮询整段停掉省网络+堆。
    bool ScreenOff() const { return screen_off_.load(); }

    // 1Hz 调用(UpdateStatusBar 内):推进闲置计时,到点降亮度。
    void Tick();

private:
    IdleDim();

    static uint32_t NowMs();

    std::atomic<uint32_t> last_activity_ms_;
    std::atomic<bool> dimmed_{false};
    std::atomic<bool> screen_off_{false};   // 阶段 2:已息屏(WiFi 省电中)
    std::atomic<uint8_t> saved_brightness_{0};
};
