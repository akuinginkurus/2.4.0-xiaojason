#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "cam_camera.h"
#include "web_stream.h"
#include "mcp_server.h"
#include "led/led.h"

#include <driver/i2s_std.h>
#include <driver/ledc.h>
#include <esp_timer.h>
#include <esp_log.h>

#define TAG "Esp32CamBoard"

// Audio duplex di I2S1, karena I2S0 dipakai kamera pada ESP32
class CamAudioCodec : public NoAudioCodec {
public:
    CamAudioCodec() {
        duplex_ = true;
        input_sample_rate_ = AUDIO_INPUT_SAMPLE_RATE;
        output_sample_rate_ = AUDIO_OUTPUT_SAMPLE_RATE;

        i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(XIAOZHI_I2S_PORT(1), I2S_ROLE_MASTER);
        chan_cfg.dma_desc_num = AUDIO_CODEC_DMA_DESC_NUM;
        chan_cfg.dma_frame_num = AUDIO_CODEC_DMA_FRAME_NUM;
        chan_cfg.auto_clear_after_cb = true;
        ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_handle_, &rx_handle_));

        i2s_std_config_t std_cfg = {
            .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG((uint32_t)output_sample_rate_),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
            .gpio_cfg = {
                .mclk = I2S_GPIO_UNUSED,
                .bclk = AUDIO_I2S_GPIO_BCLK,
                .ws = AUDIO_I2S_GPIO_WS,
                .dout = AUDIO_I2S_GPIO_DOUT,
                .din = AUDIO_I2S_GPIO_DIN,
                .invert_flags = {},
            },
        };
        std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;   // INMP441 L/R ke GND
        ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle_, &std_cfg));
        ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_handle_, &std_cfg));
        ESP_LOGI(TAG, "Audio I2S1 siap");
    }

    // Mic jangan pernah dimatikan: pada ESP32 clock-nya berbagi dengan speaker,
    // sehingga suara bisa macet setelah 15 detik (hemat daya bawaan).
    void EnableInput(bool enable) override {
        if (enable) {
            NoAudioCodec::EnableInput(true);
        }
    }
};

// Indikator status memakai LED flash (GPIO4), diredupkan agar tidak silau.
// Menyala = silakan bicara. Berkedip = tunggu. Mati = siaga atau sedang menjawab.
class StatusLed : public Led {
private:
    static constexpr uint32_t kDuty = 8;   // 0-255, naikkan kalau kurang terang
    esp_timer_handle_t timer_ = nullptr;
    bool lit_ = false;

    void Set(bool on) {
        lit_ = on;
        ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, on ? kDuty : 0);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1);
    }

public:
    StatusLed() {
        // Timer dan channel 0 sudah dipakai kamera, jadi pakai nomor 1
        ledc_timer_config_t timer_cfg = {};
        timer_cfg.speed_mode = LEDC_LOW_SPEED_MODE;
        timer_cfg.duty_resolution = LEDC_TIMER_8_BIT;
        timer_cfg.timer_num = LEDC_TIMER_1;
        timer_cfg.freq_hz = 5000;
        timer_cfg.clk_cfg = LEDC_AUTO_CLK;
        ESP_ERROR_CHECK(ledc_timer_config(&timer_cfg));

        ledc_channel_config_t channel_cfg = {};
        channel_cfg.gpio_num = FLASH_LED_GPIO;
        channel_cfg.speed_mode = LEDC_LOW_SPEED_MODE;
        channel_cfg.channel = LEDC_CHANNEL_1;
        channel_cfg.timer_sel = LEDC_TIMER_1;
        channel_cfg.duty = 0;
        ESP_ERROR_CHECK(ledc_channel_config(&channel_cfg));

        esp_timer_create_args_t args = {};
        args.callback = [](void* arg) {
            auto* led = static_cast<StatusLed*>(arg);
            led->Set(!led->lit_);
        };
        args.arg = this;
        args.name = "status_led";
        ESP_ERROR_CHECK(esp_timer_create(&args, &timer_));
    }

    void OnStateChanged() override {
        esp_timer_stop(timer_);   // aman walau timer tidak berjalan
        switch (Application::GetInstance().GetDeviceState()) {
            case kDeviceStateListening:
                Set(true);
                break;
            case kDeviceStateConnecting:
                Set(true);
                esp_timer_start_periodic(timer_, 150 * 1000);   // kedip cepat
                break;
            case kDeviceStateWifiConfiguring:
            case kDeviceStateActivating:
                Set(true);
                esp_timer_start_periodic(timer_, 700 * 1000);   // kedip lambat
                break;
            default:
                Set(false);
                break;
        }
    }
};

class Esp32CamBoard : public WifiBoard {
private:
    Button talk_button_;
    CamCamera* camera_ = nullptr;

    void InitializeButtons() {
        // Klik: mulai/berhenti bicara. Saat baru menyala, klik = mode atur WiFi.
        talk_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
    }

public:
    Esp32CamBoard() : talk_button_(TALK_BUTTON_GPIO) {
        InitializeButtons();
        camera_ = new CamCamera();
        web_stream::Init();
        McpServer::GetInstance().AddTool(
            "self.camera.get_web_address",
            "Get the web address of the live camera video. Use it when the user asks for the camera address.",
            PropertyList(),
            [](const PropertyList&) -> ToolResult {
                return web_stream::Address();
            });
    }

    virtual Led* GetLed() override {
        static StatusLed led;
        return &led;
    }

    virtual Camera* GetCamera() override {
        return camera_;
    }

    virtual AudioCodec* GetAudioCodec() override {
        static CamAudioCodec codec;
        return &codec;
    }
};

DECLARE_BOARD(Esp32CamBoard);
