#pragma once

// Track cache on the SD card (see documents/architecture.md).
//
// Every track is played from the card: one download task fetches an
// album's tracks into STORAGE_ROOT/vyknoll/cache in play order, and a
// reader task per open track feeds the decoder from the file through a
// PSRAM ring (absorbing card stalls). A track can start once its first
// START_BYTES are on the card; the download keeps ahead of playback.
//
// While audio is streaming the download is slowed down: on the board's
// Wi-Fi the download and the AirPlay stream share about 1 MB/s of air
// time, and a full-speed download made two-room playback break up.

#include <string>
#include <vector>

struct audio_file;

// Creates the cache directory and starts the download task. False if no
// card (callers then stream over HTTP as before).
bool cache_init();
bool cache_ready();

// The tracks of the album being played, in order; `from` is played first.
// Downloads follow this order (from, from+1, ..., then the earlier ones),
// at most CACHE_WANT_MAX of them (each costs a stat() on the card under the
// cache lock): for a longer list, call again as playback moves on.
constexpr int CACHE_WANT_MAX = 24;
void cache_want(const std::vector<std::string> &urls, int from);

// A decoder for url, read from the card. Waits (up to timeout_ms) until the
// track is complete or has a good head start. `urgent`: the player needs
// it now (move it to the front, interrupting another download); otherwise
// it is a prefetch and waits its turn. nullptr on failure or timeout.
audio_file *cache_open(const char *url, bool urgent, int timeout_ms);

// True if url could be opened right away (complete or a head start).
bool cache_has_head_start(const char *url);

// True while audio is streaming: downloads slow down unless the track
// being played needs the data.
void cache_set_streaming(bool streaming);
bool cache_streaming();

// Prefill: queues the tracks that are not on the card behind anything
// already queued. They download only while nothing is streaming, and
// cache_want() (an album being played) drops them. Returns how many.
int cache_prefill(const std::vector<std::string> &urls);
// True when nothing is queued or downloading.
bool cache_idle();
// True while less than LOW_WATER (80%) of the card is in use.
bool cache_room_for_prefill();

// For the player's stats line: the lowest fill of the playing track's read
// ring (KB, -1 if no reads) and the longest a read waited for data since the
// last call. Resets both.
void cache_take_read_stats(int *ring_min_kb, int *wait_max_ms);

// Test hooks (console "cache water"): eviction thresholds (percent of the
// card in use) and the space kept free before a download; and running the
// idle eviction now instead of within 10 minutes.
void cache_set_water(int high_pct, int low_pct, int reserve_mb);
void cache_housekeep_now();
void cache_print_water(void (*print)(const char *fmt, ...));

// Deletes one file from the cache directory (console "cache rm"), unless it
// belongs to the album being played, is queued or is open. 0 deleted,
// 1 kept (in use), -1 no such file or a bad name.
int cache_remove(const char *name);

// Cache key for url (also the file name).
std::string cache_key(const char *url);

// One line per known track: key, bytes on card, complete. For the console.
void cache_print(void (*print)(const char *fmt, ...));
