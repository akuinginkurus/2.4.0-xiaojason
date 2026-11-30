
#ifndef CAM_LINK_H_
#define CAM_LINK_H_

// Jalur UART (TX/RX) antara C3 dan ESP32-CAM.
//   C3 -> CAM : audio PCM (untuk speaker Bluetooth) dan perintah kamera
//   CAM -> C3 : status Bluetooth, dan jawaban kamera
//
// Format frame (kedua arah):
//   0xA5 0x5A | tipe(1) | panjang(2, little-endian) | payload | checksum(1)
//   checksum = XOR dari tipe, 2 byte panjang, dan semua byte payload.

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>

#include <driver/uart.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "config.h"

namespace camlink {
constexpr uint8_t kMagic0 = 0xA5;
constexpr uint8_t kMagic1 = 0x5A;
constexpr uint8_t kTypeAudio = 0x01;      // C3 -> CAM, payload: PCM int16 mono
constexpr uint8_t kTypeCommand = 0x02;    // C3 -> CAM, payload: teks (dipisah TAB)
constexpr uint8_t kTypeReady = 0x80;      // CAM -> C3
constexpr uint8_t kTypeStatus = 0x81;     // CAM -> C3, payload: [bt_tersambung, isi_buffer_%]
constexpr uint8_t kTypeReplyOk = 0x82;    // CAM -> C3, payload: teks jawaban
constexpr uint8_t kTypeReplyErr = 0x83;   // CAM -> C3, payload: teks error
constexpr size_t kMaxPayload = 4096;
constexpr int kAudioChunkSamples = 512;
constexpr int kExpectedSampleRate = 24000;   // harus sama dengan SRC_RATE di sketch ESP32-CAM
constexpr int64_t kStatusTimeoutUs = 4000000;
constexpr int64_t kLeadUs = 150000;          // kirim paling cepat 150 ms di depan waktu nyata
}  // namespace camlink

class CamLink {
public:
    static CamLink& GetInstance() {
        static CamLink instance;
        return instance;
    }

    // Aman dipanggil berulang kali.
    bool Start() {
        if (started_) {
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
        if (uart_driver_install(port, 2048, 4096, 0, nullptr, 0) != ESP_OK) return false;
        if (uart_param_config(port, &cfg) != ESP_OK) return false;
        if (uart_set_pin(port, CAM_UART_TX_GPIO, CAM_UART_RX_GPIO,
                         UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) return false;

        tx_mutex_ = xSemaphoreCreateMutex();
        reply_sem_ = xSemaphoreCreateBinary();
        payload_ = static_cast<uint8_t*>(malloc(camlink::kMaxPayload));
        if (tx_mutex_ == nullptr || reply_sem_ == nullptr || payload_ == nullptr) return false;

        if (xTaskCreate(RxEntry, "cam_link_rx", 3072, this, 5, nullptr) != pdPASS) return false;
        started_ = true;
        return true;
    }

    // True kalau ESP32-CAM melapor sudah tersambung ke speaker Bluetooth.
    bool BluetoothReady() const {
        return bt_connected_.load() &&
               (esp_timer_get_time() - last_status_us_.load()) < camlink::kStatusTimeoutUs;
    }

    // Kirim PCM mono 16-bit ke ESP32-CAM. Return true kalau diteruskan ke Bluetooth.
    // Return false -> pemanggil harus memutar di speaker lokal.
    // Dipanggil dari task audio_output yang stack-nya kecil: jangan ada log/alokasi di sini.
    bool SendAudio(const int16_t* pcm, int samples, int sample_rate) {
        if (!started_ || samples <= 0 || sample_rate != camlink::kExpectedSampleRate ||
            !BluetoothReady()) {
            return false;
        }
        int remaining = samples;
        const int16_t* p = pcm;
        while (remaining > 0) {
            int n = remaining < camlink::kAudioChunkSamples ? remaining : camlink::kAudioChunkSamples;
            WriteFrame(camlink::kTypeAudio, reinterpret_cast<const uint8_t*>(p), n * 2,
                       portMAX_DELAY);
            p += n;
            remaining -= n;
        }

        // Atur tempo supaya audio terkirim sesuai waktu nyata (UART jauh lebih cepat
        // dari kecepatan putar). Buffer ESP32-CAM menyerap selisih jam yang kecil.
        int64_t now = esp_timer_get_time();
        if (next_audio_us_ == 0 || next_audio_us_ < now - 300000) {
            next_audio_us_ = now;
        }
        next_audio_us_ += static_cast<int64_t>(samples) * 1000000LL / sample_rate;
        int64_t ahead_us = next_audio_us_ - esp_timer_get_time() - camlink::kLeadUs;
        if (ahead_us > 1000) {
            TickType_t ticks = pdMS_TO_TICKS(ahead_us / 1000);
            vTaskDelay(ticks > 0 ? ticks : 1);
        }
        return true;
    }

    // Kirim perintah ke ESP32-CAM dan tunggu jawaban teks. Melempar exception kalau gagal.
    std::string Request(const std::string& command, uint32_t timeout_ms) {
        if (!Start()) {
            throw std::runtime_error("Gagal menyiapkan UART ke ESP32-CAM");
        }
        if (command.size() > camlink::kMaxPayload) {
            throw std::runtime_error("Perintah ke ESP32-CAM terlalu panjang");
        }
        std::lock_guard<std::mutex> request_lock(request_mutex_);
        xSemaphoreTake(reply_sem_, 0);   // buang sisa sinyal lama
        if (!WriteFrame(camlink::kTypeCommand, reinterpret_cast<const uint8_t*>(command.data()),
                        command.size(), pdMS_TO_TICKS(5000))) {
            throw std::runtime_error("Gagal mengirim perintah ke ESP32-CAM");
        }
        if (xSemaphoreTake(reply_sem_, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
            throw std::runtime_error("ESP32-CAM tidak menjawab (timeout), cek kabel TX/RX dan daya");
        }
        std::lock_guard<std::mutex> lock(reply_mutex_);
        if (!reply_ok_) {
            throw std::runtime_error("ESP32-CAM: " + reply_text_);
        }
        return reply_text_;
    }

private:
    CamLink() = default;

    bool WriteFrame(uint8_t type, const uint8_t* data, size_t len, TickType_t wait) {
        if (xSemaphoreTake(tx_mutex_, wait) != pdTRUE) {
            return false;
        }
        const uart_port_t port = static_cast<uart_port_t>(CAM_UART_NUM);
        uint8_t hdr[5] = {camlink::kMagic0, camlink::kMagic1, type,
                          static_cast<uint8_t>(len & 0xFF), static_cast<uint8_t>(len >> 8)};
        uint8_t ck = type ^ hdr[3] ^ hdr[4];
        for (size_t i = 0; i < len; i++) {
            ck ^= data[i];
        }
        uart_write_bytes(port, reinterpret_cast<const char*>(hdr), sizeof(hdr));
        if (len > 0) {
            uart_write_bytes(port, reinterpret_cast<const char*>(data), len);
        }
        uart_write_bytes(port, reinterpret_cast<const char*>(&ck), 1);
        xSemaphoreGive(tx_mutex_);
        return true;
    }

    static void RxEntry(void* arg) {
        static_cast<CamLink*>(arg)->RxLoop();
    }

    void RxLoop() {
        const uart_port_t port = static_cast<uart_port_t>(CAM_UART_NUM);
        uint8_t buf[128];
        while (true) {
            int n = uart_read_bytes(port, buf, sizeof(buf), pdMS_TO_TICKS(20));
            for (int i = 0; i < n; i++) {
                FeedByte(buf[i]);
            }
        }
    }

    void FeedByte(uint8_t b) {
        using namespace camlink;
        switch (state_) {
            case 0:
                if (b == kMagic0) state_ = 1;
                break;
            case 1:
                if (b == kMagic1) state_ = 2;
                else state_ = (b == kMagic0) ? 1 : 0;
                break;
            case 2:
                type_ = b;
                ck_ = b;
                state_ = 3;
                break;
            case 3:
                len_ = b;
                ck_ ^= b;
                state_ = 4;
                break;
            case 4:
                len_ |= static_cast<uint16_t>(b) << 8;
                ck_ ^= b;
                if (len_ > kMaxPayload) {
                    state_ = 0;
                } else if (len_ == 0) {
                    state_ = 6;
                } else {
                    pos_ = 0;
                    state_ = 5;
                }
                break;
            case 5:
                payload_[pos_++] = b;
                ck_ ^= b;
                if (pos_ >= len_) state_ = 6;
                break;
            case 6:
                if (b == ck_) OnFrame(type_, payload_, len_);
                state_ = 0;
                break;
            default:
                state_ = 0;
                break;
        }
    }

    void OnFrame(uint8_t type, const uint8_t* p, size_t len) {
        using namespace camlink;
        if (type == kTypeStatus && len >= 1) {
            bt_connected_.store(p[0] != 0);
            last_status_us_.store(esp_timer_get_time());
        } else if (type == kTypeReplyOk || type == kTypeReplyErr) {
            {
                std::lock_guard<std::mutex> lock(reply_mutex_);
                reply_text_.assign(reinterpret_cast<const char*>(p), len);
                reply_ok_ = (type == kTypeReplyOk);
            }
            xSemaphoreGive(reply_sem_);
        }
    }

    bool started_ = false;
    SemaphoreHandle_t tx_mutex_ = nullptr;
    SemaphoreHandle_t reply_sem_ = nullptr;
    uint8_t* payload_ = nullptr;

    // Parser frame (hanya dipakai task RX).
    int state_ = 0;
    uint8_t type_ = 0;
    uint8_t ck_ = 0;
    uint16_t len_ = 0;
    size_t pos_ = 0;

    std::atomic<bool> bt_connected_{false};
    std::atomic<int64_t> last_status_us_{0};
    int64_t next_audio_us_ = 0;   // hanya dipakai task audio_output

    std::mutex request_mutex_;
    std::mutex reply_mutex_;
    std::string reply_text_;
    bool reply_ok_ = false;
};

#endif  // CAM_LINK_H_
