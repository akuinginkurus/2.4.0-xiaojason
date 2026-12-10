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
print("Board esp32cam-xiaozhi terdaftar")
