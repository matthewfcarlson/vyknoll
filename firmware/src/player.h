#pragma once

// Playback task: owns the AirPlay session and plays a list of files from
// storage to one receiver, track after track in a single continuous stream.

#include <cstddef>
#include <cstdint>

enum class PlayerState { Idle, Connecting, Playing, Paused, Error };

struct PlayerStatus {
    PlayerState state;
    char receiver[64];
    char track[128];  // title tag, or the file name without extension
    char artist[96];
    char album[128];
    int track_index; // 0-based
    int track_count;
    int volume;      // 0..100
    uint32_t position_ms;
    uint32_t duration_ms; // 0 if unknown (MP3 without a full scan)
};

void player_start();

// Plays every supported audio file in `path` (a directory, sorted by name) or
// the single file `path`, on the receiver named `receiver` (mDNS name or IP).
// Replaces whatever is playing.
void player_play(const char *receiver, const char *path);
void player_stop();
void player_pause();  // toggles pause/resume
void player_next();
void player_prev();
void player_set_volume(int pct);

PlayerStatus player_status();
const char *player_state_name(PlayerState s);
