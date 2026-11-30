#ifndef REMOTE_CAMERA_H_
#define REMOTE_CAMERA_H_

#include <stdexcept>
#include <string>

#include "board.h"
#include "camera.h"
#include "cam_link.h"
#include "system_info.h"

// Kamera "jarak jauh": foto diambil dan diunggah oleh ESP32-CAM, lewat jalur UART (CamLink).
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
        // Isi perintah: url TAB token TAB device TAB client TAB pertanyaan
        std::string cmd = Clean(explain_url_) + "\t" + Clean(explain_token_) +
                          "\t" + Clean(SystemInfo::GetMacAddress()) +
                          "\t" + Clean(Board::GetInstance().GetUuid()) +
                          "\t" + Clean(question);
        return CamLink::GetInstance().Request(cmd, 35000);
    }

private:
    // Hilangkan TAB dan baris baru supaya tidak merusak format perintah.
    static std::string Clean(std::string s) {
        for (char& c : s) {
            if (c == '\t' || c == '\r' || c == '\n') c = ' ';
        }
        return s;
    }

    std::string explain_url_;
    std::string explain_token_;
};

#endif  // REMOTE_CAMERA_H_
