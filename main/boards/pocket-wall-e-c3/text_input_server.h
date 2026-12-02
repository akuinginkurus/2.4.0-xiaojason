#ifndef TEXT_INPUT_SERVER_H
#define TEXT_INPUT_SERVER_H

#include <esp_http_server.h>

#include <cstdint>
#include <string>

// Server HTTP kecil untuk mengetik perintah ke Xiaozhi dari HP/laptop
// (satu jaringan WiFi). Buka http://<IP-robot>:8080
class TextInputServer {
public:
    static TextInputServer& GetInstance();

    // Aman dipanggil berulang. Return true jika server berjalan.
    bool Start(uint16_t port = 8080);
    void Stop();

    // Contoh: "http://192.168.1.50:8080" (kosong jika belum dapat IP)
    std::string GetUrl() const;

private:
    TextInputServer() = default;

    static esp_err_t HandleIndex(httpd_req_t* req);
    static esp_err_t HandleSend(httpd_req_t* req);

    httpd_handle_t server_ = nullptr;
    uint16_t port_ = 8080;
};

#endif  // TEXT_INPUT_SERVER_H
