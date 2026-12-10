#pragma once

// Halaman web + video MJPEG. Halaman di port 80, video di port 81.
// Alamat: http://esp32cam.local
#include "application.h"

#include <esp_camera.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mdns.h>
#include <cstdio>
#include <string>

namespace web_stream {

static const char* kTag = "WebStream";
static httpd_handle_t page_server = nullptr;
static httpd_handle_t video_server = nullptr;

static esp_err_t PageHandler(httpd_req_t* req) {
    static const char kPage[] =
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Kamera Xiaozhi</title></head>"
        "<body style='margin:0;background:#111;color:#eee;font-family:sans-serif;text-align:center'>"
        "<h3>Kamera Xiaozhi</h3>"
        "<img id='v' style='width:100%;max-width:640px' alt='video'>"
        "<script>document.getElementById('v').src='http://'+location.hostname+':81/stream';</script>"
        "</body></html>";
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, kPage, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t VideoHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "multipart/x-mixed-replace;boundary=frame");
    esp_err_t result = ESP_OK;

    while (result == ESP_OK) {
        // WiFi hemat daya membuat video tersendat
        wifi_ps_type_t ps = WIFI_PS_NONE;
        if (esp_wifi_get_ps(&ps) == ESP_OK && ps != WIFI_PS_NONE) {
            esp_wifi_set_ps(WIFI_PS_NONE);
        }

        camera_fb_t* fb = esp_camera_fb_get();
        if (fb == nullptr) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        char header[96];
        int len = snprintf(header, sizeof(header),
                           "\r\n--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                           (unsigned)fb->len);
        result = httpd_resp_send_chunk(req, header, len);
        if (result == ESP_OK) {
            result = httpd_resp_send_chunk(req, reinterpret_cast<const char*>(fb->buf), fb->len);
        }
        esp_camera_fb_return(fb);

        // Saat ngobrol video diperlambat supaya suara tidak putus
        DeviceState state = Application::GetInstance().GetDeviceState();
        bool chatting = state == kDeviceStateConnecting || state == kDeviceStateListening ||
                        state == kDeviceStateSpeaking;
        vTaskDelay(pdMS_TO_TICKS(chatting ? 400 : 100));
    }
    return result;
}

static bool StartServer(httpd_handle_t* server, int port, const char* path,
                        esp_err_t (*handler)(httpd_req_t*)) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = port;
    config.ctrl_port = 32700 + port;
    config.max_open_sockets = 2;
    config.lru_purge_enable = true;
    if (httpd_start(server, &config) != ESP_OK) {
        ESP_LOGE(kTag, "Server port %d gagal", port);
        *server = nullptr;
        return false;
    }
    httpd_uri_t uri = {};
    uri.uri = path;
    uri.method = HTTP_GET;
    uri.handler = handler;
    httpd_register_uri_handler(*server, &uri);
    return true;
}

// Tunggu sampai Xiaozhi siaga (WiFi sudah tersambung), baru nyalakan server
static void StartTask(void*) {
    while (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (StartServer(&page_server, 80, "/", PageHandler)) {
        if (mdns_init() == ESP_OK) {
            mdns_hostname_set("esp32cam");
            mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
        }
    }
    StartServer(&video_server, 81, "/stream", VideoHandler);
    ESP_LOGI(kTag, "Video siap di http://esp32cam.local");
    vTaskDelete(nullptr);
}

inline void Init() {
    xTaskCreate(StartTask, "web_start", 4096, nullptr, 2, nullptr);
}

inline std::string Address() {
    esp_netif_ip_info_t ip = {};
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == nullptr || esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.ip.addr == 0) {
        return "Belum terhubung ke WiFi";
    }
    char text[80];
    snprintf(text, sizeof(text), "http://esp32cam.local atau http://" IPSTR, IP2STR(&ip.ip));
    return text;
}

}  // namespace web_stream
