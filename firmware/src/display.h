#pragma once

// 480x480 ST7701 RGB panel + GT911 touch, driven by LVGL 9 on its own task.

#include <cstdint>

// Brings up the panel, touch and LVGL. Must run before storage_mount(): the
// panel's init bus shares pins with the SD card's SPI bus.
bool display_start();

// Backlight brightness, 0..100 (0 = off).
void display_set_brightness(int pct);

// Diagnostics: frames output so far, and colour bars drawn straight into
// the framebuffers (LVGL stays locked out until reboot).
uint32_t display_vsync_count();
void display_test_pattern();

// Wrap every LVGL call made outside LVGL callbacks with these.
void display_lock();
void display_unlock();

struct DisplayLock {
    DisplayLock() { display_lock(); }
    ~DisplayLock() { display_unlock(); }
};
