#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A TCP connection that can switch to HAP framing: 1024-byte frames, each
 * sent as a 2-byte little-endian length, ciphertext and 16-byte tag, with the
 * length as AAD and a per-direction counter nonce. */

#define AP_CONN_RX_CAP 8192

typedef struct {
    int fd;
    bool encrypted;
    uint8_t out_key[32];
    uint8_t in_key[32];
    uint64_t out_counter;
    uint64_t in_counter;
    /* Raw bytes not yet decrypted (only used when encrypted). */
    uint8_t raw[1024 + 18];
    size_t raw_len;
    /* Plaintext not yet consumed. */
    uint8_t rx[AP_CONN_RX_CAP];
    size_t rx_len;
} ap_conn_t;

/* A parsed HTTP/RTSP message (request or response). Pointers refer to the
 * buffer passed to ap_conn_read_message. */
typedef struct {
    char *start_line;
    int status;            /* for responses, else 0 */
    int cseq;              /* -1 if absent */
    const uint8_t *body;
    size_t body_len;
    char *headers;         /* raw header block, NUL terminated */
} ap_msg_t;

int ap_conn_open(ap_conn_t *c, const char *ip, uint16_t port, int timeout_ms);
void ap_conn_close(ap_conn_t *c);
void ap_conn_enable_encryption(ap_conn_t *c, const uint8_t out_key[32], const uint8_t in_key[32]);
int ap_conn_send(ap_conn_t *c, const void *data, size_t len);

/* Reads one complete message into buf (headers + body). Returns 0 on success,
 * 1 on timeout with nothing complete, <0 on error/close. */
int ap_conn_read_message(ap_conn_t *c, uint8_t *buf, size_t cap, ap_msg_t *msg, int timeout_ms);

/* True if a complete message might be pending (socket readable or buffered). */
bool ap_conn_has_buffered(const ap_conn_t *c);

/* Case-insensitive header lookup in msg->headers; copies value. */
bool ap_msg_header(const ap_msg_t *msg, const char *name, char *out, size_t cap);

/* Local IPv4 address of the connection as a string. */
void ap_conn_local_ip(const ap_conn_t *c, char *out, size_t cap);
