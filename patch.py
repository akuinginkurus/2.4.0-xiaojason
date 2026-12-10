"""Daftarkan board ESP32-CAM ke source Xiaozhi. Dijalankan dari folder source."""
from pathlib import Path


def insert_before(path, marker, text):
    p = Path(path)
    s = p.read_text(encoding="utf-8")
    if s.count(marker) != 1:
        raise SystemExit(f"Penanda tidak cocok di {path}: {marker!r}")
    p.write_text(s.replace(marker, text + marker), encoding="utf-8")


insert_before(
    "main/Kconfig.projbuild",
    "    config BOARD_TYPE_BREAD_COMPACT_ESP32\n",
    '    config BOARD_TYPE_ESP32CAM_XIAOZHI\n'
    '        bool "ESP32-CAM Xiaozhi"\n'
    '        depends on IDF_TARGET_ESP32\n',
)
insert_before(
    "main/CMakeLists.txt",
    "elseif(CONFIG_BOARD_TYPE_BREAD_COMPACT_ESP32)\n",
    'elseif(CONFIG_BOARD_TYPE_ESP32CAM_XIAOZHI)\n'
    '    set(BOARD_DIR "esp32cam-xiaozhi")\n',
)
# Aktifkan driver kamera untuk ESP32 biasa (bawaan hanya ESP32-S3)
p = Path("main/idf_component.yml")
s = p.read_text(encoding="utf-8")
old = "  espressif/esp32-camera:\n    version: ^2.1.7\n    rules:\n    - if: target in [esp32s3]\n"
if s.count(old) != 1:
    raise SystemExit("Entri esp32-camera tidak ditemukan di idf_component.yml")
p.write_text(s.replace(old, old.replace("[esp32s3]", "[esp32, esp32s3]")), encoding="utf-8")

# Halaman video: server web dan nama esp32cam.local (mDNS)
insert_before(
    "main/CMakeLists.txt",
    "                        esp_app_format\n",
    "                        esp_http_server\n"
    "                        esp_wifi\n",
)
insert_before(
    "main/idf_component.yml",
    "  espressif/esp32-camera:\n",
    "  espressif/mdns: ^1.8.0\n",
)

print("Board esp32cam-xiaozhi terdaftar")
