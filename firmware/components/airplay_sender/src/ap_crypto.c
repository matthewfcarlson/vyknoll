#include "ap_crypto.h"

#include <string.h>

#include "mbedtls/chachapoly.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/md.h"
#include "mbedtls/sha512.h"

void ap_sha512(const uint8_t *data, size_t len, uint8_t out[64])
{
    mbedtls_sha512(data, len, out, 0);
}

int ap_hkdf_sha512(const char *salt, const char *info, const uint8_t *ikm, size_t ikm_len,
                   uint8_t out[32])
{
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA512);
    return mbedtls_hkdf(md, (const unsigned char *)salt, strlen(salt), ikm, ikm_len,
                        (const unsigned char *)info, strlen(info), out, 32);
}

int ap_chachapoly_encrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                          size_t aad_len, const uint8_t *pt, size_t len, uint8_t *ct,
                          uint8_t tag[16])
{
    mbedtls_chachapoly_context ctx;
    mbedtls_chachapoly_init(&ctx);
    int rc = mbedtls_chachapoly_setkey(&ctx, key);
    if (rc == 0) {
        rc = mbedtls_chachapoly_encrypt_and_tag(&ctx, len, nonce, aad, aad_len, pt, ct, tag);
    }
    mbedtls_chachapoly_free(&ctx);
    return rc;
}

int ap_chachapoly_decrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                          size_t aad_len, const uint8_t *ct, size_t len, const uint8_t tag[16],
                          uint8_t *pt)
{
    mbedtls_chachapoly_context ctx;
    mbedtls_chachapoly_init(&ctx);
    int rc = mbedtls_chachapoly_setkey(&ctx, key);
    if (rc == 0) {
        rc = mbedtls_chachapoly_auth_decrypt(&ctx, len, nonce, aad, aad_len, tag, ct, pt);
    }
    mbedtls_chachapoly_free(&ctx);
    return rc;
}

void ap_nonce_counter(uint64_t counter, uint8_t nonce[12])
{
    memset(nonce, 0, 4);
    for (int i = 0; i < 8; i++) {
        nonce[4 + i] = (uint8_t)(counter >> (8 * i));
    }
}

void ap_nonce_label(const char *label, uint8_t nonce[12])
{
    size_t n = strlen(label);
    if (n > 12) {
        n = 12;
    }
    memset(nonce, 0, 12);
    memcpy(nonce + 12 - n, label, n);
}
