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
    // Connecting with loading set: the track list is being fetched; this is
    // what was asked for (an album or playlist title), or "" if unknown.
    char pending_title[128];
};

void player_start();

// Plays every supported audio file in `path` (a directory, sorted by name) or
// the single file `path` on `receivers`: one name (mDNS name or IP) or
// several separated by commas, which play in sync. Replaces whatever is
// playing.
// title: what to show while the track list loads (the UI knows it when a
// row is tapped; a tag does not), or nullptr.
void player_play(const char *receivers, const char *path, const char *title = nullptr);

// True while a play starts (Connecting) or audio streams: background work
// (prefill, SD retries) waits.
bool player_busy();

// Changes the rooms (same format). While music plays, new rooms join in
// sync and removed ones stop; otherwise it applies to the next play.
void player_set_rooms(const char *receivers);
void player_stop();
void player_pause();  // toggles pause/resume
void player_next();
void player_prev();
void player_set_volume(int pct);

// Whether rooms get ALAC (lossless, about a third fewer bytes on air) instead
// of PCM. Starts as menuconfig's VYKNOLL_ALAC (off by default); a change
// applies to rooms connected afterwards.
void player_set_alac(bool on);
bool player_alac();

// How far ahead of playback audio is sent, in ms (500-10000). Starts as
// menuconfig's VYKNOLL_LEAD_MS; a change applies from the next play (kept
// sessions reconnect). Longer rides out longer Wi-Fi stalls; start, skip
// and pause each take one lead before sound.
void player_set_lead_ms(int ms);
int player_lead_ms();

PlayerStatus player_status();
const char *player_state_name(PlayerState s);
