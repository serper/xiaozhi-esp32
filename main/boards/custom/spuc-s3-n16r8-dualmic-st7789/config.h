#pragma once

#include <driver/gpio.h>

constexpr int AUDIO_SAMPLE_RATE = 16000;
constexpr gpio_num_t AUDIO_MIC_BCLK = GPIO_NUM_18;
constexpr gpio_num_t AUDIO_MIC_WS = GPIO_NUM_7;
constexpr gpio_num_t AUDIO_MIC_DIN = GPIO_NUM_17;
constexpr gpio_num_t AUDIO_SPK_BCLK = GPIO_NUM_14;
constexpr gpio_num_t AUDIO_SPK_WS = GPIO_NUM_15;
constexpr gpio_num_t AUDIO_SPK_DOUT = GPIO_NUM_16;

constexpr gpio_num_t DISPLAY_MOSI = GPIO_NUM_8;
constexpr gpio_num_t DISPLAY_CLK = GPIO_NUM_9;
constexpr gpio_num_t DISPLAY_DC = GPIO_NUM_12;
constexpr gpio_num_t DISPLAY_RST = GPIO_NUM_13;
constexpr gpio_num_t DISPLAY_BLK = GPIO_NUM_10;
// BOOT button (strapping pin, free after start-up). Only used with CONFIG_SPUC_BOOT_WIFI_CONFIG.
constexpr gpio_num_t BOOT_BUTTON_GPIO = GPIO_NUM_0;
constexpr int DISPLAY_WIDTH = 240;
constexpr int DISPLAY_HEIGHT = 240;
constexpr int DISPLAY_SPI_HZ = 40000000;
constexpr int DISPLAY_SPI_MODE = 3;
// The ST7789 frame memory is 240x320 and this panel shows 240x240. With MADCTL MY (mirror_y) the
// visible window is the last 240 RAM rows, so rows are shifted by 80 (measured on the module:
// the image sat too high with offset 0). SpiLcdDisplay applies it through lv_display_set_offset().
constexpr int DISPLAY_OFFSET_X = 0;
constexpr int DISPLAY_OFFSET_Y = 80;
constexpr bool DISPLAY_INVERT_COLOR = true;
constexpr bool DISPLAY_MIRROR_X = true;
constexpr bool DISPLAY_MIRROR_Y = true;
constexpr bool DISPLAY_SWAP_XY = false;

// Additional acoustic/DMA alignment, deliberately uncalibrated until phase 2B.
constexpr int AUDIO_REFERENCE_DELAY_US = 0;
