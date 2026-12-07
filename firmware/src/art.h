#pragma once

// Album art for the now-playing screen.
//
// art_request() takes a Plex thumb path (/library/metadata/<key>/thumb/<v>)
// and, in a one-shot background task, loads the cover from the SD card
// (STORAGE_ROOT/vyknoll/art) or fetches it from Plex's photo transcoder at
// ART_SIZE x ART_SIZE (a baseline JPEG of about 20 KB) and stores it there.
// It is decoded with the ROM's TJpgDec into an RGB565 buffer in PSRAM and
// handed to the UI with ui_set_art().

#include <cstdint>

constexpr int ART_SIZE = 192;

// Shows the cover for thumb ("" clears it). Repeated calls for the cover
// already shown or being fetched do nothing.
void art_request(const char *thumb);
