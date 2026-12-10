#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/oled_display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "esp32_music.h"
#include "mcp_server.h"
#include "lamp_controller.h"
#include "led/single_led.h"
#include "assets/lang_config.h"

#include <atomic>
#include <wifi_station.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#ifdef SH1106
#include <esp_lcd_panel_sh1106.h>
#endif

#define TAG "CompactWifiBoard"

LV_FONT_DECLARE(font_puhui_14_1);
LV_FONT_DECLARE(font_awesome_14_1);

class CompactWifiBoard : public WifiBoard {
private:
    enum class MusicButtonAction : uint8_t {
        kPlayChildrenSong = 1,
        kPlayNext = 2,
    };

    static constexpr int64_t kMusicTriggerCooldownUs = 1000 * 1000;  // 1000ms 冷却防抖，规避快速重复触发
    static constexpr uint32_t kExtraDebounceMs = 20;                 // 叠加 iot_button 10ms 消抖，总计约 30ms

    i2c_master_bus_handle_t display_i2c_bus_;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;
    Button boot_button_;
    Button touch_button_;
    Button volume_up_button_;
    Button volume_down_button_;
    Button play_children_song_button_;
    Button next_song_button_;
    QueueHandle_t music_cmd_queue_ = nullptr;
    std::atomic<bool> music_action_busy_{false};
    std::atomic<int64_t> last_music_trigger_us_{0};

    void InitializeDisplayI2c() {
        i2c_master_bus_config_t bus_config = {
            .i2c_port = (i2c_port_t)0,
            .sda_io_num = DISPLAY_SDA_PIN,
            .scl_io_num = DISPLAY_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &display_i2c_bus_));
    }

    void InitializeSsd1306Display() {
        // SSD1306 config
        esp_lcd_panel_io_i2c_config_t io_config = {
            .dev_addr = 0x3C,
            .on_color_trans_done = nullptr,
            .user_ctx = nullptr,
            .control_phase_bytes = 1,
            .dc_bit_offset = 6,
            .lcd_cmd_bits = 8,
            .lcd_param_bits = 8,
            .flags = {
                .dc_low_on_data = 0,
                .disable_control_phase = 0,
            },
            .scl_speed_hz = 400 * 1000,
        };

        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c_v2(display_i2c_bus_, &io_config, &panel_io_));

        ESP_LOGI(TAG, "Install SSD1306 driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = -1;
        panel_config.bits_per_pixel = 1;

        esp_lcd_panel_ssd1306_config_t ssd1306_config = {
            .height = static_cast<uint8_t>(DISPLAY_HEIGHT),
        };
        panel_config.vendor_config = &ssd1306_config;

#ifdef SH1106
        ESP_ERROR_CHECK(esp_lcd_new_panel_sh1106(panel_io_, &panel_config, &panel_));
#else
        ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(panel_io_, &panel_config, &panel_));
#endif
        ESP_LOGI(TAG, "SSD1306 driver installed");

        // Reset the display
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        if (esp_lcd_panel_init(panel_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to initialize display");
            display_ = new NoDisplay();
            return;
        }
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, false));

        // Set the display to on
        ESP_LOGI(TAG, "Turning display on");
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

        display_ = new OledDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y,
            {&font_puhui_14_1, &font_awesome_14_1});
    }

    static void MusicButtonTaskEntry(void* arg) {
        static_cast<CompactWifiBoard*>(arg)->MusicButtonTaskLoop();
        vTaskDelete(nullptr);
    }

    void MusicButtonTaskLoop() {
        MusicButtonAction action;
        while (true) {
            if (xQueueReceive(music_cmd_queue_, &action, portMAX_DELAY) != pdTRUE) {
                continue;
            }

            gpio_num_t pin = (action == MusicButtonAction::kPlayChildrenSong)
                ? PLAY_CHILDREN_SONG_BUTTON_GPIO
                : NEXT_SONG_BUTTON_GPIO;

            // 二次低电平确认，过滤短脉冲毛刺
            vTaskDelay(pdMS_TO_TICKS(kExtraDebounceMs));
            if (gpio_get_level(pin) != 0) {
                ESP_LOGD(TAG, "GPIO %d glitch filtered during extra debounce", static_cast<int>(pin));
                music_action_busy_.store(false);
                continue;
            }

            auto music = GetMusic();
            if (music) {
                auto esp32_music = static_cast<Esp32Music*>(music);
                if (action == MusicButtonAction::kPlayChildrenSong) {
                    ESP_LOGI(TAG, "GPIO %d triggered: play children's songs", static_cast<int>(pin));
                    if (!esp32_music->Download("儿歌", "")) {
                        ESP_LOGW(TAG, "Failed to download children's songs");
                    }
                } else if (action == MusicButtonAction::kPlayNext) {
                    ESP_LOGI(TAG, "GPIO %d triggered: play next song", static_cast<int>(pin));
                    if (!esp32_music->PlayNextOrDefault("儿歌")) {
                        ESP_LOGW(TAG, "Failed to play next song");
                    }
                }
            } else {
                ESP_LOGW(TAG, "Music player instance not available");
            }

            // 执行完成后刷新冷却基准时间并释放忙标志
            last_music_trigger_us_.store(esp_timer_get_time());
            music_action_busy_.store(false);
        }
    }

    void InitializeMusicButtonWorker() {
        music_cmd_queue_ = xQueueCreate(1, sizeof(MusicButtonAction));
        if (music_cmd_queue_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create music button command queue");
            return;
        }
        BaseType_t ret = xTaskCreate(
            &CompactWifiBoard::MusicButtonTaskEntry,
            "music_btn_task",
            8192,
            this,
            3,
            nullptr
        );
        if (ret != pdPASS) {
            ESP_LOGE(TAG, "Failed to create music button worker task");
            vQueueDelete(music_cmd_queue_);
            music_cmd_queue_ = nullptr;
        }
    }

    void TriggerMusicAction(MusicButtonAction action) {
        if (music_cmd_queue_ == nullptr) {
            return;
        }

        // 1. 校验 Wi-Fi 与设备状态，避免开机/配网/激活期间误触发
        if (!WifiStation::GetInstance().IsConnected()) {
            ESP_LOGW(TAG, "WiFi not connected, ignoring music button trigger");
            return;
        }
        auto state = Application::GetInstance().GetDeviceState();
        if (state != kDeviceStateIdle && state != kDeviceStateListening && state != kDeviceStateSpeaking) {
            ESP_LOGW(TAG, "Device state %d not ready for music trigger, ignoring", static_cast<int>(state));
            return;
        }

        // 2. 冷却期拦截（规避用户快速连续触发）
        int64_t now_us = esp_timer_get_time();
        int64_t last_us = last_music_trigger_us_.load();
        if (last_us > 0 && (now_us - last_us) < kMusicTriggerCooldownUs) {
            ESP_LOGW(TAG, "Music button trigger ignored (cooldown: %lld ms left)",
                     (kMusicTriggerCooldownUs - (now_us - last_us)) / 1000);
            return;
        }

        // 3. 原子抢占忙标志，防止执行中重入或 G09/G10 同时触发竞争
        bool expected = false;
        if (!music_action_busy_.compare_exchange_strong(expected, true)) {
            ESP_LOGW(TAG, "Music action already in progress, ignoring trigger");
            return;
        }

        // 4. 非阻塞入队，交由独立后台任务执行（避免阻塞 esp_timer）
        if (xQueueSend(music_cmd_queue_, &action, 0) != pdTRUE) {
            music_action_busy_.store(false);
            ESP_LOGW(TAG, "Music command queue full, ignoring trigger");
        }
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting && !WifiStation::GetInstance().IsConnected()) {
                ResetWifiConfiguration();
            }
            app.ToggleChatState();
        });
        touch_button_.OnPressDown([this]() {
            Application::GetInstance().StartListening();
        });
        touch_button_.OnPressUp([this]() {
            Application::GetInstance().StopListening();
        });

        volume_up_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 10;
            if (volume > 100) {
                volume = 100;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_up_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(100);
            GetDisplay()->ShowNotification(Lang::Strings::MAX_VOLUME);
        });

        volume_down_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 10;
            if (volume < 0) {
                volume = 0;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_down_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(0);
            GetDisplay()->ShowNotification(Lang::Strings::MUTED);
        });

        play_children_song_button_.OnPressDown([this]() {
            TriggerMusicAction(MusicButtonAction::kPlayChildrenSong);
        });

        next_song_button_.OnPressDown([this]() {
            TriggerMusicAction(MusicButtonAction::kPlayNext);
        });
    }

    // 物联网初始化，逐步迁移到 MCP 协议
    void InitializeTools() {
        static LampController lamp(LAMP_GPIO);
    }

public:
    CompactWifiBoard() :
        boot_button_(BOOT_BUTTON_GPIO),
        touch_button_(TOUCH_BUTTON_GPIO),
        volume_up_button_(VOLUME_UP_BUTTON_GPIO),
        volume_down_button_(VOLUME_DOWN_BUTTON_GPIO),
        play_children_song_button_(PLAY_CHILDREN_SONG_BUTTON_GPIO),
        next_song_button_(NEXT_SONG_BUTTON_GPIO) {
        InitializeDisplayI2c();
        InitializeSsd1306Display();
        InitializeMusicButtonWorker();
        InitializeButtons();
        InitializeTools();
    }

    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }

    virtual AudioCodec* GetAudioCodec() override {
#ifdef AUDIO_I2S_METHOD_SIMPLEX
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
#else
        static NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
#endif
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
};

DECLARE_BOARD(CompactWifiBoard);
