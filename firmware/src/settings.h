#pragma once

// Persistent settings in NVS: the current room (AirPlay receiver name), the
// volume, and the table mapping NFC tag UIDs to albums (file or directory).

#include <cstddef>
#include <string>
#include <vector>

void settings_init();

// The rooms (AirPlay receiver names) music plays in. Several can be on at
// once. settings_room() is the first, or "".
std::vector<std::string> settings_rooms();
void settings_set_rooms(const std::vector<std::string> &rooms);
std::string settings_room();
void settings_set_room(const char *room); // just this one room
// The rooms as one comma-separated string, as player_play() takes them.
std::string settings_rooms_joined();

int settings_volume();
void settings_set_volume(int pct);

// ALAC instead of PCM to the speakers (console "alac on|off"). Until it is
// first set, menuconfig's VYKNOLL_ALAC (off by default).
bool settings_alac();
void settings_set_alac(bool on);

// Quiet mode: seconds without music or touches before the screen goes
// dark (0 = never). Default 60.
int settings_quiet_seconds();
void settings_set_quiet_seconds(int seconds);

struct TagEntry {
    std::string uid;  // uppercase hex
    std::string path; // directory or file under /sdcard (or anything player_play accepts)
};

// Returns the path for a tag UID, or an empty string.
std::string settings_tag_lookup(const char *uid);
void settings_tag_set(const char *uid, const char *path);
bool settings_tag_remove(const char *uid);
std::vector<TagEntry> settings_tags();
