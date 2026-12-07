#pragma once

// Touch UI: now playing (room, track, transport, volume) and a room picker.
// Call after display_start(), player_start() and settings_init().
void ui_start();
// Opens the room picker and starts a scan (as tapping the room button does).
void ui_open_rooms();
// Opens the album list (as the "Browse albums" button does).
void ui_open_albums();
