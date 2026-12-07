#pragma once

// Glue between the NFC reader, settings and the player.

#include <string>

void app_start();

// Handles a tag by UID (hex), exactly as if it had been placed on the reader.
void app_tag_placed(const char *uid_hex);

// UID of the most recently placed tag ("" if none), for assigning albums.
std::string app_last_tag();
