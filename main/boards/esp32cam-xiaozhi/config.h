#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

// Mic dan speaker satu clock, jadi sample rate harus sama
#define AUDIO_INPUT_SAMPLE_RATE  16000
#define AUDIO_OUTPUT_SAMPLE_RATE 16000

#define AUDIO_I2S_GPIO_BCLK GPIO_NUM_14   // MAX BCLK + INMP SCK
#define AUDIO_I2S_GPIO_WS   GPIO_NUM_15   // MAX LRC  + INMP WS
#define AUDIO_I2S_GPIO_DOUT GPIO_NUM_12   // ke MAX DIN
#define AUDIO_I2S_GPIO_DIN  GPIO_NUM_13   // dari INMP SD

#define TALK_BUTTON_GPIO    GPIO_NUM_2    // tombol ke GND
#define FLASH_LED_GPIO      GPIO_NUM_4    // LED flash, dimatikan

#endif
