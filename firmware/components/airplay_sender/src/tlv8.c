#include "tlv8.h"

#include <string.h>

void tlv8_writer_init(tlv8_writer_t *w, uint8_t *buf, size_t cap)
{
    w->buf = buf;
    w->cap = cap;
    w->len = 0;
    w->overflow = false;
}

void tlv8_add(tlv8_writer_t *w, uint8_t type, const uint8_t *data, size_t len)
{
    do {
        size_t chunk = len > 255 ? 255 : len;
        if (w->len + 2 + chunk > w->cap) {
            w->overflow = true;
            return;
        }
        w->buf[w->len++] = type;
        w->buf[w->len++] = (uint8_t)chunk;
        memcpy(w->buf + w->len, data, chunk);
        w->len += chunk;
        data += chunk;
        len -= chunk;
    } while (len > 0);
}

void tlv8_add_u8(tlv8_writer_t *w, uint8_t type, uint8_t value)
{
    tlv8_add(w, type, &value, 1);
}

bool tlv8_get(const uint8_t *buf, size_t len, uint8_t type, uint8_t *out, size_t cap,
              size_t *out_len)
{
    size_t pos = 0, n = 0;
    bool found = false;
    int prev_type = -1;

    while (pos + 2 <= len) {
        uint8_t t = buf[pos];
        uint8_t l = buf[pos + 1];
        if (pos + 2 + l > len) {
            return false;
        }
        if (t == type) {
            /* A new item of the same type only continues the previous one if
             * it directly follows it. */
            if (found && prev_type != type) {
                break;
            }
            if (n + l > cap) {
                return false;
            }
            memcpy(out + n, buf + pos + 2, l);
            n += l;
            found = true;
        } else if (found) {
            break;
        }
        prev_type = t;
        pos += 2 + l;
    }
    if (out_len) {
        *out_len = n;
    }
    return found;
}
