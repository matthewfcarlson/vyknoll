/* ALAC (Apple Lossless) encoder for 16-bit stereo packets.
 *
 * Apple's open-source encoder (third_party/alac) in its "fast" mode: no
 * search, a fixed order-8 adaptive predictor per channel, adaptive Golomb
 * coding. One addition: each packet picks plain L/R or mid/side coding from
 * a cheap estimate (see alac_enc.c); the decoder reads the choice from the
 * frame header. A packet that would not come out smaller than the raw
 * samples is written as an uncompressed ("escape") frame instead, so the
 * output is never larger than alac_enc_escape_bytes().
 *
 * Each frame carries its own predictor coefficients, so frames decode on
 * their own: a lost packet or a receiver that joins late costs nothing.
 *
 * Not thread safe: one encoder per thread. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct alac_enc alac_enc_t;

/* An encoder for packets of `frames` stereo frames (352 for AirPlay). Its
 * state and scratch are one allocation of alac_enc_memory() bytes, in
 * internal RAM on the ESP32 (about 7 KB for 352 frames). NULL if out of
 * memory. */
alac_enc_t *alac_enc_create(uint32_t frames);
void alac_enc_destroy(alac_enc_t *e);
size_t alac_enc_memory(const alac_enc_t *e);

/* Encodes n (1..frames) interleaved L R frames, native endian, into one
 * ALAC frame. A short packet (n < frames) carries its length. Returns the
 * frame's size in bytes and points *out at it (the encoder's buffer, valid
 * until the next call), or 0 if n is out of range. */
size_t alac_enc_encode(alac_enc_t *e, const int16_t *pcm, uint32_t n, const uint8_t **out);

/* Whether the last frame encoded was an escape (uncompressed) frame. */
int alac_enc_last_was_escape(const alac_enc_t *e);

/* Stereo coding: per packet from an estimate (the default), or always one
 * way (for comparisons). */
enum { ALAC_ENC_STEREO_AUTO = 0, ALAC_ENC_STEREO_LR = 1, ALAC_ENC_STEREO_MS = 2 };
void alac_enc_set_stereo(alac_enc_t *e, int mode);

/* Size of an uncompressed (escape) frame of `frames` full frames. */
size_t alac_enc_escape_bytes(uint32_t frames);

/* The ALACSpecificConfig ("magic cookie") a decoder needs: 24 bytes, big
 * endian. max_frame_bytes and avg_bitrate may be 0. Returns 24. */
size_t alac_enc_cookie(uint32_t frames, uint32_t sample_rate, uint32_t max_frame_bytes,
                       uint32_t avg_bitrate, uint8_t out[24]);

#ifdef __cplusplus
}
#endif
