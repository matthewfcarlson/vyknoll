#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* AirPlay 2 audio sender for HomePods (and other AirPlay 2 receivers that
 * allow transient pairing, i.e. "Allow Speaker & TV Access" lets everyone on
 * the network play).
 *
 * Protocol path (mirrors pyatv's RAOP-over-AirPlay-2 streaming):
 *   /pair-pin-start, transient /pair-setup M1-M4 (SRP-3072, PIN 3939)
 *   -> RTSP connection switches to HAP ChaCha20-Poly1305 framing
 *   -> SETUP (session, NTP timing) -> event channel
 *   -> SETUP (realtime stream type 0x60, 44.1 kHz 16-bit stereo PCM)
 *   -> RECORD/FLUSH -> encrypted RTP audio packets of 352 frames.
 *
 * Single threaded: every call services the timing, control and event sockets
 * while it waits, so call ap_sender_write steadily (it blocks to pace audio in
 * real time) or ap_sender_idle when there is no audio. */

#define AP_SENDER_SAMPLE_RATE 44100
#define AP_SENDER_FRAMES_PER_PACKET 352

typedef struct ap_sender ap_sender_t;

typedef struct {
    const char *name;      /* shown on the receiver, e.g. "Vyknoll" */
    const char *device_id; /* "AA:BB:CC:DD:EE:FF" style */
} ap_sender_config_t;

ap_sender_t *ap_sender_create(const ap_sender_config_t *config);
void ap_sender_destroy(ap_sender_t *s);

/* Pair, set up the session and start streaming state. 0 on success. */
int ap_sender_connect(ap_sender_t *s, const char *ip, uint16_t port);

/* Volume in AirPlay dB: -144 is mute, -30..0 is the usual range. */
int ap_sender_set_volume(ap_sender_t *s, float db);

/* Volume as 0..100 percent, mapped like pyatv. */
int ap_sender_set_volume_pct(ap_sender_t *s, float pct);

/* Now-playing text for the receiver (shown in Control Center, on a
 * HomePod's screen...). NULL or "" fields are left out. Applies from the
 * next frame written. */
int ap_sender_set_metadata(ap_sender_t *s, const char *title, const char *artist,
                           const char *album);

/* Track progress: elapsed and total length in frames, at the next frame
 * written. */
int ap_sender_set_progress(ap_sender_t *s, uint64_t elapsed_frames, uint64_t total_frames);

/* Interleaved 16-bit stereo PCM at 44.1 kHz. Blocks to pace in real time.
 * 0 on success, <0 if the session failed. */
int ap_sender_write(ap_sender_t *s, const int16_t *pcm, size_t frames);

/* Sends silence until everything written so far has played out
 * (about the receiver latency), keeping the session alive. */
int ap_sender_drain(ap_sender_t *s);

/* Drops audio already sent but not yet played and restarts the stream clock
 * (RTSP FLUSH). Use when skipping tracks or resuming after a pause; any
 * partly filled packet is discarded. */
int ap_sender_flush(ap_sender_t *s);

/* Service sockets for up to ms milliseconds without sending audio. */
int ap_sender_idle(ap_sender_t *s, int ms);

/* TEARDOWN and close everything. Safe to call more than once. */
void ap_sender_disconnect(ap_sender_t *s);

#ifdef __cplusplus
}
#endif
