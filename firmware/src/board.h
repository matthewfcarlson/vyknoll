#pragma once

// Makerfabs MaTouch ESP32-S3 Parallel TFT with Touch 4.0" (also sold as the
// "ESP32-S3 4 inch display demo kit"). Pins from Makerfabs' examples:
// https://github.com/Makerfabs/ESP32-S3-Parallel-TFT-with-Touch-4inch

// MicroSD over SPI. SCK and MOSI are shared with the ST7701's 3-wire init bus.
#define BOARD_SD_SCK 12
#define BOARD_SD_MISO 13
#define BOARD_SD_MOSI 11
#define BOARD_SD_CS 10

// I2C: GT911 touch and the Mabee/Grove connectors (PN532 goes here).
#define BOARD_I2C_SDA 17
#define BOARD_I2C_SCL 18
#define BOARD_TOUCH_RST 38

// ST7701 3-wire SPI (init only) and RGB565 parallel bus.
#define BOARD_LCD_CS 1
#define BOARD_LCD_SCK 12
#define BOARD_LCD_SDA 11
#define BOARD_LCD_PCLK 21
#define BOARD_LCD_DE 45
#define BOARD_LCD_VSYNC 4
#define BOARD_LCD_HSYNC 5
// B0..B4, G0..G5, R0..R4 (esp_lcd data order is B, G, R from bit 0)
#define BOARD_LCD_DATA_PINS {6, 7, 15, 16, 8, 0, 9, 14, 47, 48, 3, 39, 40, 41, 42, 2}

// Backlight enable (high = on) through a transistor to the AP3019 LED
// driver. It doubles as UART0 RX from the CP2104: powered over the TTL USB
// port, the CP2104 holds it high, which is why Makerfabs' examples never set
// it; powered over the native USB port the line sits low and the screen
// stays dark unless the firmware drives it.
#define BOARD_LCD_BACKLIGHT 44

// On-board I2S amplifier (not used: audio goes to AirPlay).
#define BOARD_I2S_DOUT 19
#define BOARD_I2S_BCLK 20
#define BOARD_I2S_LRCK 46
