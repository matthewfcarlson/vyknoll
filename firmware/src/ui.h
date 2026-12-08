#pragma once

#include <cstdint>

// Touch UI: now playing (room, track, transport, volume) and a room picker.
// Call after display_start(), player_start() and settings_init().
void ui_start();
// Opens the room picker and starts a scan (as tapping the room button does).
void ui_open_rooms();
// Opens the album list (as the "Browse albums" button does).
void ui_open_albums();

// Shows album art: an RGB565 w x h buffer in PSRAM, which the UI now owns
// (freed when replaced). nullptr clears it. Callable from any task.
void ui_set_art(uint16_t *pixels, int w, int h);

// Quiet mode timeout (0 = never) and waking the screen.
void ui_set_quiet_seconds(int seconds);
void ui_wake();
