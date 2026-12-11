#pragma once

// Kamera OV2640 pada ESP32-CAM AI-Thinker. Gambar langsung JPEG dari sensor.
#include "board.h"
#include "camera.h"
#include "system_info.h"

#include <esp_camera.h>
#include <esp_log.h>
#include <mutex>

class CamCamera : public Camera {
private:
    camera_fb_t* fb_ = nullptr;
    bool ready_ = false;
    std::mutex start_mutex_;
    std::string explain_url_;
    std::string explain_token_;

    void ReleaseFrame() {
        if (fb_ != nullptr) {
            esp_camera_fb_return(fb_);
            fb_ = nullptr;
        }
    }

public:
    // Kamera TIDAK dinyalakan saat boot: ia mengganggu WiFi saat mode pengaturan.
    // Dipanggil setelah WiFi tersambung (atau saat pertama kali memotret).
    bool Start() {
        std::lock_guard<std::mutex> lock(start_mutex_);
        if (ready_) {
            return true;
        }
        camera_config_t config = {};
        config.pin_pwdn = 32;
        config.pin_reset = -1;
        config.pin_xclk = 0;
        config.pin_sccb_sda = 26;
        config.pin_sccb_scl = 27;
        config.pin_d7 = 35;
        config.pin_d6 = 34;
        config.pin_d5 = 39;
        config.pin_d4 = 36;
        config.pin_d3 = 21;
        config.pin_d2 = 19;
        config.pin_d1 = 18;
        config.pin_d0 = 5;
        config.pin_vsync = 25;
        config.pin_href = 23;
        config.pin_pclk = 22;
        config.xclk_freq_hz = 20000000;
        config.ledc_timer = LEDC_TIMER_0;
        config.ledc_channel = LEDC_CHANNEL_0;
        config.pixel_format = PIXFORMAT_JPEG;
        config.frame_size = FRAMESIZE_VGA;   // 640x480
        config.jpeg_quality = 12;            // makin kecil makin bagus
        config.fb_count = 2;
        config.fb_location = CAMERA_FB_IN_PSRAM;
        config.grab_mode = CAMERA_GRAB_LATEST;

        esp_err_t err = esp_camera_init(&config);
        if (err != ESP_OK) {
            ESP_LOGE("CamCamera", "Kamera gagal: 0x%x", err);
            return false;
        }
        ready_ = true;
        ESP_LOGI("CamCamera", "Kamera siap");
        return true;
    }

    void SetExplainUrl(const std::string& url, const std::string& token) override {
        explain_url_ = url;
        explain_token_ = token;
    }

    bool Capture() override {
        if (!Start()) {
            return false;
        }
        // Buang 2 frame lama supaya yang dikirim gambar terbaru
        for (int i = 0; i < 3; i++) {
            ReleaseFrame();
            fb_ = esp_camera_fb_get();
            if (fb_ == nullptr) {
                ESP_LOGE("CamCamera", "Gagal memotret");
                return false;
            }
        }
        ESP_LOGI("CamCamera", "Foto %u byte", (unsigned)fb_->len);
        return true;
    }

    bool SetHMirror(bool enabled) override {
        sensor_t* s = esp_camera_sensor_get();
        return s != nullptr && s->set_hmirror(s, enabled) == 0;
    }

    bool SetVFlip(bool enabled) override {
        sensor_t* s = esp_camera_sensor_get();
        return s != nullptr && s->set_vflip(s, enabled) == 0;
    }

    std::expected<std::string, std::string> Explain(const std::string& question) override {
        return Explain(question, explain_url_, explain_token_);
    }

    std::expected<std::string, std::string> Explain(const std::string& question,
                                                    const std::string& url,
                                                    const std::string& token) override {
        if (url.empty()) {
            return std::unexpected("Image explain URL is not set");
        }
        if (fb_ == nullptr) {
            return std::unexpected("No camera frame captured");
        }

        const std::string boundary = "----ESP32_CAMERA_BOUNDARY";
        std::string head = "--" + boundary + "\r\n"
            "Content-Disposition: form-data; name=\"question\"\r\n\r\n" +
            question + "\r\n--" + boundary + "\r\n"
            "Content-Disposition: form-data; name=\"file\"; filename=\"camera.jpg\"\r\n"
            "Content-Type: image/jpeg\r\n\r\n";
        const std::string tail = "\r\n--" + boundary + "--\r\n";

        auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);
        http->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
        http->SetHeader("Client-Id", Board::GetInstance().GetUuid().c_str());
        if (!token.empty()) {
            http->SetHeader("Authorization", "Bearer " + token);
        }
        http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
        http->SetHeader("Content-Length", std::to_string(head.size() + fb_->len + tail.size()));

        auto write_all = [&http](const void* data, size_t size) -> bool {
            const char* ptr = static_cast<const char*>(data);
            while (size > 0) {
                auto written = http->Write(ptr, size);
                if (!written || *written <= 0 || static_cast<size_t>(*written) > size) {
                    return false;
                }
                ptr += *written;
                size -= static_cast<size_t>(*written);
            }
            return true;
        };

        bool sent = http->Open("POST", url).has_value() &&
                    write_all(head.data(), head.size()) &&
                    write_all(fb_->buf, fb_->len) &&
                    write_all(tail.data(), tail.size());
        ReleaseFrame();
        if (!sent) {
            http->Close();
            return std::unexpected("Failed to upload photo");
        }

        auto status = http->GetStatusCode();
        if (!status || *status != 200) {
            http->Close();
            return std::unexpected("Photo rejected by server");
        }
        std::string result = http->ReadAll();
        http->Close();
        return result;
    }
};
