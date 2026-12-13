Vendored from Apple's ALAC (Apple Lossless Audio Codec) reference code,
https://github.com/macosforge/alac at commit
c38887c5c5e64a4b31108733bd79ca9b2496d987 (2016-05-11), directory `codec/`.
Apache License 2.0 (`LICENSE`, the repository's license; each file carries
the Apache header).

Only the encoder's C core is here: `ag_enc.c` (adaptive Golomb coder),
`dp_enc.c` (dynamic predictor), `matrix_enc.c` (stereo matrixing),
`ALACBitUtilities.c` (bit writer) and their headers. `ALACEncoder.cpp` is not
vendored: `../../src/alac_enc.c` is a C port of its `EncodeStereoFast`,
`EncodeStereoEscape` and frame wrapper, for 16-bit stereo only. With the
stereo choice forced to L/R it produces the same bytes as Apple's
`ALACEncoder` in fast mode (checked on 20000 packets of music).

Changes (Apache 2.0 section 4b):

- `ag_enc.c`: `dyn_jam_noDeref` and `dyn_jam_noDeref_large` rewritten to
  write a byte at a time. The originals read and wrote a native 32-bit word
  at any byte offset and byte-swapped it only if `TARGET_RT_LITTLE_ENDIAN`
  was set. Apple's system headers set it on a Mac; nothing does under
  ESP-IDF. On the little-endian S3 the swap would have been skipped and the
  bitstream garbled. Byte writes also avoid depending on unaligned 32-bit
  access (the S3 handles it in hardware for internal RAM, per its
  `core-isa.h`, but not every target does).
  `lead()` uses `__builtin_clz` instead of a bit loop. The
  `EndianPortable.h` include is gone (nothing else used it).
- All other files are unmodified.

They are compiled with warnings off and -O2 (see `../../CMakeLists.txt`).
