#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    TLV_METHOD = 0x00,
    TLV_IDENTIFIER = 0x01,
    TLV_SALT = 0x02,
    TLV_PUBLIC_KEY = 0x03,
    TLV_PROOF = 0x04,
    TLV_ENCRYPTED_DATA = 0x05,
    TLV_STATE = 0x06,
    TLV_ERROR = 0x07,
    TLV_SIGNATURE = 0x0A,
    TLV_FLAGS = 0x13,
};

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    bool overflow;
} tlv8_writer_t;

void tlv8_writer_init(tlv8_writer_t *w, uint8_t *buf, size_t cap);
/* Appends one item, split into 255-byte fragments as TLV8 requires. */
void tlv8_add(tlv8_writer_t *w, uint8_t type, const uint8_t *data, size_t len);
void tlv8_add_u8(tlv8_writer_t *w, uint8_t type, uint8_t value);

/* Finds an item and joins its fragments into out. Returns false if absent or
 * it does not fit. */
bool tlv8_get(const uint8_t *buf, size_t len, uint8_t type, uint8_t *out, size_t cap,
              size_t *out_len);
