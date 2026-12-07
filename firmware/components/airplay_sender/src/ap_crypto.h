#pragma once

#include <stddef.h>
#include <stdint.h>

/* Crypto helpers on top of mbedTLS (available both in ESP-IDF and on host). */

void ap_sha512(const uint8_t *data, size_t len, uint8_t out[64]);

/* HKDF-SHA512 with ASCII salt and info, 32-byte output (as HAP uses it). */
int ap_hkdf_sha512(const char *salt, const char *info, const uint8_t *ikm, size_t ikm_len,
                   uint8_t out[32]);

/* ChaCha20-Poly1305 with a 12-byte nonce. ct gets len bytes plus a 16-byte tag
 * written to tag. Returns 0 on success. */
int ap_chachapoly_encrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                          size_t aad_len, const uint8_t *pt, size_t len, uint8_t *ct,
                          uint8_t tag[16]);
int ap_chachapoly_decrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                          size_t aad_len, const uint8_t *ct, size_t len, const uint8_t tag[16],
                          uint8_t *pt);

/* HAP nonce: 4 zero bytes then an 8-byte little-endian counter. */
void ap_nonce_counter(uint64_t counter, uint8_t nonce[12]);
/* HAP nonce from a short ASCII label such as "PS-Msg05": zero-padded on the left. */
void ap_nonce_label(const char *label, uint8_t nonce[12]);
