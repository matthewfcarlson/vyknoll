#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Minimal binary plist ("bplist00") writer and reader: enough for AirPlay
 * RTSP bodies (dicts, arrays, ints, bools, reals, ASCII strings, data). */

/* ---- Writer ----
 * Add leaf objects first, then containers referring to them by the returned
 * reference, then call bplist_finish with the root. Every add returns a
 * reference >= 0, or -1 once anything has failed (checked by finish). */

#define BPLIST_MAX_OBJECTS 96

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    uint32_t offsets[BPLIST_MAX_OBJECTS];
    int count;
    bool failed;
} bplist_writer_t;

void bplist_writer_init(bplist_writer_t *w, uint8_t *buf, size_t cap);
int bplist_add_int(bplist_writer_t *w, int64_t value);
int bplist_add_bool(bplist_writer_t *w, bool value);
int bplist_add_real(bplist_writer_t *w, double value);
int bplist_add_string(bplist_writer_t *w, const char *ascii);
int bplist_add_data(bplist_writer_t *w, const uint8_t *data, size_t len);
int bplist_add_array(bplist_writer_t *w, const int *refs, int n);
/* keys are refs to strings */
int bplist_add_dict(bplist_writer_t *w, const int *keys, const int *values, int n);
/* Returns total length, 0 on failure. */
size_t bplist_finish(bplist_writer_t *w, int root);

/* Convenience for building dicts: collect key/value pairs, then add. */
typedef struct {
    int keys[32];
    int values[32];
    int n;
} bplist_dict_builder_t;

void bplist_dict_put(bplist_writer_t *w, bplist_dict_builder_t *d, const char *key, int value);
int bplist_dict_add(bplist_writer_t *w, bplist_dict_builder_t *d);

/* ---- Reader ---- */

typedef struct {
    const uint8_t *buf;
    size_t len;
    uint8_t offset_size;
    uint8_t ref_size;
    uint64_t num_objects;
    uint64_t top;
    uint64_t table;
} bplist_reader_t;

bool bplist_reader_init(bplist_reader_t *r, const uint8_t *buf, size_t len);
/* Lookup by string key in a dict object; returns object ref or -1. */
int64_t bplist_dict_get(const bplist_reader_t *r, int64_t dict, const char *key);
/* Element of an array object; -1 if absent. */
int64_t bplist_array_get(const bplist_reader_t *r, int64_t array, size_t index);
bool bplist_get_int(const bplist_reader_t *r, int64_t ref, int64_t *out);
