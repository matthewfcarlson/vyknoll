#pragma once

#include <stddef.h>
#include <stdint.h>

/* SRP-6a client, 3072-bit group, SHA-512, as used by HAP pair-setup.
 * Byte conventions match srptools (which pyatv uses successfully against
 * HomePods): u and k hash padded values, everything else unpadded. */

#define SRP_PRIME_BYTES 384

typedef struct {
    uint8_t pub_a[SRP_PRIME_BYTES];  /* A, unpadded in pub_a[0..pub_a_len) */
    size_t pub_a_len;
    uint8_t proof[64];               /* M1 */
    uint8_t expected_server_proof[64]; /* M2 = H(A | M1 | K) */
    uint8_t session_key[64];         /* K */
} srp_client_result_t;

/* a: client private value (32 random bytes). salt and server_pub (B) as the
 * server sent them. Returns 0 on success. */
int srp_client_compute(const char *user, const char *password, const uint8_t *a, size_t a_len,
                       const uint8_t *salt, size_t salt_len, const uint8_t *server_pub,
                       size_t server_pub_len, srp_client_result_t *out);
