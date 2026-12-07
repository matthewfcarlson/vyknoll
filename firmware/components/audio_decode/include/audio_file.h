#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Decodes MP3, FLAC and WAV files (picked by extension) to interleaved 16-bit
 * stereo PCM at 44.1 kHz, the format the AirPlay sender streams. Mono is
 * duplicated to both channels, more than two channels keep the first two,
 * and other sample rates are converted with a linear resampler. */

#define AUDIO_FILE_OUT_RATE 44100

typedef struct audio_file audio_file_t;

audio_file_t *audio_file_open(const char *path);

/* A byte source other than a local file, e.g. an HTTP stream. Origins for
 * seek: 0 = start, 1 = current, 2 = end. A forward-only source may fail
 * backward seeks: opening and decoding front to back only needs forward
 * ones. Return 0 from seek/tell on success. */
typedef struct {
    size_t (*read)(void *ctx, void *buf, size_t len);
    int (*seek)(void *ctx, int64_t offset, int origin);
    int (*tell)(void *ctx, int64_t *pos);
    void (*close)(void *ctx); /* called by audio_file_close; may be NULL */
} audio_io_t;

/* name is only used for its extension (format). On failure io->close is
 * called. */
audio_file_t *audio_file_open_io(const audio_io_t *io, void *ctx, const char *name);

/* Tags read when the file was opened (ID3v2 for MP3, Vorbis comments for
 * FLAC), UTF-8. Empty strings when absent. */
typedef struct {
    char title[128];
    char artist[96];
    char album[128];
} audio_meta_t;
const audio_meta_t *audio_file_meta(const audio_file_t *f);

/* Reads up to frames stereo frames into out (2 * frames samples). Returns
 * the number read; 0 at the end of the file or on error. */
size_t audio_file_read(audio_file_t *f, int16_t *out, size_t frames);

/* Source properties, for logging and progress. */
uint32_t audio_file_source_rate(const audio_file_t *f);
uint32_t audio_file_source_channels(const audio_file_t *f);
/* Length in output (44.1 kHz) frames, or 0 if unknown. */
uint64_t audio_file_length_frames(const audio_file_t *f);

void audio_file_close(audio_file_t *f);

/* True if the extension is one this module can decode. */
int audio_file_is_supported(const char *path);

#ifdef __cplusplus
}
#endif
