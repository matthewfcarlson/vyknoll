#pragma once

#include <stddef.h>
#include <stdint.h>

#include "audio_file.h"

/* Parses a whole ID3v2 tag (header included) into m. Fields already set are
 * overwritten by later frames. */
void audio_meta_parse_id3v2(audio_meta_t *m, const uint8_t *tag, size_t len);

/* Parses one "KEY=value" Vorbis comment (not NUL-terminated). */
void audio_meta_parse_vorbis_comment(audio_meta_t *m, const char *comment, size_t len);
