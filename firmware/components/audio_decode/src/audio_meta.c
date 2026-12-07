/* Title/artist/album from ID3v2 (MP3) and Vorbis comments (FLAC). */
#include "audio_meta.h"

#include <string.h>
#include <strings.h>

/* Appends the code point cp to dst as UTF-8. */
static size_t put_utf8(char *dst, size_t pos, size_t cap, uint32_t cp)
{
    char tmp[4];
    size_t n;
    if (cp < 0x80) {
        tmp[0] = (char)cp;
        n = 1;
    } else if (cp < 0x800) {
        tmp[0] = (char)(0xC0 | (cp >> 6));
        tmp[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        tmp[0] = (char)(0xE0 | (cp >> 12));
        tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        tmp[0] = (char)(0xF0 | (cp >> 18));
        tmp[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        tmp[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    if (pos + n >= cap) {
        return pos; /* drop rather than split a character */
    }
    memcpy(dst + pos, tmp, n);
    return pos + n;
}

/* Copies an ID3v2 text frame body (encoding byte + text) into dst as UTF-8. */
static void id3_text(char *dst, size_t cap, const uint8_t *p, size_t len)
{
    if (cap == 0) {
        return;
    }
    dst[0] = 0;
    if (len < 1) {
        return;
    }
    uint8_t enc = p[0];
    p++;
    len--;
    size_t pos = 0;
    if (enc == 0 || enc == 3) { /* ISO-8859-1 or UTF-8 */
        for (size_t i = 0; i < len && p[i]; i++) {
            if (enc == 3) {
                if (pos + 1 < cap) {
                    dst[pos++] = (char)p[i];
                }
            } else {
                pos = put_utf8(dst, pos, cap, p[i]);
            }
        }
    } else if (enc == 1 || enc == 2) { /* UTF-16 with BOM, UTF-16BE */
        int big = enc == 2;
        size_t i = 0;
        if (enc == 1 && len >= 2) {
            if (p[0] == 0xFF && p[1] == 0xFE) {
                big = 0;
                i = 2;
            } else if (p[0] == 0xFE && p[1] == 0xFF) {
                big = 1;
                i = 2;
            }
        }
        for (; i + 1 < len; i += 2) {
            uint32_t u = big ? (uint32_t)(p[i] << 8 | p[i + 1]) : (uint32_t)(p[i + 1] << 8 | p[i]);
            if (u == 0) {
                break;
            }
            if (u >= 0xD800 && u < 0xDC00 && i + 3 < len) {
                uint32_t lo = big ? (uint32_t)(p[i + 2] << 8 | p[i + 3])
                                  : (uint32_t)(p[i + 3] << 8 | p[i + 2]);
                u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
            pos = put_utf8(dst, pos, cap, u);
        }
    }
    dst[pos] = 0;
}

static uint32_t syncsafe(const uint8_t *b)
{
    return (uint32_t)(b[0] & 0x7F) << 21 | (uint32_t)(b[1] & 0x7F) << 14 |
           (uint32_t)(b[2] & 0x7F) << 7 | (uint32_t)(b[3] & 0x7F);
}

void audio_meta_parse_id3v2(audio_meta_t *m, const uint8_t *tag, size_t len)
{
    if (len < 10 || memcmp(tag, "ID3", 3) != 0) {
        return;
    }
    uint8_t ver = tag[3];
    uint8_t flags = tag[5];
    size_t end = 10 + syncsafe(tag + 6);
    if (end > len) {
        end = len;
    }
    if (flags & 0x80) {
        return; /* whole-tag unsynchronisation: rare, not handled */
    }
    size_t pos = 10;
    if ((flags & 0x40) && ver >= 3 && pos + 4 <= end) { /* extended header */
        uint32_t ext = ver == 4 ? syncsafe(tag + pos)
                                : ((uint32_t)tag[pos] << 24 | (uint32_t)tag[pos + 1] << 16 |
                                   (uint32_t)tag[pos + 2] << 8 | tag[pos + 3]) + 4;
        pos += ext;
    }
    size_t id_len = ver == 2 ? 3 : 4;
    size_t hdr_len = ver == 2 ? 6 : 10;
    while (pos + hdr_len <= end) {
        const uint8_t *h = tag + pos;
        if (h[0] == 0) {
            break; /* padding */
        }
        uint32_t size;
        if (ver == 2) {
            size = (uint32_t)h[3] << 16 | (uint32_t)h[4] << 8 | h[5];
        } else if (ver == 4) {
            size = syncsafe(h + 4);
        } else {
            size = (uint32_t)h[4] << 24 | (uint32_t)h[5] << 16 | (uint32_t)h[6] << 8 | h[7];
        }
        pos += hdr_len;
        if (size > end - pos) {
            break;
        }
        const uint8_t *body = tag + pos;
        char *dst = NULL;
        size_t cap = 0;
        if (memcmp(h, ver == 2 ? "TT2" : "TIT2", id_len) == 0) {
            dst = m->title;
            cap = sizeof(m->title);
        } else if (memcmp(h, ver == 2 ? "TP1" : "TPE1", id_len) == 0) {
            dst = m->artist;
            cap = sizeof(m->artist);
        } else if (memcmp(h, ver == 2 ? "TAL" : "TALB", id_len) == 0) {
            dst = m->album;
            cap = sizeof(m->album);
        }
        /* v2.4 frame flags: compression/encryption/unsync not handled. */
        if (dst && !(ver == 4 && (h[9] & 0x0E)) && !(ver == 3 && (h[9] & 0xC0))) {
            id3_text(dst, cap, body, size);
        }
        pos += size;
    }
}

void audio_meta_parse_vorbis_comment(audio_meta_t *m, const char *c, size_t len)
{
    static const struct {
        const char *key;
        size_t off;
        size_t cap;
    } KEYS[] = {
        {"TITLE=", offsetof(audio_meta_t, title), sizeof(((audio_meta_t *)0)->title)},
        {"ARTIST=", offsetof(audio_meta_t, artist), sizeof(((audio_meta_t *)0)->artist)},
        {"ALBUM=", offsetof(audio_meta_t, album), sizeof(((audio_meta_t *)0)->album)},
    };
    for (size_t k = 0; k < sizeof(KEYS) / sizeof(KEYS[0]); k++) {
        size_t kl = strlen(KEYS[k].key);
        if (len > kl && strncasecmp(c, KEYS[k].key, kl) == 0) {
            char *dst = (char *)m + KEYS[k].off;
            if (dst[0]) {
                return; /* keep the first value */
            }
            size_t n = len - kl;
            if (n >= KEYS[k].cap) {
                n = KEYS[k].cap - 1;
                /* Do not cut a UTF-8 sequence in half. */
                while (n > 0 && ((unsigned char)c[kl + n] & 0xC0) == 0x80) {
                    n--;
                }
            }
            memcpy(dst, c + kl, n);
            dst[n] = 0;
            return;
        }
    }
}
