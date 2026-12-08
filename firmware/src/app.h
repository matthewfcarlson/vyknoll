#pragma once

// Glue between the NFC reader, settings and the player.

#include <string>

void app_start();

// Handles a tag by UID (hex), exactly as if it had been placed on the reader.
void app_tag_placed(const char *uid_hex);

// Plays an album (anything a tag can hold: "plex:<key>", a URL or a path)
// in the selected rooms, as placing its tag would. False if no room is set.
// title: shown while its track list loads (nullptr if unknown).
bool app_play_album(const char *ref, const char *title = nullptr);

// UID of the most recently placed tag ("" if none), for assigning albums.
std::string app_last_tag();
