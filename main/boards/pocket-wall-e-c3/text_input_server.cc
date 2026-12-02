#include "text_input_server.h"

#include "application.h"

#include <esp_log.h>
#include <esp_netif.h>

#include <cstdio>
#include <cstring>

static const char* TAG = "TextInput";

static const char kIndexHtml[] = R"HTML(<!doctype html>
<html lang="id"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Ketik ke Wall-E</title>
<style>
body{font-family:sans-serif;background:#111;color:#eee;margin:0;padding:16px;max-width:560px;margin:auto}
h1{font-size:18px}
textarea{width:100%;box-sizing:border-box;height:90px;font-size:17px;padding:10px;border-radius:8px;border:1px solid #444;background:#222;color:#eee}
button{width:100%;margin-top:10px;padding:14px;font-size:17px;border:0;border-radius:8px;background:#2e7d32;color:#fff}
#st{margin-top:10px;min-height:20px;color:#9ccc65}
.c{display:flex;flex-wrap:wrap;gap:6px;margin-top:12px}
.c span{background:#333;padding:6px 10px;border-radius:14px;font-size:14px}
</style></head><body>
<h1>Ketik ke Wall-E</h1>
<textarea id="t" maxlength="250" placeholder="Putar lagu ... dari ..."></textarea>
<button id="b">Kirim</button>
<div id="st"></div>
<div class="c" id="h"></div>
<script>
var t=document.getElementById('t'),st=document.getElementById('st'),h=document.getElementById('h');
function hist(){var a=[];try{a=JSON.parse(localStorage.getItem('h')||'[]')}catch(e){}return a}
function draw(){h.innerHTML='';hist().forEach(function(x){var s=document.createElement('span');s.textContent=x;s.onclick=function(){t.value=x};h.appendChild(s)})}
function send(){
  var v=t.value.trim();if(!v)return;
  st.style.color='#ccc';st.textContent='Mengirim...';
  fetch('/send',{method:'POST',body:v}).then(function(r){
    if(!r.ok)throw 0;
    st.style.color='#9ccc65';st.textContent='Terkirim';
    var a=hist().filter(function(x){return x!==v});a.unshift(v);
    try{localStorage.setItem('h',JSON.stringify(a.slice(0,8)))}catch(e){}
    t.value='';draw();
  }).catch(function(){st.style.color='#ef5350';st.textContent='Gagal kirim'});
}
document.getElementById('b').onclick=send;
t.addEventListener('keydown',function(e){if(e.key==='Enter'&&!e.shiftKey){e.preventDefault();send()}});
draw();
</script></body></html>)HTML";

TextInputServer& TextInputServer::GetInstance() {
    static TextInputServer instance;
    return instance;
}

bool TextInputServer::Start(uint16_t port) {
    if (server_ != nullptr) {
        return true;
    }
    port_ = port;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = port;
    config.ctrl_port = 32770;  // beda dari server kontrol lain (32769)
    config.max_open_sockets = 2;
    config.max_uri_handlers = 4;
    config.lru_purge_enable = true;
    config.stack_size = 5120;

    if (httpd_start(&server_, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        server_ = nullptr;
        return false;
    }

    httpd_uri_t index_uri = {};
    index_uri.uri = "/";
    index_uri.method = HTTP_GET;
    index_uri.handler = HandleIndex;
    httpd_register_uri_handler(server_, &index_uri);

    httpd_uri_t send_uri = {};
    send_uri.uri = "/send";
    send_uri.method = HTTP_POST;
    send_uri.handler = HandleSend;
    httpd_register_uri_handler(server_, &send_uri);

    ESP_LOGI(TAG, "Text input server: %s", GetUrl().c_str());
    return true;
}

void TextInputServer::Stop() {
    if (server_ != nullptr) {
        httpd_stop(server_);
        server_ = nullptr;
    }
}

std::string TextInputServer::GetUrl() const {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == nullptr) {
        return "";
    }
    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(netif, &ip_info) != ESP_OK || ip_info.ip.addr == 0) {
        return "";
    }
    char buf[40];
    snprintf(buf, sizeof(buf), "http://" IPSTR ":%u", IP2STR(&ip_info.ip), (unsigned)port_);
    return buf;
}

esp_err_t TextInputServer::HandleIndex(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, kIndexHtml, sizeof(kIndexHtml) - 1);
}

esp_err_t TextInputServer::HandleSend(httpd_req_t* req) {
    constexpr size_t kMaxLen = 300;
    size_t len = req->content_len;
    if (len == 0 || len > kMaxLen) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad length");
        return ESP_FAIL;
    }

    char buf[kMaxLen + 1];
    size_t got = 0;
    int retries = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++retries < 5) {
            continue;
        }
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += r;
    }
    buf[got] = '\0';

    std::string text(buf, got);
    size_t b = text.find_first_not_of(" \t\r\n");
    size_t e = text.find_last_not_of(" \t\r\n");
    if (b == std::string::npos) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty");
        return ESP_FAIL;
    }
    text = text.substr(b, e - b + 1);

    ESP_LOGI(TAG, "Typed: %s", text.c_str());
    Application::GetInstance().SendTextInput(text);

    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "ok");
}
