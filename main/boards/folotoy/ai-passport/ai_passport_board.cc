#include "wifi_board.h"
#include "display/lcd_display.h"
#include "codecs/es8311_audio_codec.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "assets/lang_config.h"
#include "cw2017_battery_monitor.h"
#include "display/home/home_screen.h"
#include "display/home/hermes_app.h"
#include "display/home/idea_app.h"
#include "display/home/media_app.h"
#include "display/home/player_app.h"
#include "display/home/radio_app.h"
#include "display/home/theme.h"
#include "display/idle_dim.h"
#include "esp_lvgl_port.h"
#include "ssid_manager.h"
#if __has_include("wifi_defaults.h")
#include "wifi_defaults.h"  // 私有默认凭证(gitignored);缺失时下方的默认空定义生效
#else
#define HOME_DEFAULT_SSID_1 ""
#define HOME_DEFAULT_PASSWORD_1 ""
#define HOME_DEFAULT_SSID_2 ""
#define HOME_DEFAULT_PASSWORD_2 ""
#endif

#include <esp_log.h>
#include <esp_lcd_panel_vendor.h>
#include <button_adc.h>
#include <esp_adc/adc_oneshot.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "AiPassport"

int64_t g_ok_longpress_us = 0;   // OK 长按时刻(防 click 双触发)

// Physical keys share one ADC pin through a resistor ladder (see config.h).
enum {
    kAdcButtonUp = 0,
    kAdcButtonDown,
    kAdcButtonOk,
    kAdcButtonNum,
};

class AiPassportBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t codec_i2c_bus_;
    Button* adc_button_[kAdcButtonNum];
    adc_oneshot_unit_handle_t adc_handle_ = nullptr;
    LcdDisplay* display_;
    Cw2017BatteryMonitor* battery_;

    void InitializeCodecI2c() {
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &codec_i2c_bus_));

        // CW2017 fuel gauge is optional; a missing chip just disables battery UI.
        battery_ = new Cw2017BatteryMonitor(codec_i2c_bus_, BATTERY_CW2017_ADDR);
        battery_->Initialize();
    }

    void ChangeVolume(int delta) {
        auto codec = GetAudioCodec();
        auto volume = codec->output_volume() + delta;
        if (volume > 100) {
            volume = 100;
        }
        if (volume < 0) {
            volume = 0;
        }
        codec->SetOutputVolume(volume);
        GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
    }

    void ToggleChat() {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() == kDeviceStateStarting) {
            EnterWifiConfigMode();
            return;
        }
        app.ToggleChatState();
    }

    void InitializeButtons() {
        for (int i = 0; i < kAdcButtonNum; i++) {
            adc_button_[i] = nullptr;
        }
        adc_oneshot_unit_init_cfg_t init_cfg = {
            .unit_id = ADC_UNIT_1,
        };
        ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_cfg, &adc_handle_));

        button_adc_config_t adc_cfg = {};
        adc_cfg.adc_handle = &adc_handle_;
        adc_cfg.unit_id = ADC_UNIT_1;
        adc_cfg.adc_channel = ADC_CHANNEL_0;

        adc_cfg.button_index = kAdcButtonUp;
        adc_cfg.min = BSP_ADC_BUTTON_UP_MIN;
        adc_cfg.max = BSP_ADC_BUTTON_UP_MAX;
        adc_button_[kAdcButtonUp] = new AdcButton(adc_cfg);

        adc_cfg.button_index = kAdcButtonDown;
        adc_cfg.min = BSP_ADC_BUTTON_DOWN_MIN;
        adc_cfg.max = BSP_ADC_BUTTON_DOWN_MAX;
        adc_button_[kAdcButtonDown] = new AdcButton(adc_cfg);

        adc_cfg.button_index = kAdcButtonOk;
        adc_cfg.min = BSP_ADC_BUTTON_OK_MIN;
        adc_cfg.max = BSP_ADC_BUTTON_OK_MAX;
        // OK:双击窗口 300ms(想法录音靠双击;默认 180ms 偏紧,慢一点的双击会被整组吞掉)
        adc_button_[kAdcButtonOk] = new AdcButton(adc_cfg, 300);

        auto up = adc_button_[kAdcButtonUp];
        auto down = adc_button_[kAdcButtonDown];
        auto ok = adc_button_[kAdcButtonOk];

        // 任意按键按下即视为用户交互:立即从闲置降亮度状态恢复。
        // 任意按键按下即视为用户交互:立即从闲置降亮度状态恢复;
        // Hermes 黑屏断连时顺带亮屏+重开会话(需在主任务跑)。
        auto wake = [](int key) {
            IdleDim::Get().Notify();
            (void)key;
            if (HermesApp::Get().Active()) {
                Application::GetInstance().Schedule([]() {
                    HermesApp::Get().Wake();
                });
            }
        };
        up->OnPressDown([wake]() { wake(0); });
        down->OnPressDown([wake]() { wake(1); });
        ok->OnPressDown([wake]() { wake(2); });

        // ── 路由(Hermes 专用固件):APP 内给 Hermes,主页给启动器 ──
        // UP 短按: Hermes=音量+;小智对话中=音量+;主页=菜单上一项
        up->OnClick([this]() {
            Application::GetInstance().Schedule([this]() {
                auto& hermes = HermesApp::Get();
                if (hermes.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        hermes.HandleKey(0);
                        lvgl_port_unlock();
                    }
                    return;
                }
                if (IdeaApp::Get().Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        IdeaApp::Get().HandleKey(0);   // 想法:上一条
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& radioU = RadioApp::Get();
                if (radioU.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        radioU.HandleKey(0);   // 收音机:音量+
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& mediaU = MediaApp::Get();
                if (mediaU.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        mediaU.HandleKey(0);   // 播放夹:上一项
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& playerU = PlayerApp::Get();
                if (playerU.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        playerU.HandleKey(0);   // 播放器:音量+
                        lvgl_port_unlock();
                    }
                    return;
                }
                if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
                    ChangeVolume(10);   // 小智对话中
                    return;
                }
                if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                    HomeScreen::Get().HandleLauncherKey(0);
                    lvgl_port_unlock();
                }
            });
        });
        // UP 长按: APP=退出;主页=切主题
        up->OnLongPress([this]() {
            Application::GetInstance().Schedule([this]() {
                auto& playerUL = PlayerApp::Get();
                if (playerUL.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        playerUL.HandleKey(4);   // 播放器:上一曲
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& radioUL = RadioApp::Get();
                if (radioUL.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        radioUL.HandleKey(3);   // 收音机:上一台
                        lvgl_port_unlock();
                    }
                    return;
                }
                if (HomeScreen::Get().ExitCurrentApp()) {
                    return;   // 退出(播放器/收音机自动回播放夹,见 home_screen)
                }
                const char* tn = theme::cycle();
                HomeScreen::Get().RebuildTheme();
                char msg[32];
                snprintf(msg, sizeof(msg), "主题: %s", tn);
                GetDisplay()->ShowNotification(msg);
            });
        });

        // DOWN 短按: Hermes=音量-;小智对话中=音量-;主页=菜单下一项
        down->OnClick([this]() {
            Application::GetInstance().Schedule([this]() {
                auto& hermes = HermesApp::Get();
                if (hermes.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        hermes.HandleKey(1);
                        lvgl_port_unlock();
                    }
                    return;
                }
                if (IdeaApp::Get().Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        IdeaApp::Get().HandleKey(1);   // 想法:无功能,消费
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& radioD = RadioApp::Get();
                if (radioD.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        radioD.HandleKey(1);   // 收音机:音量-
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& mediaD = MediaApp::Get();
                if (mediaD.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        mediaD.HandleKey(1);   // 播放夹:下一项
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& playerD = PlayerApp::Get();
                if (playerD.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        playerD.HandleKey(1);   // 播放器:音量-
                        lvgl_port_unlock();
                    }
                    return;
                }
                if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
                    ChangeVolume(-10);   // 小智对话中
                    return;
                }
                if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                    HomeScreen::Get().HandleLauncherKey(1);
                    lvgl_port_unlock();
                }
            });
        });
        // DOWN 长按: Hermes=取消当前对话;主页=静音
        down->OnLongPress([this]() {
            Application::GetInstance().Schedule([this]() {
                auto& playerDL = PlayerApp::Get();
                if (playerDL.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        playerDL.HandleKey(5);   // 播放器:下一曲
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& radioDL = RadioApp::Get();
                if (radioDL.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        radioDL.HandleKey(4);   // 收音机:下一台
                        lvgl_port_unlock();
                    }
                    return;
                }
                if (IdeaApp::Get().Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        IdeaApp::Get().HandleKey(5);   // 想法:停止录音
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& hermes = HermesApp::Get();
                if (hermes.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        hermes.HandleKey(5);   // 取消当前对话/录音
                        lvgl_port_unlock();
                    }
                    return;
                }
                GetAudioCodec()->SetOutputVolume(0);
                GetDisplay()->ShowNotification(Lang::Strings::MUTED);
            });
        });

        // ── OK 键 ──
        ok->OnClick([this]() {
            ESP_LOGI(TAG, "[key] OK click @%lld", (long long)esp_timer_get_time());
            Application::GetInstance().Schedule([this]() {
                extern int64_t g_ok_longpress_us;
                if (g_ok_longpress_us != 0 &&
                    esp_timer_get_time() - g_ok_longpress_us < 3000000LL) {
                    return;   // 长按后 3s 内的 click 忽略(ADC 抖动防双触发)
                }
                if (IdeaApp::Get().Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        IdeaApp::Get().HandleKey(2);   // 想法:录音/停止
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& hermes = HermesApp::Get();
                if (hermes.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        hermes.HandleKey(2);   // 说话/发送
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& radioOK = RadioApp::Get();
                if (radioOK.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        radioOK.HandleKey(2);   // 收音机:播放/停止
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& mediaOK = MediaApp::Get();
                if (mediaOK.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        mediaOK.HandleKey(2);   // 播放夹:进入选中
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& playerOK = PlayerApp::Get();
                if (playerOK.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        playerOK.HandleKey(2);   // 播放器:播放/暂停
                        lvgl_port_unlock();
                    }
                    return;
                }
                if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
                    ToggleChat();   // 小智对话中:开始/停止
                    return;
                }
                if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                    HomeScreen::Get().HandleLauncherKey(2);   // 进入选中模式
                    lvgl_port_unlock();
                }
            });
        });
        // 双击 OK: 想法=录音开始/停止
        ok->OnDoubleClick([this]() {
            Application::GetInstance().Schedule([this]() {
                if (IdeaApp::Get().Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        IdeaApp::Get().HandleKey(6);   // 想法:录音
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& playerDC = PlayerApp::Get();
                if (playerDC.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        playerDC.HandleKey(3);   // 播放器:切 tab
                        lvgl_port_unlock();
                    }
                }
            });
        });
        // 长按 OK: APP=退出即销毁;主页=进选中模式
        ok->OnLongPress([this]() {
            ESP_LOGI(TAG, "[key] OK long @%lld", (long long)esp_timer_get_time());
            Application::GetInstance().Schedule([this]() {
                extern int64_t g_ok_longpress_us;
                g_ok_longpress_us = esp_timer_get_time();
                if (HomeScreen::Get().ExitCurrentApp()) {
                    return;
                }
                if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                    HomeScreen::Get().HandleLauncherKey(2);
                    lvgl_port_unlock();
                }
            });
        });
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_SPI_MOSI_PIN;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_SPI_SCK_PIN;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    // NVS 无任何已保存 SSID 时,注入家庭默认网络(详见 wifi_defaults.h);
    // 注入后仍连不上,小智会照常进入配网模式。
    void InjectDefaultWifi() {
        auto& ssid_manager = SsidManager::GetInstance();
        if (!ssid_manager.GetSsidList().empty()) return;
        if (sizeof(HOME_DEFAULT_SSID_1) > 1) {
            ssid_manager.AddSsid(HOME_DEFAULT_SSID_1, HOME_DEFAULT_PASSWORD_1);
            ESP_LOGI(TAG, "注入默认 Wi-Fi: %s", HOME_DEFAULT_SSID_1);
        }
        if (sizeof(HOME_DEFAULT_SSID_2) > 1) {
            ssid_manager.AddSsid(HOME_DEFAULT_SSID_2, HOME_DEFAULT_PASSWORD_2);
            ESP_LOGI(TAG, "注入默认 Wi-Fi: %s", HOME_DEFAULT_SSID_2);
        }
        if (sizeof(HOME_DEFAULT_SSID_3) > 1) {
            ssid_manager.AddSsid(HOME_DEFAULT_SSID_3, HOME_DEFAULT_PASSWORD_3);
            ESP_LOGI(TAG, "注入默认 Wi-Fi: %s", HOME_DEFAULT_SSID_3);
        }
    }

    void InitializeDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_SPI_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &panel_io));

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RST_PIN;  // -1 -> software reset
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel));

        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);

        // Panel-specific power/porch/gamma sequence for the ST7789P3 module
        // used on the Passport (copied from the original badge firmware).
        static const struct {
            uint8_t command;
            uint8_t data[16];
            uint8_t data_length;
            uint16_t delay_ms;
        } kSt7789P3InitCommands[] = {
            {0xB2, {0x05, 0x05, 0x00, 0x33, 0x33}, 5, 0},
            {0xB7, {0x35}, 1, 0},
            {0xBB, {0x21}, 1, 0},
            {0xC0, {0x2C}, 1, 0},
            {0xC2, {0x01}, 1, 0},
            {0xC3, {0x0B}, 1, 0},
            {0xC4, {0x20}, 1, 0},
            {0xC6, {0x0F}, 1, 0},
            {0xD0, {0xA7, 0xA1}, 2, 0},
            {0xD0, {0xA4, 0xA1}, 2, 0},
            {0xD6, {0xA1}, 1, 0},
            {0xE0, {0xD0, 0x04, 0x08, 0x0A, 0x09, 0x05, 0x2D, 0x43,
                    0x49, 0x09, 0x16, 0x15, 0x26, 0x2B}, 14, 0},
            {0xE1, {0xD0, 0x03, 0x09, 0x0A, 0x0A, 0x06, 0x2E, 0x44,
                    0x40, 0x3A, 0x15, 0x15, 0x26, 0x2A}, 14, 10},
        };
        for (const auto& cmd : kSt7789P3InitCommands) {
            esp_lcd_panel_io_tx_param(panel_io, cmd.command, cmd.data, cmd.data_length);
            if (cmd.delay_ms > 0) {
                vTaskDelay(pdMS_TO_TICKS(cmd.delay_ms));
            }
        }

        esp_lcd_panel_invert_color(panel, DISPLAY_INVERT_COLOR);
        esp_lcd_panel_set_gap(panel, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        esp_lcd_panel_disp_on_off(panel, true);

        display_ = new SpiLcdDisplay(panel_io, panel,
                                     DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                     DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y,
                                     DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

public:
    AiPassportBoard() : display_(nullptr), battery_(nullptr) {
        InitializeCodecI2c();
        InitializeSpi();
        InitializeDisplay();
        InitializeButtons();
        GetBacklight()->RestoreBrightness();
        InjectDefaultWifi();
    }

    virtual AudioCodec* GetAudioCodec() override {
        static Es8311AudioCodec audio_codec(
            codec_i2c_bus_,
            I2C_NUM_0,
            AUDIO_INPUT_SAMPLE_RATE,
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK,
            AUDIO_I2S_GPIO_BCLK,
            AUDIO_I2S_GPIO_WS,
            AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN,
            AUDIO_CODEC_ES8311_ADDR);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }

    virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        if (!battery_ || !battery_->IsPresent()) {
            return false;
        }
        int soc = battery_->GetBatteryLevel();
        if (soc < 0) {
            return false;
        }
        level = soc;
        // CW2017 reports no charge state and the Passport has no charge-detect
        // GPIO, so report a plain (discharging) reading.
        charging = false;
        discharging = true;
        return true;
    }
};

DECLARE_BOARD(AiPassportBoard);
