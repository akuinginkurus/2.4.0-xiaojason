
#ifndef REMOTE_CAMERA_H_
#define REMOTE_CAMERA_H_

#include <stdexcept>
#include <string>

#include <driver/uart.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "board.h"
#include "camera.h"
#include "config.h"
#include "system_info.h"

// Kamera "jarak jauh": foto diambil dan diunggah oleh ESP32-CAM lewat kabel UART.
// Pin UART diatur di config.h (CAM_UART_*).
class RemoteCamera : public Camera {
public:
    RemoteCamera() = default;

    void SetExplainUrl(const std::string& url, const std::string& token) override {
        explain_url_ = url;
        explain_token_ = token;
    }
    bool Capture() override { return true; }   // foto diambil saat Explain()
    bool SetHMirror(bool) override { return true; }
    bool SetVFlip(bool) override { return true; }

    std::string Explain(const std::string& question) override {
        if (explain_url_.empty()) {
            throw std::runtime_error("Image explain URL belum diset oleh server");
        }
        if (!EnsureInit()) {
            throw std::runtime_error("Gagal menyiapkan UART ke ESP32-CAM");
        }

        std::string line = "IDENTIFY\t" + Clean(explain_url_) + "\t" + Clean(explain_token_) +
                           "\t" + Clean(SystemInfo::GetMacAddress()) +
                           "\t" + Clean(Board::GetInstance().GetUuid()) +
                           "\t" + Clean(question) + "\n";

        const uart_port_t port = static_cast<uart_port_t>(CAM_UART_NUM);
        uart_flush_input(port);
        uart_write_bytes(port, line.data(), line.size());

        // Tunggu balasan sampai 35 detik. Baris selain OK/ERR (mis. READY) diabaikan.
        std::string buf;
        TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(35000);
        while (xTaskGetTickCount() < deadline) {
            uint8_t ch[128];
            int n = uart_read_bytes(port, ch, sizeof(ch), pdMS_TO_TICKS(100));
            if (n <= 0) {
                continue;
            }
            for (int i = 0; i < n; i++) {
                if (ch[i] == '\n') {
                    std::string l = buf;
                    buf.clear();
                    if (l.rfind("OK\t", 0) == 0) {
                        ESP_LOGI("RemoteCamera", "Jawaban %u byte", (unsigned)l.size());
                        return l.substr(3);
                    }
                    if (l.rfind("ERR\t", 0) == 0) {
                        throw std::runtime_error("ESP32-CAM: " + l.substr(4));
                    }
                } else if (ch[i] != '\r' && buf.size() < 8192) {
                    buf += (char)ch[i];
                }
            }
        }
        throw std::runtime_error("ESP32-CAM tidak menjawab (timeout), cek kabel TX/RX dan daya");
    }

private:
    bool EnsureInit() {
        if (inited_) {
            return true;
        }
        const uart_port_t port = static_cast<uart_port_t>(CAM_UART_NUM);
        uart_config_t cfg = {};
        cfg.baud_rate = CAM_UART_BAUD;
        cfg.data_bits = UART_DATA_8_BITS;
        cfg.parity = UART_PARITY_DISABLE;
        cfg.stop_bits = UART_STOP_BITS_1;
        cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
        cfg.source_clk = UART_SCLK_DEFAULT;
        if (uart_driver_install(port, 4096, 0, 0, nullptr, 0) != ESP_OK) return false;
        if (uart_param_config(port, &cfg) != ESP_OK) return false;
        if (uart_set_pin(port, CAM_UART_TX_GPIO, CAM_UART_RX_GPIO,
                         UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) return false;
        inited_ = true;
        return true;
    }

    // Hilangkan TAB dan baris baru supaya tidak merusak format perintah.
    static std::string Clean(std::string s) {
        for (char& c : s) {
            if (c == '\t' || c == '\r' || c == '\n') c = ' ';
        }
        return s;
    }

    bool inited_ = false;
    std::string explain_url_;
    std::string explain_token_;
};

#endif  // REMOTE_CAMERA_H_
