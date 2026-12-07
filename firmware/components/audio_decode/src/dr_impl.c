/* Single translation unit that compiles the dr_libs implementations. */
#define DR_MP3_IMPLEMENTATION
#define DR_FLAC_IMPLEMENTATION
#define DR_WAV_IMPLEMENTATION
/* Ogg-wrapped FLAC is not needed. */
#define DR_FLAC_NO_OGG

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#endif

#include "dr_flac.h"
#include "dr_mp3.h"
#include "dr_wav.h"
