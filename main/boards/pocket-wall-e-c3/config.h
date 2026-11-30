#ifndef POCKET_WALL_E_C3_CONFIG_H
#define POCKET_WALL_E_C3_CONFIG_H

#include <driver/gpio.h>

#define AUDIO_INPUT_SAMPLE_RATE 24000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

// Shared-clock full-duplex I2S: INMP441 + MAX98357A.
#define AUDIO_I2S_GPIO_BCLK GPIO_NUM_2
#define AUDIO_I2S_GPIO_WS GPIO_NUM_1
#define AUDIO_I2S_GPIO_DOUT GPIO_NUM_3
#define AUDIO_I2S_GPIO_DIN GPIO_NUM_0

#define DISPLAY_SDA_PIN GPIO_NUM_21
#define DISPLAY_SCL_PIN GPIO_NUM_20
#define DISPLAY_WIDTH 128
#define DISPLAY_HEIGHT 64
#define DISPLAY_MIRROR_X true
#define DISPLAY_MIRROR_Y true

#define BUILTIN_LED_GPIO GPIO_NUM_8

#define ACTION_BUTTON_GPIO GPIO_NUM_9

// UART ke ESP32-CAM (kamera). Pin ini dulu dipakai motor (GPIO5/6/7/10).
// GPIO7 dan GPIO10 sekarang kosong (cadangan).
#define CAM_UART_NUM 1
#define CAM_UART_TX_GPIO GPIO_NUM_6   // -> GPIO13 ESP32-CAM
#define CAM_UART_RX_GPIO GPIO_NUM_5   // <- GPIO33 ESP32-CAM
#define CAM_UART_BAUD 115200

// Modul WS2812B (8 LED) untuk efek joget. Data di GPIO4, VCC 5V, GND disatukan dengan
// board. DANCE_LED_BRIGHTNESS (0-255) membatasi arus supaya catu daya tidak drop;
// 64 ~ 25% cukup terang dan menjaga arus total jauh di bawah 150 mA.
#define DANCE_LED_GPIO GPIO_NUM_4
#define DANCE_LED_COUNT 8
#define DANCE_LED_BRIGHTNESS 64

// Layar pembuka saat robot pertama dinyalakan (menggantikan tampilan standar xiaozhi).
// Ubah teks sesuai keinginan; isi BOOT_SPLASH_SUBTITLE dengan "" kalau tidak perlu baris kedua.
// Layar pembuka tampil minimal BOOT_SPLASH_MIN_MS, lalu hilang saat robot siap (standby).
// BOOT_SPLASH_MAX_MS = batas paling lama kalau robot tak kunjung siap.
#define BOOT_SPLASH_TITLE "Pocket WALL-E"
#define BOOT_SPLASH_SUBTITLE "Radio by Arie"
#define BOOT_SPLASH_MIN_MS 2500
#define BOOT_SPLASH_MAX_MS 25000

#endif  // POCKET_WALL_E_C3_CONFIG_H
