#include "srp_client.h"

#include <string.h>

#include "mbedtls/bignum.h"
#include "mbedtls/sha512.h"

/* RFC 5054 appendix A, 3072-bit group, generator 5. */
static const uint8_t N_BYTES[SRP_PRIME_BYTES] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xC9, 0x0F, 0xDA, 0xA2, 0x21, 0x68, 0xC2, 0x34,
    0xC4, 0xC6, 0x62, 0x8B, 0x80, 0xDC, 0x1C, 0xD1, 0x29, 0x02, 0x4E, 0x08, 0x8A, 0x67, 0xCC, 0x74,
    0x02, 0x0B, 0xBE, 0xA6, 0x3B, 0x13, 0x9B, 0x22, 0x51, 0x4A, 0x08, 0x79, 0x8E, 0x34, 0x04, 0xDD,
    0xEF, 0x95, 0x19, 0xB3, 0xCD, 0x3A, 0x43, 0x1B, 0x30, 0x2B, 0x0A, 0x6D, 0xF2, 0x5F, 0x14, 0x37,
    0x4F, 0xE1, 0x35, 0x6D, 0x6D, 0x51, 0xC2, 0x45, 0xE4, 0x85, 0xB5, 0x76, 0x62, 0x5E, 0x7E, 0xC6,
    0xF4, 0x4C, 0x42, 0xE9, 0xA6, 0x37, 0xED, 0x6B, 0x0B, 0xFF, 0x5C, 0xB6, 0xF4, 0x06, 0xB7, 0xED,
    0xEE, 0x38, 0x6B, 0xFB, 0x5A, 0x89, 0x9F, 0xA5, 0xAE, 0x9F, 0x24, 0x11, 0x7C, 0x4B, 0x1F, 0xE6,
    0x49, 0x28, 0x66, 0x51, 0xEC, 0xE4, 0x5B, 0x3D, 0xC2, 0x00, 0x7C, 0xB8, 0xA1, 0x63, 0xBF, 0x05,
    0x98, 0xDA, 0x48, 0x36, 0x1C, 0x55, 0xD3, 0x9A, 0x69, 0x16, 0x3F, 0xA8, 0xFD, 0x24, 0xCF, 0x5F,
    0x83, 0x65, 0x5D, 0x23, 0xDC, 0xA3, 0xAD, 0x96, 0x1C, 0x62, 0xF3, 0x56, 0x20, 0x85, 0x52, 0xBB,
    0x9E, 0xD5, 0x29, 0x07, 0x70, 0x96, 0x96, 0x6D, 0x67, 0x0C, 0x35, 0x4E, 0x4A, 0xBC, 0x98, 0x04,
    0xF1, 0x74, 0x6C, 0x08, 0xCA, 0x18, 0x21, 0x7C, 0x32, 0x90, 0x5E, 0x46, 0x2E, 0x36, 0xCE, 0x3B,
    0xE3, 0x9E, 0x77, 0x2C, 0x18, 0x0E, 0x86, 0x03, 0x9B, 0x27, 0x83, 0xA2, 0xEC, 0x07, 0xA2, 0x8F,
    0xB5, 0xC5, 0x5D, 0xF0, 0x6F, 0x4C, 0x52, 0xC9, 0xDE, 0x2B, 0xCB, 0xF6, 0x95, 0x58, 0x17, 0x18,
    0x39, 0x95, 0x49, 0x7C, 0xEA, 0x95, 0x6A, 0xE5, 0x15, 0xD2, 0x26, 0x18, 0x98, 0xFA, 0x05, 0x10,
    0x15, 0x72, 0x8E, 0x5A, 0x8A, 0xAA, 0xC4, 0x2D, 0xAD, 0x33, 0x17, 0x0D, 0x04, 0x50, 0x7A, 0x33,
    0xA8, 0x55, 0x21, 0xAB, 0xDF, 0x1C, 0xBA, 0x64, 0xEC, 0xFB, 0x85, 0x04, 0x58, 0xDB, 0xEF, 0x0A,
    0x8A, 0xEA, 0x71, 0x57, 0x5D, 0x06, 0x0C, 0x7D, 0xB3, 0x97, 0x0F, 0x85, 0xA6, 0xE1, 0xE4, 0xC7,
    0xAB, 0xF5, 0xAE, 0x8C, 0xDB, 0x09, 0x33, 0xD7, 0x1E, 0x8C, 0x94, 0xE0, 0x4A, 0x25, 0x61, 0x9D,
    0xCE, 0xE3, 0xD2, 0x26, 0x1A, 0xD2, 0xEE, 0x6B, 0xF1, 0x2F, 0xFA, 0x06, 0xD9, 0x8A, 0x08, 0x64,
    0xD8, 0x76, 0x02, 0x73, 0x3E, 0xC8, 0x6A, 0x64, 0x52, 0x1F, 0x2B, 0x18, 0x17, 0x7B, 0x20, 0x0C,
    0xBB, 0xE1, 0x17, 0x57, 0x7A, 0x61, 0x5D, 0x6C, 0x77, 0x09, 0x88, 0xC0, 0xBA, 0xD9, 0x46, 0xE2,
    0x08, 0xE2, 0x4F, 0xA0, 0x74, 0xE5, 0xAB, 0x31, 0x43, 0xDB, 0x5B, 0xFC, 0xE0, 0xFD, 0x10, 0x8E,
    0x4B, 0x82, 0xD1, 0x20, 0xA9, 0x3A, 0xD2, 0xCA, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
#define SRP_G 5

static void strip(const uint8_t **p, size_t *len)
{
    while (*len > 1 && **p == 0) {
        (*p)++;
        (*len)--;
    }
}

static void h_update_unpadded(mbedtls_sha512_context *c, const uint8_t *p, size_t len)
{
    strip(&p, &len);
    mbedtls_sha512_update(c, p, len);
}

/* Write an MPI as exactly SRP_PRIME_BYTES (padded). */
static int mpi_padded(const mbedtls_mpi *x, uint8_t out[SRP_PRIME_BYTES])
{
    return mbedtls_mpi_write_binary(x, out, SRP_PRIME_BYTES);
}

#define CHK(call)            \
    do {                     \
        rc = (call);         \
        if (rc != 0) {       \
            goto done;       \
        }                    \
    } while (0)

int srp_client_compute(const char *user, const char *password, const uint8_t *a_bytes,
                       size_t a_len, const uint8_t *salt, size_t salt_len,
                       const uint8_t *server_pub, size_t server_pub_len,
                       srp_client_result_t *out)
{
    int rc = -1;
    uint8_t digest[64];
    uint8_t padded_a[SRP_PRIME_BYTES], padded_b[SRP_PRIME_BYTES], s_bytes[SRP_PRIME_BYTES];
    mbedtls_sha512_context h;
    mbedtls_mpi n, g, a, b, k, u, x, v, t, e, s;

    if (server_pub_len == 0 || server_pub_len > SRP_PRIME_BYTES) {
        return -1;
    }

    mbedtls_sha512_init(&h);
    mbedtls_mpi_init(&n); mbedtls_mpi_init(&g); mbedtls_mpi_init(&a); mbedtls_mpi_init(&b);
    mbedtls_mpi_init(&k); mbedtls_mpi_init(&u); mbedtls_mpi_init(&x); mbedtls_mpi_init(&v);
    mbedtls_mpi_init(&t); mbedtls_mpi_init(&e); mbedtls_mpi_init(&s);

    CHK(mbedtls_mpi_read_binary(&n, N_BYTES, SRP_PRIME_BYTES));
    CHK(mbedtls_mpi_lset(&g, SRP_G));
    CHK(mbedtls_mpi_read_binary(&a, a_bytes, a_len));
    CHK(mbedtls_mpi_read_binary(&b, server_pub, server_pub_len));

    /* Refuse B % N == 0. */
    CHK(mbedtls_mpi_mod_mpi(&t, &b, &n));
    if (mbedtls_mpi_cmp_int(&t, 0) == 0) {
        rc = -1;
        goto done;
    }

    /* A = g^a mod N */
    CHK(mbedtls_mpi_exp_mod(&t, &g, &a, &n, NULL));
    CHK(mpi_padded(&t, padded_a));
    CHK(mpi_padded(&b, padded_b));
    {
        const uint8_t *p = padded_a;
        size_t len = SRP_PRIME_BYTES;
        strip(&p, &len);
        memcpy(out->pub_a, p, len);
        out->pub_a_len = len;
    }

    /* k = H(N | PAD(g)) */
    {
        uint8_t pg[SRP_PRIME_BYTES] = {0};
        pg[SRP_PRIME_BYTES - 1] = SRP_G;
        mbedtls_sha512_starts(&h, 0);
        mbedtls_sha512_update(&h, N_BYTES, SRP_PRIME_BYTES);
        mbedtls_sha512_update(&h, pg, SRP_PRIME_BYTES);
        mbedtls_sha512_finish(&h, digest);
        CHK(mbedtls_mpi_read_binary(&k, digest, 64));
    }

    /* u = H(PAD(A) | PAD(B)) */
    mbedtls_sha512_starts(&h, 0);
    mbedtls_sha512_update(&h, padded_a, SRP_PRIME_BYTES);
    mbedtls_sha512_update(&h, padded_b, SRP_PRIME_BYTES);
    mbedtls_sha512_finish(&h, digest);
    CHK(mbedtls_mpi_read_binary(&u, digest, 64));

    /* x = H(s | H(I ":" P)) */
    mbedtls_sha512_starts(&h, 0);
    mbedtls_sha512_update(&h, (const uint8_t *)user, strlen(user));
    mbedtls_sha512_update(&h, (const uint8_t *)":", 1);
    mbedtls_sha512_update(&h, (const uint8_t *)password, strlen(password));
    mbedtls_sha512_finish(&h, digest);
    mbedtls_sha512_starts(&h, 0);
    h_update_unpadded(&h, salt, salt_len);
    mbedtls_sha512_update(&h, digest, 64);
    mbedtls_sha512_finish(&h, digest);
    CHK(mbedtls_mpi_read_binary(&x, digest, 64));

    /* S = (B - k*g^x) ^ (a + u*x) mod N */
    CHK(mbedtls_mpi_exp_mod(&v, &g, &x, &n, NULL));
    CHK(mbedtls_mpi_mul_mpi(&t, &k, &v));
    CHK(mbedtls_mpi_mod_mpi(&t, &t, &n));
    CHK(mbedtls_mpi_sub_mpi(&t, &b, &t));
    CHK(mbedtls_mpi_mod_mpi(&t, &t, &n)); /* mbedtls mod is non-negative */
    CHK(mbedtls_mpi_mul_mpi(&e, &u, &x));
    CHK(mbedtls_mpi_add_mpi(&e, &e, &a));
    CHK(mbedtls_mpi_exp_mod(&s, &t, &e, &n, NULL));
    CHK(mpi_padded(&s, s_bytes));

    /* K = H(S) */
    mbedtls_sha512_starts(&h, 0);
    h_update_unpadded(&h, s_bytes, SRP_PRIME_BYTES);
    mbedtls_sha512_finish(&h, out->session_key);

    /* M1 = H(H(N) xor H(g) | H(I) | s | A | B | K) */
    {
        uint8_t hn[64], hg[64], hi[64];
        const uint8_t gb = SRP_G;
        mbedtls_sha512(N_BYTES, SRP_PRIME_BYTES, hn, 0);
        mbedtls_sha512(&gb, 1, hg, 0);
        for (int i = 0; i < 64; i++) {
            hn[i] ^= hg[i];
        }
        mbedtls_sha512((const uint8_t *)user, strlen(user), hi, 0);

        mbedtls_sha512_starts(&h, 0);
        h_update_unpadded(&h, hn, 64);
        h_update_unpadded(&h, hi, 64);
        h_update_unpadded(&h, salt, salt_len);
        h_update_unpadded(&h, padded_a, SRP_PRIME_BYTES);
        h_update_unpadded(&h, padded_b, SRP_PRIME_BYTES);
        mbedtls_sha512_update(&h, out->session_key, 64);
        mbedtls_sha512_finish(&h, out->proof);
    }

    /* M2 = H(A | M1 | K) */
    mbedtls_sha512_starts(&h, 0);
    h_update_unpadded(&h, padded_a, SRP_PRIME_BYTES);
    mbedtls_sha512_update(&h, out->proof, 64);
    mbedtls_sha512_update(&h, out->session_key, 64);
    mbedtls_sha512_finish(&h, out->expected_server_proof);

    rc = 0;

done:
    mbedtls_sha512_free(&h);
    mbedtls_mpi_free(&n); mbedtls_mpi_free(&g); mbedtls_mpi_free(&a); mbedtls_mpi_free(&b);
    mbedtls_mpi_free(&k); mbedtls_mpi_free(&u); mbedtls_mpi_free(&x); mbedtls_mpi_free(&v);
    mbedtls_mpi_free(&t); mbedtls_mpi_free(&e); mbedtls_mpi_free(&s);
    memset(s_bytes, 0, sizeof(s_bytes));
    memset(digest, 0, sizeof(digest));
    return rc;
}
