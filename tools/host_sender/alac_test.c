/* ALAC encoder test tool (host only).
 *
 *   alac_test encode <in.raw> <out.caf> [auto|lr|ms]
 *       Encodes s16le stereo 44.1 kHz in 352-frame packets, as the sender
 *       does, into a CAF file that ffmpeg or afconvert can decode. The last
 *       packet is padded with silence (the CAF packet table marks the
 *       padding). Prints the size against PCM, escape frames and the
 *       encoder's time per packet. alac_roundtrip.sh checks that ffmpeg
 *       decodes the file back to the input bit for bit.
 *   alac_test check
 *       Size and range checks that need no decoder: silence, full-scale
 *       noise and extreme values never come out larger than an escape
 *       frame, and bad arguments are refused. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "alac_enc.h"

#define FRAMES 352
#define PCM_BYTES (FRAMES * 4)
#define RATE 44100

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* ------------------------------------------------------------ CAF */

typedef struct {
    uint8_t *p;
    size_t len, cap;
} buf_t;

static void put(buf_t *b, const void *d, size_t n)
{
    if (b->len + n > b->cap) {
        b->cap = (b->len + n) * 2;
        b->p = realloc(b->p, b->cap);
        if (!b->p) {
            exit(2);
        }
    }
    memcpy(b->p + b->len, d, n);
    b->len += n;
}

static void put_be(buf_t *b, uint64_t v, int bytes)
{
    uint8_t t[8];
    for (int i = 0; i < bytes; i++) {
        t[i] = (uint8_t)(v >> (8 * (bytes - 1 - i)));
    }
    put(b, t, (size_t)bytes);
}

static void put_vlq(buf_t *b, uint32_t v)
{
    uint8_t t[5];
    int n = 0;
    do {
        t[n++] = v & 0x7F;
        v >>= 7;
    } while (v);
    for (int i = n - 1; i >= 0; i--) {
        uint8_t c = (uint8_t)(t[i] | (i ? 0x80 : 0));
        put(b, &c, 1);
    }
}

static void chunk(buf_t *f, const char *type, const buf_t *body)
{
    put(f, type, 4);
    put_be(f, body->len, 8);
    put(f, body->p, body->len);
}

static int write_caf(const char *path, const buf_t *data, const buf_t *sizes, uint64_t packets,
                     uint64_t frames, uint32_t max_bytes)
{
    buf_t f = {0}, c = {0};
    put(&f, "caff", 4);
    put_be(&f, 1, 2); /* version */
    put_be(&f, 0, 2); /* flags */

    double rate = RATE;
    uint64_t rate_bits;
    memcpy(&rate_bits, &rate, 8);
    put_be(&c, rate_bits, 8);
    put(&c, "alac", 4);
    put_be(&c, 1, 4);      /* kAppleLosslessFormatFlag_16BitSourceData */
    put_be(&c, 0, 4);      /* bytes per packet: variable */
    put_be(&c, FRAMES, 4); /* frames per packet */
    put_be(&c, 2, 4);      /* channels */
    put_be(&c, 0, 4);      /* bits per channel */
    chunk(&f, "desc", &c);

    c.len = 0;
    uint8_t cookie[24];
    alac_enc_cookie(FRAMES, RATE, max_bytes, 0, cookie);
    put(&c, cookie, sizeof(cookie));
    chunk(&f, "kuki", &c);

    c.len = 0;
    put_be(&c, packets, 8);
    put_be(&c, frames, 8);                   /* valid frames */
    put_be(&c, 0, 4);                        /* priming */
    put_be(&c, packets * FRAMES - frames, 4); /* remainder (padding) */
    put(&c, sizes->p, sizes->len);
    chunk(&f, "pakt", &c);

    c.len = 0;
    put_be(&c, 0, 4); /* edit count */
    put(&c, data->p, data->len);
    chunk(&f, "data", &c);

    FILE *o = fopen(path, "wb");
    int ok = o && fwrite(f.p, 1, f.len, o) == f.len;
    if (o) {
        fclose(o);
    }
    free(f.p);
    free(c.p);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------ encode */

static int encode(const char *in, const char *out, const char *mode)
{
    FILE *fi = fopen(in, "rb");
    if (!fi) {
        fprintf(stderr, "cannot open %s\n", in);
        return 1;
    }
    fseek(fi, 0, SEEK_END);
    long size = ftell(fi);
    fseek(fi, 0, SEEK_SET);
    uint64_t frames = (uint64_t)size / 4;
    uint64_t packets = (frames + FRAMES - 1) / FRAMES;
    int16_t *pcm = calloc(packets * FRAMES * 2 + 1, sizeof(int16_t));
    if (!pcm || fread(pcm, 4, frames, fi) != frames) {
        fprintf(stderr, "read failed\n");
        return 1;
    }
    fclose(fi);

    alac_enc_t *e = alac_enc_create(FRAMES);
    if (!e) {
        return 1;
    }
    int stereo = !mode || strcmp(mode, "auto") == 0 ? ALAC_ENC_STEREO_AUTO
                 : strcmp(mode, "lr") == 0           ? ALAC_ENC_STEREO_LR
                                                     : ALAC_ENC_STEREO_MS;
    alac_enc_set_stereo(e, stereo);
    buf_t data = {0}, sizes = {0};
    uint64_t escapes = 0;
    uint32_t max_bytes = 0, min_bytes = UINT32_MAX;
    for (uint64_t p = 0; p < packets; p++) {
        const uint8_t *frame;
        size_t n = alac_enc_encode(e, pcm + p * FRAMES * 2, FRAMES, &frame);
        if (n == 0 || n > alac_enc_escape_bytes(FRAMES)) {
            fprintf(stderr, "packet %llu: %zu bytes\n", (unsigned long long)p, n);
            return 1;
        }
        escapes += alac_enc_last_was_escape(e);
        max_bytes = n > max_bytes ? (uint32_t)n : max_bytes;
        min_bytes = n < min_bytes ? (uint32_t)n : min_bytes;
        put(&data, frame, n);
        put_vlq(&sizes, (uint32_t)n);
    }
    if (write_caf(out, &data, &sizes, packets, frames, max_bytes) != 0) {
        fprintf(stderr, "cannot write %s\n", out);
        return 1;
    }

    /* Timing that holds up on a busy machine: the file in blocks of 50
     * packets, each timed 7 times, keeping the fastest (other jobs only
     * ever add time), summed over the file. */
    int64_t best = 0;
    for (uint64_t b = 0; b < packets; b += 50) {
        uint64_t end = b + 50 < packets ? b + 50 : packets;
        int64_t fastest = INT64_MAX;
        for (int rep = 0; rep < 7; rep++) {
            int64_t t0 = now_ns();
            for (uint64_t p = b; p < end; p++) {
                const uint8_t *frame;
                alac_enc_encode(e, pcm + p * FRAMES * 2, FRAMES, &frame);
            }
            int64_t t = now_ns() - t0;
            fastest = t < fastest ? t : fastest;
        }
        best += fastest;
    }
    printf("%s: %llu packets, %.1f%% of PCM (%.0f bytes/packet avg, %u..%u), %llu escapes, "
           "%.2f us/packet, encoder memory %zu bytes\n",
           mode ? mode : "auto", (unsigned long long)packets,
           100.0 * (double)data.len / (double)(packets * PCM_BYTES),
           (double)data.len / (double)packets, min_bytes, max_bytes,
           (unsigned long long)escapes, (double)best / 1000.0 / (double)packets,
           alac_enc_memory(e));
    alac_enc_destroy(e);
    free(pcm);
    free(data.p);
    free(sizes.p);
    return 0;
}

/* ------------------------------------------------------------ check */

static int s_failures;
#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                            \
            printf(__VA_ARGS__);                                                                   \
            s_failures++;                                                                          \
        }                                                                                          \
    } while (0)

static uint32_t rng = 12345;
static int16_t rnd16(void)
{
    rng = rng * 1664525u + 1013904223u;
    return (int16_t)(rng >> 16);
}

static int check(void)
{
    alac_enc_t *e = alac_enc_create(FRAMES);
    CHECK(e != NULL, "create\n");
    if (!e) {
        return 1;
    }
    size_t esc = alac_enc_escape_bytes(FRAMES);
    CHECK(esc == 1412, "escape frame %zu bytes\n", esc);
    int16_t pcm[FRAMES * 2];
    const uint8_t *out;
    size_t n;

    memset(pcm, 0, sizeof(pcm));
    n = alac_enc_encode(e, pcm, FRAMES, &out);
    CHECK(n > 0 && n < 64 && !alac_enc_last_was_escape(e), "silence: %zu bytes\n", n);

    for (int round = 0; round < 200; round++) {
        for (int i = 0; i < FRAMES * 2; i++) {
            pcm[i] = rnd16();
        }
        n = alac_enc_encode(e, pcm, FRAMES, &out);
        CHECK(n == esc && alac_enc_last_was_escape(e), "noise: %zu bytes\n", n);
    }
    /* Alternating extremes: the largest residuals the predictor can see. */
    for (int i = 0; i < FRAMES * 2; i++) {
        pcm[i] = (i / 2) & 1 ? 32767 : -32768;
    }
    n = alac_enc_encode(e, pcm, FRAMES, &out);
    CHECK(n > 0 && n <= esc, "extremes: %zu bytes\n", n);
    for (int i = 0; i < FRAMES * 2; i++) {
        pcm[i] = i & 1 ? 32767 : -32768; /* L and R opposite, full scale */
    }
    n = alac_enc_encode(e, pcm, FRAMES, &out);
    CHECK(n > 0 && n <= esc, "opposite: %zu bytes\n", n);

    CHECK(alac_enc_encode(e, pcm, 0, &out) == 0, "0 frames accepted\n");
    CHECK(alac_enc_encode(e, pcm, FRAMES + 1, &out) == 0, "too many frames accepted\n");
    n = alac_enc_encode(e, pcm, 100, &out);
    CHECK(n > 0 && n <= alac_enc_escape_bytes(100) + 4, "short packet %zu bytes\n", n);
    printf("encoder memory: %zu bytes for %d frames\n", alac_enc_memory(e), FRAMES);
    alac_enc_destroy(e);
    printf(s_failures ? "%d FAILED\n" : "all passed\n", s_failures);
    return s_failures ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc >= 4 && strcmp(argv[1], "encode") == 0) {
        return encode(argv[2], argv[3], argc > 4 ? argv[4] : NULL);
    }
    if (argc == 2 && strcmp(argv[1], "check") == 0) {
        return check();
    }
    fprintf(stderr, "usage: %s encode <in.raw> <out.caf> [auto|lr|ms] | check\n", argv[0]);
    return 2;
}
