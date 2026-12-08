#pragma once

// Album art for the now-playing screen.
//
// art_request() takes a Plex thumb path (/library/metadata/<key>/thumb/<v>)
// and, in a one-shot background task, loads the cover with art_load() and
// hands it to the UI with ui_set_art().

#include <cstdint>

constexpr int ART_SIZE = 192;

// Blocking: the cover for a thumb path (album thumb or playlist composite)
// as an RGB565 size x size buffer in PSRAM (the caller frees it with
// heap_caps_free), or nullptr. Loaded from the SD card
// (STORAGE_ROOT/vyknoll/art, the size in the file name) or fetched from
// Plex's photo transcoder as a baseline JPEG and stored there once it has
// decoded. Decoded with the ROM's TJpgDec.
uint16_t *art_load(const char *thumb, int size);

// Shows the cover for thumb ("" clears it). Repeated calls for the cover
// already shown or being fetched do nothing.
void art_request(const char *thumb);
