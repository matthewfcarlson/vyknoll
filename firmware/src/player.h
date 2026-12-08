#pragma once

// Playback task: owns the AirPlay sessions and plays a list of files to one
// or more receivers in sync, track after track in a single continuous stream.

#include <cstddef>
#include <cstdint>

enum class PlayerState { Idle, Connecting, Playing, Paused, Error };

struct PlayerStatus {
    PlayerState state;
    char receiver[64]; // "OfficePod", or "OfficePod + 2" for a group
    char track[128];  // title tag, or the file name without extension
    char artist[96];
    char album[128];
    char art[96];    // Plex thumb path of the album's art, or ""
    int track_index; // 0-based
    int track_count;
    int volume;      // 0..100
    uint32_t position_ms;
    uint32_t duration_ms; // 0 if unknown (MP3 without a full scan)
    bool shuffled;        // a playlist, played in random order
    bool loading;         // opening a track (waiting for its download)
    char message[80];     // why the last play failed (state Error), else ""
};

void player_start();

// Plays every supported audio file in `path` (a directory, sorted by name) or
// the single file `path` on `receivers`: one name (mDNS name or IP) or
// several separated by commas, which play in sync. Replaces whatever is
// playing.
void player_play(const char *receivers, const char *path);

// Changes the rooms (same format). While music plays, new rooms join in
// sync and removed ones stop; otherwise it applies to the next play.
void player_set_rooms(const char *receivers);
void player_stop();
void player_pause();  // toggles pause/resume
void player_next();
void player_prev();
void player_set_volume(int pct);

PlayerStatus player_status();
const char *player_state_name(PlayerState s);
