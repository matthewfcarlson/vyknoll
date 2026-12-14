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
 *   -> SETUP (realtime stream type 0x60, 44.1 kHz 16-bit stereo PCM or ALAC)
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
    /* Send ALAC (ct 2, audioFormat 0x40000, as OwnTone does) instead of PCM:
     * about a third fewer bytes on air with music. Each packet is encoded
     * once for the whole group (components/alac_enc; about 7 KB of internal
     * RAM, allocated on first use) and falls back to an uncompressed ALAC
     * frame when compression would not save bytes. 0: PCM. */
    int alac;
    /* How far ahead of playback audio is sent, in ms (0: AP_SENDER_LEAD_MS,
     * 2500). A longer lead rides out longer Wi-Fi stalls, but start, skip
     * and pause all wait one lead before sound. The resend backlog and the
     * transmit queue grow with it: every second beyond 2.5 s adds a second
     * of queue, and the backlog covers the lead (~1.45 KB per packet, 125
     * packets/s: ~180 KB per second of lead, plus 90 KB, per receiver). A group plays
     * at its first member's lead. */
    int lead_ms;
    /* latencyMin / latencyMax in the stream SETUP, in frames (0: 11025 and
     * 88200, as pyatv sends). */
    int latency_min;
    int latency_max;
} ap_sender_config_t;

#define AP_SENDER_LEAD_MS 2500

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

/* 1 while the session is up. */
int ap_sender_connected(const ap_sender_t *s);
/* The lead this session sends at, in ms. */
int ap_sender_lead_ms(const ap_sender_t *s);
const char *ap_sender_remote_ip(const ap_sender_t *s);

/* Groups: several receivers playing one stream in sync. Each member is a
 * connected sender; NULL or disconnected entries are skipped. Members share
 * one timeline: a sample plays at the same moment on our NTP clock on every
 * receiver, and each receiver syncs to that clock on its own.
 *
 * A member whose session fails is disconnected and left out; the calls
 * return how many members are still connected (0 means none: stop).
 * The ap_sender_write/drain/idle calls above are groups of one. */

/* Starts every member on a fresh, common timeline (RTSP FLUSH on each). */
int ap_group_flush(ap_sender_t *const *ss, size_t n);

/* Adds a newly connected sender to a playing group: it takes the group's
 * timeline and continues from the next packet. Call between writes, with
 * joiner not yet in ss. 0 on success. */
int ap_group_join(ap_sender_t *const *ss, size_t n, ap_sender_t *joiner);

/* Same as the single-sender calls, for the whole group. */
int ap_group_write(ap_sender_t *const *ss, size_t n, const int16_t *pcm, size_t frames);
int ap_group_drain(ap_sender_t *const *ss, size_t n);
/* How many times the stream clock was skipped ahead because the caller fell
 * more than the receiver's buffer behind (each one is an audible gap). */
unsigned ap_sender_clock_skips(void);
/* Sends refused by a full Wi-Fi transmit queue, all sessions, since boot. */
uint32_t ap_sender_refused_total(void);
/* Test: every UDP send (all sessions) is refused as if the Wi-Fi driver's
 * queue were full, for ms from now (console "stall", ap_send AP_HOLD). */
void ap_sender_stall(int ms);
int ap_group_idle(ap_sender_t *const *ss, size_t n, int ms);
/* Measurement: the app calls this from the Wi-Fi driver's tx-done callback
 * with the UDP source port of each frame it finished sending (0 if not
 * UDP). The stats line then gives how long timing replies and syncs sat in
 * the driver, and how many audio packets were in it. Any task. */
void ap_sender_tx_done(uint16_t src_port);
/* The app stopped calling ap_sender_tx_done (its callback is gone). */
void ap_sender_tx_done_stop(void);
/* At most this many audio packets (all sessions) in the Wi-Fi driver at
 * once, the rest waiting in each member's queue; 0: no cap. Takes effect
 * only while ap_sender_tx_done is being called. */
void ap_sender_set_tx_cap(unsigned frames);

#ifdef __cplusplus
}
#endif
