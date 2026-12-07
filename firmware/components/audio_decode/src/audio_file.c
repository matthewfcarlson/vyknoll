#include "audio_file.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define DR_FLAC_NO_OGG
#include "dr_flac.h"
#include "dr_mp3.h"
#include "dr_wav.h"

typedef enum { KIND_MP3, KIND_FLAC, KIND_WAV } kind_t;

/* Source frames decoded per refill. */
#define CHUNK_FRAMES 1152

struct audio_file {
    kind_t kind;
    union {
        drmp3 mp3;
        drflac *flac;
        drwav wav;
    } d;
    uint32_t rate;
    uint32_t channels;
    uint64_t total_src_frames;

    /* Decoded source frames, interleaved with `channels` channels. */
    int16_t *src;
    size_t src_len; /* frames in src */
    size_t src_pos; /* next frame to use */
    int eof;

    /* Linear resampler state: position between prev and cur in 1/2^32. */
    uint64_t step; /* source frames per output frame, 32.32 fixed point */
    uint64_t frac;
    int16_t prev[2];
    int16_t cur[2];
    int primed;
};

static const char *ext_of(const char *path)
{
    const char *dot = strrchr(path, '.');
    return dot ? dot + 1 : "";
}

int audio_file_is_supported(const char *path)
{
    const char *e = ext_of(path);
    return strcasecmp(e, "mp3") == 0 || strcasecmp(e, "flac") == 0 || strcasecmp(e, "wav") == 0;
}

static size_t decode(audio_file_t *f, int16_t *dst, size_t frames)
{
    switch (f->kind) {
    case KIND_MP3:
        return (size_t)drmp3_read_pcm_frames_s16(&f->d.mp3, frames, dst);
    case KIND_FLAC:
        return (size_t)drflac_read_pcm_frames_s16(f->d.flac, frames, dst);
    case KIND_WAV:
        return (size_t)drwav_read_pcm_frames_s16(&f->d.wav, frames, dst);
    }
    return 0;
}

audio_file_t *audio_file_open(const char *path)
{
    audio_file_t *f = calloc(1, sizeof(*f));
    if (!f) {
        return NULL;
    }
    const char *e = ext_of(path);
    int ok = 0;
    if (strcasecmp(e, "mp3") == 0) {
        f->kind = KIND_MP3;
        ok = drmp3_init_file(&f->d.mp3, path, NULL);
        if (ok) {
            f->rate = f->d.mp3.sampleRate;
            f->channels = f->d.mp3.channels;
            /* Counting MP3 frames needs a full scan; leave length unknown. */
            f->total_src_frames = 0;
        }
    } else if (strcasecmp(e, "flac") == 0) {
        f->kind = KIND_FLAC;
        f->d.flac = drflac_open_file(path, NULL);
        ok = f->d.flac != NULL;
        if (ok) {
            f->rate = f->d.flac->sampleRate;
            f->channels = f->d.flac->channels;
            f->total_src_frames = f->d.flac->totalPCMFrameCount;
        }
    } else if (strcasecmp(e, "wav") == 0) {
        f->kind = KIND_WAV;
        ok = drwav_init_file(&f->d.wav, path, NULL);
        if (ok) {
            f->rate = f->d.wav.sampleRate;
            f->channels = f->d.wav.channels;
            f->total_src_frames = f->d.wav.totalPCMFrameCount;
        }
    }
    if (!ok || f->rate == 0 || f->channels == 0) {
        if (ok) {
            audio_file_close(f);
        } else {
            free(f);
        }
        return NULL;
    }
    f->src = malloc(CHUNK_FRAMES * f->channels * sizeof(int16_t));
    if (!f->src) {
        audio_file_close(f);
        return NULL;
    }
    f->step = ((uint64_t)f->rate << 32) / AUDIO_FILE_OUT_RATE;
    return f;
}

/* Next source frame as stereo; returns 0 at end. */
static int next_src(audio_file_t *f, int16_t out[2])
{
    if (f->src_pos >= f->src_len) {
        if (f->eof) {
            return 0;
        }
        f->src_len = decode(f, f->src, CHUNK_FRAMES);
        f->src_pos = 0;
        if (f->src_len == 0) {
            f->eof = 1;
            return 0;
        }
    }
    const int16_t *p = f->src + f->src_pos * f->channels;
    out[0] = p[0];
    out[1] = f->channels > 1 ? p[1] : p[0];
    f->src_pos++;
    return 1;
}

size_t audio_file_read(audio_file_t *f, int16_t *out, size_t frames)
{
    size_t n = 0;

    if (f->rate == AUDIO_FILE_OUT_RATE) {
        while (n < frames && next_src(f, out + 2 * n)) {
            n++;
        }
        return n;
    }

    if (!f->primed) {
        if (!next_src(f, f->prev) || !next_src(f, f->cur)) {
            return 0;
        }
        f->primed = 1;
        f->frac = 0;
    }
    while (n < frames) {
        /* Advance whole source frames. */
        while (f->frac >= (1ULL << 32)) {
            f->prev[0] = f->cur[0];
            f->prev[1] = f->cur[1];
            if (!next_src(f, f->cur)) {
                return n;
            }
            f->frac -= 1ULL << 32;
        }
        int64_t t = (int64_t)(f->frac >> 16); /* 0..65535 */
        for (int c = 0; c < 2; c++) {
            int64_t v = f->prev[c] + (((int64_t)(f->cur[c] - f->prev[c]) * t) >> 16);
            out[2 * n + c] = (int16_t)v;
        }
        n++;
        f->frac += f->step;
    }
    return n;
}

uint32_t audio_file_source_rate(const audio_file_t *f) { return f->rate; }
uint32_t audio_file_source_channels(const audio_file_t *f) { return f->channels; }

uint64_t audio_file_length_frames(const audio_file_t *f)
{
    if (f->total_src_frames == 0) {
        return 0;
    }
    return f->total_src_frames * AUDIO_FILE_OUT_RATE / f->rate;
}

void audio_file_close(audio_file_t *f)
{
    if (!f) {
        return;
    }
    switch (f->kind) {
    case KIND_MP3:
        drmp3_uninit(&f->d.mp3);
        break;
    case KIND_FLAC:
        drflac_close(f->d.flac);
        break;
    case KIND_WAV:
        drwav_uninit(&f->d.wav);
        break;
    }
    free(f->src);
    free(f);
}
