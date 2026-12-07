#include "bplist.h"

#include <string.h>

#define REF_SIZE 2

/* ---------------- Writer ---------------- */

void bplist_writer_init(bplist_writer_t *w, uint8_t *buf, size_t cap)
{
    w->buf = buf;
    w->cap = cap;
    w->len = 0;
    w->count = 0;
    w->failed = cap < 8;
    if (!w->failed) {
        memcpy(buf, "bplist00", 8);
        w->len = 8;
    }
}

static bool put(bplist_writer_t *w, const void *data, size_t n)
{
    if (w->failed || w->len + n > w->cap) {
        w->failed = true;
        return false;
    }
    memcpy(w->buf + w->len, data, n);
    w->len += n;
    return true;
}

static void put_be(bplist_writer_t *w, uint64_t v, int bytes)
{
    uint8_t tmp[8];
    for (int i = 0; i < bytes; i++) {
        tmp[i] = (uint8_t)(v >> (8 * (bytes - 1 - i)));
    }
    put(w, tmp, bytes);
}

static int begin(bplist_writer_t *w)
{
    if (w->failed || w->count >= BPLIST_MAX_OBJECTS) {
        w->failed = true;
        return -1;
    }
    w->offsets[w->count] = (uint32_t)w->len;
    return w->count++;
}

static void put_int_body(bplist_writer_t *w, int64_t value)
{
    uint8_t marker;
    int bytes;
    if (value < 0) {
        marker = 0x13; bytes = 8;
    } else if (value <= 0xFF) {
        marker = 0x10; bytes = 1;
    } else if (value <= 0xFFFF) {
        marker = 0x11; bytes = 2;
    } else if (value <= 0xFFFFFFFFLL) {
        marker = 0x12; bytes = 4;
    } else {
        marker = 0x13; bytes = 8;
    }
    put(w, &marker, 1);
    put_be(w, (uint64_t)value, bytes);
}

/* Marker with a 4-bit length, or 0xF and a following int. */
static void put_marker_len(bplist_writer_t *w, uint8_t type, size_t n)
{
    if (n < 15) {
        uint8_t m = (uint8_t)(type | n);
        put(w, &m, 1);
    } else {
        uint8_t m = (uint8_t)(type | 0x0F);
        put(w, &m, 1);
        put_int_body(w, (int64_t)n);
    }
}

int bplist_add_int(bplist_writer_t *w, int64_t value)
{
    int ref = begin(w);
    put_int_body(w, value);
    return w->failed ? -1 : ref;
}

int bplist_add_bool(bplist_writer_t *w, bool value)
{
    int ref = begin(w);
    uint8_t m = value ? 0x09 : 0x08;
    put(w, &m, 1);
    return w->failed ? -1 : ref;
}

int bplist_add_real(bplist_writer_t *w, double value)
{
    int ref = begin(w);
    uint64_t bits;
    memcpy(&bits, &value, 8);
    uint8_t m = 0x23;
    put(w, &m, 1);
    put_be(w, bits, 8);
    return w->failed ? -1 : ref;
}

int bplist_add_string(bplist_writer_t *w, const char *ascii)
{
    int ref = begin(w);
    size_t n = strlen(ascii);
    put_marker_len(w, 0x50, n);
    put(w, ascii, n);
    return w->failed ? -1 : ref;
}

int bplist_add_data(bplist_writer_t *w, const uint8_t *data, size_t len)
{
    int ref = begin(w);
    put_marker_len(w, 0x40, len);
    put(w, data, len);
    return w->failed ? -1 : ref;
}

static void put_refs(bplist_writer_t *w, const int *refs, int n)
{
    for (int i = 0; i < n; i++) {
        if (refs[i] < 0) {
            w->failed = true;
            return;
        }
        put_be(w, (uint64_t)refs[i], REF_SIZE);
    }
}

int bplist_add_array(bplist_writer_t *w, const int *refs, int n)
{
    int ref = begin(w);
    put_marker_len(w, 0xA0, (size_t)n);
    put_refs(w, refs, n);
    return w->failed ? -1 : ref;
}

int bplist_add_dict(bplist_writer_t *w, const int *keys, const int *values, int n)
{
    int ref = begin(w);
    put_marker_len(w, 0xD0, (size_t)n);
    put_refs(w, keys, n);
    put_refs(w, values, n);
    return w->failed ? -1 : ref;
}

size_t bplist_finish(bplist_writer_t *w, int root)
{
    if (w->failed || root < 0) {
        return 0;
    }
    uint64_t table = w->len;
    int osize = table + 4 > 0xFFFF ? 4 : 2;
    for (int i = 0; i < w->count; i++) {
        put_be(w, w->offsets[i], osize);
    }
    uint8_t trailer[32] = {0};
    trailer[6] = (uint8_t)osize;
    trailer[7] = REF_SIZE;
    for (int i = 0; i < 8; i++) {
        trailer[8 + i] = (uint8_t)((uint64_t)w->count >> (8 * (7 - i)));
        trailer[16 + i] = (uint8_t)((uint64_t)root >> (8 * (7 - i)));
        trailer[24 + i] = (uint8_t)(table >> (8 * (7 - i)));
    }
    put(w, trailer, sizeof(trailer));
    return w->failed ? 0 : w->len;
}

void bplist_dict_put(bplist_writer_t *w, bplist_dict_builder_t *d, const char *key, int value)
{
    if (d->n >= 32) {
        w->failed = true;
        return;
    }
    d->keys[d->n] = bplist_add_string(w, key);
    d->values[d->n] = value;
    d->n++;
}

int bplist_dict_add(bplist_writer_t *w, bplist_dict_builder_t *d)
{
    return bplist_add_dict(w, d->keys, d->values, d->n);
}

/* ---------------- Reader ---------------- */

static uint64_t be(const uint8_t *p, int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n; i++) {
        v = (v << 8) | p[i];
    }
    return v;
}

bool bplist_reader_init(bplist_reader_t *r, const uint8_t *buf, size_t len)
{
    if (len < 40 || memcmp(buf, "bplist00", 8) != 0) {
        return false;
    }
    const uint8_t *t = buf + len - 32;
    r->buf = buf;
    r->len = len;
    r->offset_size = t[6];
    r->ref_size = t[7];
    r->num_objects = be(t + 8, 8);
    r->top = be(t + 16, 8);
    r->table = be(t + 24, 8);
    if (r->offset_size < 1 || r->offset_size > 8 || r->ref_size < 1 || r->ref_size > 8) {
        return false;
    }
    if (r->table + r->num_objects * r->offset_size > len - 32) {
        return false;
    }
    return r->top < r->num_objects;
}

/* Returns pointer to object start or NULL. */
static const uint8_t *object(const bplist_reader_t *r, int64_t ref)
{
    if (ref < 0 || (uint64_t)ref >= r->num_objects) {
        return NULL;
    }
    uint64_t off = be(r->buf + r->table + (uint64_t)ref * r->offset_size, r->offset_size);
    if (off >= r->table) {
        return NULL;
    }
    return r->buf + off;
}

/* Length of a container/string/data and pointer to its payload. */
static bool length_of(const bplist_reader_t *r, const uint8_t *obj, uint64_t *n,
                      const uint8_t **payload)
{
    uint8_t low = obj[0] & 0x0F;
    const uint8_t *p = obj + 1;
    if (low == 0x0F) {
        if ((p[0] & 0xF0) != 0x10) {
            return false;
        }
        int bytes = 1 << (p[0] & 0x0F);
        if (bytes > 8 || p + 1 + bytes > r->buf + r->len) {
            return false;
        }
        *n = be(p + 1, bytes);
        p += 1 + bytes;
    } else {
        *n = low;
    }
    *payload = p;
    return true;
}

static bool string_equals(const bplist_reader_t *r, int64_t ref, const char *s)
{
    const uint8_t *o = object(r, ref);
    uint64_t n;
    const uint8_t *p;
    if (!o || (o[0] & 0xF0) != 0x50 || !length_of(r, o, &n, &p)) {
        return false;
    }
    return n == strlen(s) && p + n <= r->buf + r->len && memcmp(p, s, n) == 0;
}

int64_t bplist_dict_get(const bplist_reader_t *r, int64_t dict, const char *key)
{
    const uint8_t *o = object(r, dict);
    uint64_t n;
    const uint8_t *p;
    if (!o || (o[0] & 0xF0) != 0xD0 || !length_of(r, o, &n, &p)) {
        return -1;
    }
    if (p + 2 * n * r->ref_size > r->buf + r->len) {
        return -1;
    }
    for (uint64_t i = 0; i < n; i++) {
        int64_t k = (int64_t)be(p + i * r->ref_size, r->ref_size);
        if (string_equals(r, k, key)) {
            return (int64_t)be(p + (n + i) * r->ref_size, r->ref_size);
        }
    }
    return -1;
}

int64_t bplist_array_get(const bplist_reader_t *r, int64_t array, size_t index)
{
    const uint8_t *o = object(r, array);
    uint64_t n;
    const uint8_t *p;
    if (!o || (o[0] & 0xF0) != 0xA0 || !length_of(r, o, &n, &p) || index >= n) {
        return -1;
    }
    if (p + n * r->ref_size > r->buf + r->len) {
        return -1;
    }
    return (int64_t)be(p + index * r->ref_size, r->ref_size);
}

bool bplist_get_int(const bplist_reader_t *r, int64_t ref, int64_t *out)
{
    const uint8_t *o = object(r, ref);
    if (!o || (o[0] & 0xF0) != 0x10) {
        return false;
    }
    int bytes = 1 << (o[0] & 0x0F);
    if (bytes > 8 || o + 1 + bytes > r->buf + r->len) {
        return false;
    }
    *out = (int64_t)be(o + 1, bytes);
    return true;
}
