#include "audio_file.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define DR_FLAC_NO_OGG
#include "dr_flac.h"
#include "dr_mp3.h"
#include "dr_wav.h"
#include "audio_meta.h"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
/* Decoder state is touched for every sample: keep it in internal RAM when
 * there is room. PSRAM is shared with the display's framebuffer scanout,
 * which makes it several times slower. */
/* Large blocks (tags with cover art) go to PSRAM: they are read once, and
 * internal RAM is needed by Wi-Fi. */
#define AD_INTERNAL_MAX (40 * 1024)
static void *ad_malloc(size_t n)
{
    void *p = n <= AD_INTERNAL_MAX ? heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) : NULL;
    return p ? p : heap_caps_malloc(n, MALLOC_CAP_8BIT);
}
static void *ad_realloc(void *p, size_t n)
{
    void *q = n <= AD_INTERNAL_MAX ? heap_caps_realloc(p, n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) : NULL;
    return q ? q : heap_caps_realloc(p, n, MALLOC_CAP_8BIT);
}
#define ad_free heap_caps_free
#else
#define ad_malloc malloc
#define ad_realloc realloc
#define ad_free free
#endif

static void *cb_malloc(size_t n, void *u) { (void)u; return ad_malloc(n); }
static void *cb_realloc(void *p, size_t n, void *u) { (void)u; return ad_realloc(p, n); }
static void cb_free(void *p, void *u) { (void)u; ad_free(p); }
static const drmp3_allocation_callbacks MP3_ALLOC = {NULL, cb_malloc, cb_realloc, cb_free};
static const drflac_allocation_callbacks FLAC_ALLOC = {NULL, cb_malloc, cb_realloc, cb_free};
static const drwav_allocation_callbacks WAV_ALLOC = {NULL, cb_malloc, cb_realloc, cb_free};

static void *ad_calloc(size_t n)
{
    void *p = ad_malloc(n);
    if (p) {
        memset(p, 0, n);
    }
    return p;
}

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

    audio_meta_t meta;

    /* Custom byte source (NULL for local files). */
    const audio_io_t *io;
    void *io_ctx;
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

/* dr_libs callbacks for audio_io_t sources. The libraries share the same
 * seek origin values (SET, CUR, END). */
static size_t io_read(void *u, void *buf, size_t n)
{
    audio_file_t *f = u;
    return f->io->read(f->io_ctx, buf, n);
}
static int io_seek_generic(void *u, int offset, int origin)
{
    audio_file_t *f = u;
    return f->io->seek(f->io_ctx, offset, origin) == 0;
}
static drflac_bool32 io_seek_flac(void *u, int off, drflac_seek_origin o) { return io_seek_generic(u, off, (int)o); }
static drwav_bool32 io_seek_wav(void *u, int off, drwav_seek_origin o) { return io_seek_generic(u, off, (int)o); }
static int io_tell_generic(void *u, int64_t *pos)
{
    audio_file_t *f = u;
    return f->io->tell && f->io->tell(f->io_ctx, pos) == 0;
}
static drflac_bool32 io_tell_flac(void *u, drflac_int64 *p) { int64_t v; int ok = io_tell_generic(u, &v); *p = v; return ok; }
static drwav_bool32 io_tell_wav(void *u, drwav_int64 *p) { int64_t v; int ok = io_tell_generic(u, &v); *p = v; return ok; }

static void on_meta_mp3(void *u, const drmp3_metadata *m)
{
    audio_file_t *f = u;
    if (m->type == DRMP3_METADATA_TYPE_ID3V2) {
        audio_meta_parse_id3v2(&f->meta, m->pRawData, m->rawDataSize);
    }
}

static void on_meta_flac(void *u, drflac_metadata *m)
{
    audio_file_t *f = u;
    if (m->type == DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT) {
        drflac_vorbis_comment_iterator it;
        drflac_init_vorbis_comment_iterator(&it, m->data.vorbis_comment.commentCount,
                                            m->data.vorbis_comment.pComments);
        drflac_uint32 len;
        const char *c;
        while ((c = drflac_next_vorbis_comment(&it, &len)) != NULL) {
            audio_meta_parse_vorbis_comment(&f->meta, c, len);
        }
    }
}

const audio_meta_t *audio_file_meta(const audio_file_t *f) { return &f->meta; }

static audio_file_t *finish_open(audio_file_t *f, int ok)
{
    if (ok) {
        switch (f->kind) {
        case KIND_MP3:
            f->rate = f->d.mp3.sampleRate;
            f->channels = f->d.mp3.channels;
            /* Counting MP3 frames needs a full scan; leave length unknown. */
            f->total_src_frames = 0;
            break;
        case KIND_FLAC:
            f->rate = f->d.flac->sampleRate;
            f->channels = f->d.flac->channels;
            f->total_src_frames = f->d.flac->totalPCMFrameCount;
            break;
        case KIND_WAV:
            f->rate = f->d.wav.sampleRate;
            f->channels = f->d.wav.channels;
            f->total_src_frames = f->d.wav.totalPCMFrameCount;
            break;
        }
    }
    if (!ok || f->rate == 0 || f->channels == 0) {
        if (ok) {
            audio_file_close(f);
        } else {
            if (f->io && f->io->close) {
                f->io->close(f->io_ctx);
            }
            ad_free(f);
        }
        return NULL;
    }
    f->src = ad_malloc(CHUNK_FRAMES * f->channels * sizeof(int16_t));
    if (!f->src) {
        audio_file_close(f);
        return NULL;
    }
    f->step = ((uint64_t)f->rate << 32) / AUDIO_FILE_OUT_RATE;
    return f;
}

static int kind_from_name(const char *name, kind_t *kind)
{
    const char *e = ext_of(name);
    if (strcasecmp(e, "mp3") == 0) {
        *kind = KIND_MP3;
    } else if (strcasecmp(e, "flac") == 0) {
        *kind = KIND_FLAC;
    } else if (strcasecmp(e, "wav") == 0) {
        *kind = KIND_WAV;
    } else {
        return 0;
    }
    return 1;
}

audio_file_t *audio_file_open(const char *path)
{
    audio_file_t *f = ad_calloc(sizeof(*f));
    if (!f) {
        return NULL;
    }
    if (!kind_from_name(path, &f->kind)) {
        ad_free(f);
        return NULL;
    }
    int ok = 0;
    switch (f->kind) {
    case KIND_MP3:
        ok = drmp3_init_file_with_metadata(&f->d.mp3, path, on_meta_mp3, f, &MP3_ALLOC);
        break;
    case KIND_FLAC:
        f->d.flac = drflac_open_file_with_metadata(path, on_meta_flac, f, &FLAC_ALLOC);
        ok = f->d.flac != NULL;
        break;
    case KIND_WAV:
        ok = drwav_init_file(&f->d.wav, path, &WAV_ALLOC);
        break;
    }
    return finish_open(f, ok);
}

audio_file_t *audio_file_open_io(const audio_io_t *io, void *ctx, const char *name)
{
    audio_file_t *f = ad_calloc(sizeof(*f));
    if (!f || !kind_from_name(name, &f->kind)) {
        ad_free(f);
        if (io->close) {
            io->close(ctx);
        }
        return NULL;
    }
    f->io = io;
    f->io_ctx = ctx;
    int ok = 0;
    switch (f->kind) {
    case KIND_MP3:
        /* No seek or tell: these sources only read forward, and with a seek
         * callback dr_mp3 seeks back to the start of a file that has no
         * ID3v2 tag (which then fails to open). Without one it keeps the
         * bytes it looked at. */
        ok = drmp3_init(&f->d.mp3, io_read, NULL, NULL, on_meta_mp3, f, &MP3_ALLOC);
        break;
    case KIND_FLAC:
        f->d.flac = drflac_open_with_metadata(io_read, io_seek_flac, io_tell_flac, on_meta_flac, f, &FLAC_ALLOC);
        ok = f->d.flac != NULL;
        break;
    case KIND_WAV:
        ok = drwav_init(&f->d.wav, io_read, io_seek_wav, io_tell_wav, f, &WAV_ALLOC);
        break;
    }
    return finish_open(f, ok);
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
    if (f->io && f->io->close) {
        f->io->close(f->io_ctx);
    }
    ad_free(f->src);
    ad_free(f);
}
