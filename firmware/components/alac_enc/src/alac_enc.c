/* 16-bit stereo ALAC encoder: a C port of ALACEncoder::EncodeStereoFast and
 * EncodeStereoEscape plus the frame wrapper from ALACEncoder::Encode
 * (Apple's ALACEncoder.cpp, Apache 2.0, see third_party/alac/README.md),
 * trimmed to 16-bit stereo. The predictor, the entropy coder and the
 * stereo matrixing are Apple's code as vendored.
 *
 * This file is Apache 2.0 like its source (Copyright (c) 2011 Apple Inc.
 * for the ported parts). Changes from Apple's fast mode:
 *  - mid/side or L/R per packet, from an estimate (stereo_mixres below);
 *    Apple's fast mode always codes L and R (Apple's full search tries
 *    several mixes and predictor orders, about twice the time);
 *  - one predictor buffer shared by both channels (the first channel's
 *    residuals are coded before the second is predicted);
 *  - no shift buffer and no search work buffer (unused for 16 bits). */
#include "alac_enc.h"

#include <stdlib.h>
#include <string.h>

#include "ALACBitUtilities.h"
#include "aglib.h"
#include "dplib.h"
#include "matrixlib.h"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

#define NUM_COEFS 8      /* kDefaultNumUV: predictor order in fast mode */
#define MAX_COEFS 16     /* kALACMaxCoefs */
#define MIX_BITS 2       /* kDefaultMixBits */
#define PB_FACTOR 4
#define CHAN_BITS 17     /* 16 bits + 1 for the matrixed channel pair */

struct alac_enc {
    uint32_t frames;
    size_t memory;
    int last_escape;
    int stereo; /* ALAC_ENC_STEREO_* */
    /* Predictor coefficients, adapted from packet to packet (Apple: keeping
     * them across blocks compresses better). Each frame sends its own. */
    int16_t coefs_u[MAX_COEFS];
    int16_t coefs_v[MAX_COEFS];
    int32_t *mix_u, *mix_v, *pred;
    uint8_t *out;
    uint32_t out_cap;
};

size_t alac_enc_escape_bytes(uint32_t frames)
{
    /* 7-bit element tag, 16-bit header, the samples, 3-bit END, a byte. */
    return (7 + 16 + (size_t)frames * 32 + 3 + 7) / 8;
}

alac_enc_t *alac_enc_create(uint32_t frames)
{
    if (frames == 0 || frames > 16384) {
        return NULL;
    }
    /* The compressed frame is written before it is known to be smaller than
     * an escape frame: room for the worst case (an escape code of 9 + 17
     * bits for every sample, within 32), plus the bit writer touching up to
     * 5 bytes past its position. */
    uint32_t out_cap = frames * 2 * 4 + 64;
    size_t bufs = (size_t)frames * sizeof(int32_t) * 3;
    size_t total = sizeof(alac_enc_t) + bufs + out_cap;
#ifdef ESP_PLATFORM
    /* Touched for every sample: PSRAM would compete with the display. */
    uint8_t *mem = heap_caps_calloc(1, total, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    uint8_t *mem = calloc(1, total);
#endif
    if (!mem) {
        return NULL;
    }
    alac_enc_t *e = (alac_enc_t *)mem;
    e->frames = frames;
    e->memory = total;
    e->mix_u = (int32_t *)(mem + sizeof(alac_enc_t));
    e->mix_v = e->mix_u + frames;
    e->pred = e->mix_v + frames;
    e->out = (uint8_t *)(e->pred + frames);
    e->out_cap = out_cap;
    init_coefs(e->coefs_u, DENSHIFT_DEFAULT, MAX_COEFS);
    init_coefs(e->coefs_v, DENSHIFT_DEFAULT, MAX_COEFS);
    return e;
}

void alac_enc_destroy(alac_enc_t *e)
{
    free(e); /* heap_caps_calloc memory is freed with free() too */
}

size_t alac_enc_memory(const alac_enc_t *e) { return e ? e->memory : 0; }

int alac_enc_last_was_escape(const alac_enc_t *e) { return e->last_escape; }

void alac_enc_set_stereo(alac_enc_t *e, int mode) { e->stereo = mode; }

/* L/R (mixres 0) or mid/side (mixres 2: u = (L + R) / 2, v = L - R). The
 * predictor removes most of what the two have in common, so compare the
 * second differences, which is roughly what an adaptive predictor leaves:
 * a sum of absolute values for L + R against M + S. About 1% of the
 * encode's time. */
static int32_t stereo_mixres(const int16_t *pcm, uint32_t n)
{
    if (n < 3) {
        return 0;
    }
    uint32_t lr = 0, ms = 0;
    int32_t l1 = pcm[2], r1 = pcm[3], l2 = pcm[0], r2 = pcm[1];
    for (uint32_t i = 2; i < n; i++) {
        int32_t l = pcm[2 * i], r = pcm[2 * i + 1];
        int32_t dl = l - 2 * l1 + l2, dr = r - 2 * r1 + r2;
        int32_t dm = (dl + dr) >> 1, ds = dl - dr;
        lr += (uint32_t)abs(dl) + (uint32_t)abs(dr);
        ms += (uint32_t)abs(dm) + (uint32_t)abs(ds);
        l2 = l1;
        r2 = r1;
        l1 = l;
        r1 = r;
    }
    return ms < lr ? 2 : 0;
}

/* Apple's set_ag_params, which lives in ag_dec.c (not vendored). */
static void ag_params(AGParamRecPtr params, uint32_t m, uint32_t p, uint32_t k, uint32_t f,
                      uint32_t s, uint32_t maxrun)
{
    params->mb = params->mb0 = m;
    params->pb = p;
    params->kb = k;
    params->wb = (1u << params->kb) - 1;
    params->qb = QB - params->pb;
    params->fw = f;
    params->sw = s;
    params->maxrun = maxrun;
}

static void write_escape(BitBuffer *b, const int16_t *pcm, uint32_t n, int partial)
{
    BitBufferWrite(b, 0, 12);
    BitBufferWrite(b, (uint32_t)(partial << 3) | 1, 4); /* LSB 1: not compressed */
    if (partial) {
        BitBufferWrite(b, n, 32);
    }
    for (uint32_t i = 0; i < n * 2; i++) {
        BitBufferWrite(b, (uint16_t)pcm[i], 16);
    }
}

size_t alac_enc_encode(alac_enc_t *e, const int16_t *pcm, uint32_t n, const uint8_t **out)
{
    if (!e || !pcm || n == 0 || n > e->frames) {
        return 0;
    }
    int partial = n != e->frames;
    BitBuffer b;
    BitBufferInit(&b, e->out, e->out_cap);
    BitBufferWrite(&b, ID_CPE, 3); /* a channel pair, element instance 0 */
    BitBufferWrite(&b, 0, 4);
    BitBuffer start = b;

    int32_t mixres = e->stereo == ALAC_ENC_STEREO_LR   ? 0
                     : e->stereo == ALAC_ENC_STEREO_MS ? 2
                                                       : stereo_mixres(pcm, n);
    mix16((int16_t *)pcm, 2, e->mix_u, e->mix_v, (int32_t)n, MIX_BITS, mixres);

    /* Header: 12 unused bits, partialFrame, bytesShifted 0, not escaped. */
    BitBufferWrite(&b, 0, 12);
    BitBufferWrite(&b, (uint32_t)(partial << 3), 4);
    if (partial) {
        BitBufferWrite(&b, n, 32);
    }
    BitBufferWrite(&b, MIX_BITS, 8);
    BitBufferWrite(&b, (uint32_t)mixres, 8);
    /* Per channel: mode 0 and the shift, pbFactor and the order, coefs. */
    BitBufferWrite(&b, DENSHIFT_DEFAULT, 8);
    BitBufferWrite(&b, (PB_FACTOR << 5) | NUM_COEFS, 8);
    for (int i = 0; i < NUM_COEFS; i++) {
        BitBufferWrite(&b, (uint16_t)e->coefs_u[i], 16);
    }
    BitBufferWrite(&b, DENSHIFT_DEFAULT, 8);
    BitBufferWrite(&b, (PB_FACTOR << 5) | NUM_COEFS, 8);
    for (int i = 0; i < NUM_COEFS; i++) {
        BitBufferWrite(&b, (uint16_t)e->coefs_v[i], 16);
    }

    AGParamRec ag;
    uint32_t bits1 = 0, bits2 = 0;
    int32_t status;
    pc_block(e->mix_u, e->pred, (int32_t)n, e->coefs_u, NUM_COEFS, CHAN_BITS, DENSHIFT_DEFAULT);
    ag_params(&ag, MB0, (PB_FACTOR * PB0) / 4, KB0, n, n, MAX_RUN_DEFAULT);
    status = dyn_comp(&ag, e->pred, &b, (int32_t)n, CHAN_BITS, &bits1);
    if (status == ALAC_noErr) {
        pc_block(e->mix_v, e->pred, (int32_t)n, e->coefs_v, NUM_COEFS, CHAN_BITS,
                 DENSHIFT_DEFAULT);
        ag_params(&ag, MB0, (PB_FACTOR * PB0) / 4, KB0, n, n, MAX_RUN_DEFAULT);
        status = dyn_comp(&ag, e->pred, &b, (int32_t)n, CHAN_BITS, &bits2);
    }

    /* The escape frame's size after the element tag: header and samples. */
    uint32_t escape_bits = n * 32 + (partial ? 32 : 0) + 16;
    uint32_t bits = BitBufferGetPosition(&b) - BitBufferGetPosition(&start);
    e->last_escape = status != ALAC_noErr || bits >= escape_bits;
    if (e->last_escape) {
        b = start;
        write_escape(&b, pcm, n, partial);
    }
    BitBufferWrite(&b, ID_END, 3);
    BitBufferByteAlign(&b, 1);
    *out = e->out;
    return BitBufferGetPosition(&b) / 8;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

size_t alac_enc_cookie(uint32_t frames, uint32_t sample_rate, uint32_t max_frame_bytes,
                       uint32_t avg_bitrate, uint8_t out[24])
{
    put32(out, frames);  /* frameLength */
    out[4] = 0;          /* compatibleVersion */
    out[5] = 16;         /* bitDepth */
    out[6] = PB0;        /* pb */
    out[7] = MB0;        /* mb */
    out[8] = KB0;        /* kb */
    out[9] = 2;          /* numChannels */
    out[10] = 0;         /* maxRun (255) */
    out[11] = MAX_RUN_DEFAULT;
    put32(out + 12, max_frame_bytes);
    put32(out + 16, avg_bitrate);
    put32(out + 20, sample_rate);
    return 24;
}
