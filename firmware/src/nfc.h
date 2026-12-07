#pragma once

// PN532 NFC reader on the shared I2C bus. A background task polls for ISO
// 14443A tags (NTAG213/215 stickers) and reports each newly placed tag.

#include <cstddef>
#include <cstdint>

struct NfcTag {
    uint8_t uid[10];
    uint8_t uid_len;
};

// Formats a UID as uppercase hex without separators, e.g. "04A1B2C3D4E5F6".
void nfc_uid_hex(const NfcTag &tag, char *out, size_t cap);

using NfcCallback = void (*)(const NfcTag &tag);

// Starts the polling task; on_tag runs on that task when a tag is placed
// (not again until it has been away for a moment). Returns false if no
// PN532 answered.
bool nfc_start(NfcCallback on_tag);

// True once a PN532 has answered.
bool nfc_present();
