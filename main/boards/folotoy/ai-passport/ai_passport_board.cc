#include "wifi_board.h"
#include "display/lcd_display.h"
#include "codecs/es8311_audio_codec.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "assets/lang_config.h"
#include "cw2017_battery_monitor.h"
#include "display/home/finance_app.h"
#include "display/home/home_screen.h"
#include "display/home/tetris_app.h"
#include "display/home/flappy_app.h"
#include "display/home/radio_app.h"
#include "display/home/games_app.h"
#include "display/home/media_app.h"
#include "display/home/answer_app.h"
#include "display/home/player_app.h"
#include "display/home/timer_app.h"
#include "display/home/mail_app.h"
#include "display/home/tools_app.h"
#include "display/home/opi_app.h"
#include "display/home/health_app.h"
#include "display/home/lottery_app.h"
#include "display/home/hermes_app.h"
#include "display/home/idea_app.h"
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
        adc_button_[kAdcButtonOk] = new AdcButton(adc_cfg);

        auto& finance = FinanceApp::Get();
        auto up = adc_button_[kAdcButtonUp];
        auto down = adc_button_[kAdcButtonDown];
        auto ok = adc_button_[kAdcButtonOk];

        // 任意按键按下即视为用户交互:立即从闲置降亮度状态恢复。
        // 游戏高频操作绑"按下瞬间"(OnPressDown)而非释放(OnClick):
        // Flappy 拍翅即时触发。
        auto wake_or_gamekey = [](int key) {
            IdleDim::Get().Notify();
            if (HermesApp::Get().Active()) {
                Application::GetInstance().Schedule([]() {
                    HermesApp::Get().Wake();   // 黑屏断连状态:亮屏+重开会话
                });
            }
            if (FlappyApp::Get().Active()) {
                Application::GetInstance().Schedule([key]() {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        FlappyApp::Get().HandleKey(key);
                        lvgl_port_unlock();
                    }
                });
            }
        };
        up->OnPressDown([wake_or_gamekey]() { wake_or_gamekey(0); });
        down->OnPressDown([wake_or_gamekey]() { wake_or_gamekey(1); });
        ok->OnPressDown([wake_or_gamekey]() { wake_or_gamekey(2); });

        // ============ UP 键 ============
        // 短按: APP 内功能 / 主页=launcher
        up->OnClick([this, &finance]() {
            Application::GetInstance().Schedule([this, &finance]() {
                if (finance.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        finance.HandleKey(FinanceApp::KEY_UP);
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& games = GamesApp::Get();
                if (games.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        games.HandleKey(0);   // 文件夹:上一项
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& tetris = TetrisApp::Get();
                if (tetris.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        tetris.HandleKey(0);   // 左移
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& flappy = FlappyApp::Get();
                if (flappy.Active()) return;   // 拍翅已在按下瞬间处理(OnPressDown)
                auto& radioU = RadioApp::Get();
                if (radioU.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        radioU.HandleKey(0);   // 收音机:短按 UP=音量+
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& mediaU = MediaApp::Get();
                if (mediaU.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        mediaU.HandleKey(0);   // 播放文件夹:上一项
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& player = PlayerApp::Get();
                if (player.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        player.HandleKey(0);   // 音量+
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& mailU = MailApp::Get();
                if (mailU.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        mailU.HandleKey(0);   // 上一封
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& toolsU = ToolsApp::Get();
                if (toolsU.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        toolsU.HandleKey(0);   // 工具文件夹:上一项
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& opiU = OpiApp::Get();
                if (opiU.Active()) return;   // OrangePi:UP/DOWN 无功能,消费
                auto& healthU = HealthApp::Get();
                if (healthU.Active()) return;
                auto& lotteryU = LotteryApp::Get();
                if (lotteryU.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        lotteryU.HandleKey(0);   // 上一页
                        lvgl_port_unlock();
                    }
                    return;
                }   // 健康:UP/DOWN 无功能,消费
                if (IdeaApp::Get().Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        IdeaApp::Get().HandleKey(0);   // 想法:上一条/上滚
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& hermesU = HermesApp::Get();
                if (hermesU.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        hermesU.HandleKey(0);   // Hermes:音量+
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& timerU = TimerApp::Get();
                if (timerU.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        timerU.HandleKey(0);   // 上一个预设
                        lvgl_port_unlock();
                    }
                    return;
                }
                if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        HomeScreen::Get().HandleLauncherKey(0);
                        lvgl_port_unlock();
                    }
                    return;
                }
                ChangeVolume(10);
            });
        });
        // 长按 UP: 播放器=上一曲;金融=切tab;收音机=上一台;其他APP=退出;主页=音量100
        up->OnLongPress([this, &finance]() {
            Application::GetInstance().Schedule([this, &finance]() {
                auto& player = PlayerApp::Get();
                if (player.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        player.HandleKey(4);   // 上一曲
                        lvgl_port_unlock();
                    }
                    return;
                }
                if (finance.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        finance.HandleKey(FinanceApp::KEY_UP_LONG);
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& radioUL = RadioApp::Get();
                if (radioUL.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        radioUL.HandleKey(3);   // 收音机:长按 UP=上一台(退出用长按 OK)
                        lvgl_port_unlock();
                    }
                    return;
                }
                // APP=退出即销毁(释放常驻内存);无 APP=一键换主题
                if (HomeScreen::Get().ExitCurrentApp()) {
                    // 工具子APP(OrangePi12/健康13/双色球14/Hermes15)退出→回工具文件夹
                    // 娱乐子APP(方块6/Flappy7/收音机8)退出→回娱乐文件夹
                    int prev = HomeScreen::Get().last_exited_app();
                    if (prev == 12 || prev == 13 || prev == 14 || prev == 15 || prev == 17)
                        HomeScreen::Get().SwitchApp(11);
                    else if (prev >= 6 && prev <= 8)
                        HomeScreen::Get().SwitchApp(5);
                    return;
                }
                {
                    const char* tn = theme::cycle();
                    HomeScreen::Get().RebuildTheme();
                    char msg[32];
                    snprintf(msg, sizeof(msg), "主题: %s", tn);
                    GetDisplay()->ShowNotification(msg);
                }
            });
        });

        // ============ DOWN 键 ============
        down->OnClick([this, &finance]() {
            Application::GetInstance().Schedule([this, &finance]() {
                if (finance.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        finance.HandleKey(FinanceApp::KEY_DOWN);
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& games = GamesApp::Get();
                if (games.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        games.HandleKey(1);   // 文件夹:下一项
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& tetris = TetrisApp::Get();
                if (tetris.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        tetris.HandleKey(1);   // 右移
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& flappy = FlappyApp::Get();
                if (flappy.Active()) return;   // 拍翅已在按下瞬间处理(OnPressDown)
                auto& radioD = RadioApp::Get();
                if (radioD.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        radioD.HandleKey(1);   // 收音机:短按 DOWN=音量-
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& mediaD = MediaApp::Get();
                if (mediaD.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        mediaD.HandleKey(1);   // 播放文件夹:下一项
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& player = PlayerApp::Get();
                if (player.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        player.HandleKey(1);   // 音量-
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& mailD = MailApp::Get();
                if (mailD.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        mailD.HandleKey(1);   // 下一封
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& toolsD = ToolsApp::Get();
                if (toolsD.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        toolsD.HandleKey(1);   // 工具文件夹:下一项
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& opiD = OpiApp::Get();
                if (opiD.Active()) return;   // OrangePi:UP/DOWN 无功能,消费
                auto& healthD = HealthApp::Get();
                if (healthD.Active()) return;
                auto& lotteryD = LotteryApp::Get();
                if (lotteryD.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        lotteryD.HandleKey(1);   // 下一页
                        lvgl_port_unlock();
                    }
                    return;
                }   // 健康:UP/DOWN 无功能,消费
                if (IdeaApp::Get().Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        IdeaApp::Get().HandleKey(1);   // 想法:下一条/下滚
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& hermesD = HermesApp::Get();
                if (hermesD.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        hermesD.HandleKey(1);   // Hermes:音量-
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& timerD = TimerApp::Get();
                if (timerD.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        timerD.HandleKey(1);   // 下一个预设
                        lvgl_port_unlock();
                    }
                    return;
                }
                if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        HomeScreen::Get().HandleLauncherKey(1);
                        lvgl_port_unlock();
                    }
                    return;
                }
                ChangeVolume(-10);
            });
        });
        // 长按 DOWN: 播放器=下一曲;金融=切tab;方块=硬降;收音机=下一台;主页=静音
        down->OnLongPress([this, &finance]() {
            Application::GetInstance().Schedule([this, &finance]() {
                auto& player = PlayerApp::Get();
                if (player.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        player.HandleKey(5);   // 下一曲
                        lvgl_port_unlock();
                    }
                    return;
                }
                if (finance.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        finance.HandleKey(FinanceApp::KEY_DOWN_LONG);
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& games = GamesApp::Get();
                if (games.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        games.HandleKey(1);   // 文件夹:切换选中(两项同效)
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& tetris = TetrisApp::Get();
                if (tetris.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        tetris.HandleKey(5);   // 硬降
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& flappy = FlappyApp::Get();
                if (flappy.Active()) return;   // 长按不重复拍翅(按下瞬间已响应)
                auto& radioDL = RadioApp::Get();
                if (radioDL.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        radioDL.HandleKey(4);   // 收音机:长按 DOWN=下一台
                        lvgl_port_unlock();
                    }
                    return;
                }
                if (IdeaApp::Get().Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        IdeaApp::Get().HandleKey(5);   // 想法:删除选中
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& hermesDL = HermesApp::Get();
                if (hermesDL.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        hermesDL.HandleKey(5);   // Hermes:取消当前对话
                        lvgl_port_unlock();
                    }
                    return;
                }
                GetAudioCodec()->SetOutputVolume(0);
                GetDisplay()->ShowNotification(Lang::Strings::MUTED);
            });
        });

        // 双击 DOWN: 方块=硬降(直接落底,与长按同效但更快)
        down->OnDoubleClick([this]() {
            Application::GetInstance().Schedule([this]() {
                auto& tetris = TetrisApp::Get();
                if (tetris.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        tetris.HandleKey(5);   // 硬降
                        lvgl_port_unlock();
                    }
                }
            });
        });

        // ============ OK 键 ============
        ok->OnClick([this, &finance]() {
            ESP_LOGI(TAG, "[key] OK click @%lld", (long long)esp_timer_get_time());
            Application::GetInstance().Schedule([this, &finance]() {
                extern int64_t g_ok_longpress_us;
                if (g_ok_longpress_us != 0 &&
                    esp_timer_get_time() - g_ok_longpress_us < 3000000LL) {
                    return;   // 长按后 3s 内的 click 忽略(ADC 抖动防双触发)
                }
                if (finance.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        finance.HandleKey(FinanceApp::KEY_OK);
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& games = GamesApp::Get();
                if (games.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        games.HandleKey(2);   // 文件夹:进入选中游戏
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& tetris = TetrisApp::Get();
                if (tetris.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        tetris.HandleKey(2);   // 旋转
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& flappy = FlappyApp::Get();
                if (flappy.Active()) return;   // 拍翅/开始/重开已在按下瞬间处理
                auto& radioOk = RadioApp::Get();
                if (radioOk.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        radioOk.HandleKey(2);   // 收音机:播放/停止
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& mediaOK = MediaApp::Get();
                if (mediaOK.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        mediaOK.HandleKey(2);   // 播放文件夹:进入选中
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& player = PlayerApp::Get();
                if (player.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        player.HandleKey(2);   // 播放/暂停
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& mailOK = MailApp::Get();
                if (mailOK.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        mailOK.HandleKey(2);   // 刷新
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& toolsOK = ToolsApp::Get();
                if (toolsOK.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        toolsOK.HandleKey(2);   // 工具文件夹:进入选中
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& opiOK = OpiApp::Get();
                if (opiOK.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        opiOK.HandleKey(2);   // OrangePi:刷新
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& healthOK = HealthApp::Get();
                if (healthOK.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        healthOK.HandleKey(2);   // 健康:刷新
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& lotteryOK = LotteryApp::Get();
                if (lotteryOK.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        lotteryOK.HandleKey(2);   // 双色球:刷新
                        lvgl_port_unlock();
                    }
                    return;
                }
                if (IdeaApp::Get().Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        IdeaApp::Get().HandleKey(2);   // 想法:播放/停止/查看
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& hermesOK = HermesApp::Get();
                if (hermesOK.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        hermesOK.HandleKey(2);   // Hermes:说话/发送
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& timerOK = TimerApp::Get();
                if (timerOK.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        timerOK.HandleKey(2);   // 开始/暂停/继续
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& answerOK = AnswerApp::Get();
                if (answerOK.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        answerOK.HandleKey(2);   // 翻开答案
                        lvgl_port_unlock();
                    }
                    return;
                }
                // 主页:对话中/刚结束=切换对话;平静=进选中 APP
                {
                    static int64_t s_last_chat_us = 0;
                    int64_t now_us = esp_timer_get_time();
                    bool chat_recent =
                        Application::GetInstance().GetDeviceState() != kDeviceStateIdle ||
                        (now_us - s_last_chat_us < 5000000LL && s_last_chat_us != 0);
                    if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle && !chat_recent) {
                        if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                            HomeScreen::Get().HandleLauncherKey(2);
                            lvgl_port_unlock();
                        }
                    } else {
                        s_last_chat_us = now_us;
                        ToggleChat();
                    }
                }
            });
        });
        // 双击 OK: 想法=录音开始/结束;播放器=切 tab
        ok->OnDoubleClick([this]() {
            Application::GetInstance().Schedule([this]() {
                if (IdeaApp::Get().Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        IdeaApp::Get().HandleKey(6);   // 想法:录音
                        lvgl_port_unlock();
                    }
                    return;
                }
                auto& player = PlayerApp::Get();
                if (player.Active()) {
                    if (lvgl_port_lock(pdMS_TO_TICKS(500))) {
                        player.HandleKey(3);
                        lvgl_port_unlock();
                    }
                }
            });
        });
        // 长按 OK: APP=退出即销毁(金融/游戏/播放器等一律销毁,释放常驻
        // 内存);主页=对话
        ok->OnLongPress([this, &finance]() {
            ESP_LOGI(TAG, "[key] OK long @%lld", (long long)esp_timer_get_time());
            Application::GetInstance().Schedule([this, &finance]() {
                extern int64_t g_ok_longpress_us;
                g_ok_longpress_us = esp_timer_get_time();
                if (HomeScreen::Get().ExitCurrentApp()) {
                    // 工具子APP(OrangePi12/健康13/双色球14/Hermes15)退出→回工具文件夹
                    // 娱乐子APP(方块6/Flappy7/收音机8)退出→回娱乐文件夹
                    int prev = HomeScreen::Get().last_exited_app();
                    if (prev == 12 || prev == 13 || prev == 14 || prev == 15 || prev == 17)
                        HomeScreen::Get().SwitchApp(11);
                    else if (prev >= 6 && prev <= 8)
                        HomeScreen::Get().SwitchApp(5);
                    return;
                }
                if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                    ToggleChat();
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
