#pragma once

// 480x480 ST7701 RGB panel + GT911 touch, driven by LVGL 9 on its own task.

#include <cstdint>

// Brings up the panel, touch and LVGL. Must run before storage_mount(): the
// panel's init bus shares pins with the SD card's SPI bus.
bool display_start();

// Backlight brightness, 0..100 (0 = off).

// Diagnostics: frames output so far, and colour bars drawn straight into
// the framebuffers (LVGL stays locked out until reboot).
uint32_t display_vsync_count();
// Logs where each touch starts (console: touchlog on|off).
void display_touch_log(bool on);
void display_test_pattern();
// Sends the ST7701 init sequence again (takes the SD card pins: reboot after).
void display_reinit_panel();
// Sends one ST7701 command without parameters (e.g. 0x28 display off).
void display_panel_command(uint8_t cmd);

// Wrap every LVGL call made outside LVGL callbacks with these.
void display_lock();
void display_unlock();

struct DisplayLock {
    DisplayLock() { display_lock(); }
    ~DisplayLock() { display_unlock(); }
};
