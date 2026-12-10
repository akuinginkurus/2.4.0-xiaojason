#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "cam_camera.h"

#include <driver/i2s_std.h>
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
        gpio_reset_pin(FLASH_LED_GPIO);
        gpio_set_direction(FLASH_LED_GPIO, GPIO_MODE_OUTPUT);
        gpio_set_level(FLASH_LED_GPIO, 0);
        InitializeButtons();
        camera_ = new CamCamera();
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
