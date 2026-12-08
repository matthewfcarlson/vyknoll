#include "ap_conn.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>

#include "ap_crypto.h"
#include "ap_platform.h"

static const char *TAG = "ap_conn";

int ap_conn_open(ap_conn_t *c, const char *ip, uint16_t port, int timeout_ms)
{
    memset(c, 0, sizeof(*c));
    c->fd = -1;

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        return -1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (rc < 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
        if (select(fd + 1, NULL, &wfds, NULL, &tv) <= 0) {
            close(fd);
            return -1;
        }
        int err = 0;
        socklen_t len = sizeof(err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
        if (err != 0) {
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, flags);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    c->fd = fd;
    return 0;
}

void ap_conn_close(ap_conn_t *c)
{
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    memset(c->out_key, 0, sizeof(c->out_key));
    memset(c->in_key, 0, sizeof(c->in_key));
    c->encrypted = false;
}

void ap_conn_enable_encryption(ap_conn_t *c, const uint8_t out_key[32], const uint8_t in_key[32])
{
    memcpy(c->out_key, out_key, 32);
    memcpy(c->in_key, in_key, 32);
    c->out_counter = 0;
    c->in_counter = 0;
    c->encrypted = true;
}

/* TCP sends go through this, so the host test can fake a Wi-Fi driver that
 * holds segments back. */
#ifndef AP_TCP_SEND
#define AP_TCP_SEND send
#endif

static int send_all(int fd, const uint8_t *p, size_t len)
{
    while (len > 0) {
        ssize_t n = AP_TCP_SEND(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int ap_conn_send(ap_conn_t *c, const void *data, size_t len)
{
    const uint8_t *p = data;
    if (!c->encrypted) {
        return send_all(c->fd, p, len);
    }
    uint8_t frame[2 + 1024 + 16];
    while (len > 0) {
        size_t n = len > 1024 ? 1024 : len;
        uint8_t nonce[12];
        frame[0] = (uint8_t)(n & 0xFF);
        frame[1] = (uint8_t)(n >> 8);
        ap_nonce_counter(c->out_counter++, nonce);
        if (ap_chachapoly_encrypt(c->out_key, nonce, frame, 2, p, n, frame + 2,
                                  frame + 2 + n) != 0) {
            return -1;
        }
        if (send_all(c->fd, frame, 2 + n + 16) != 0) {
            return -1;
        }
        p += n;
        len -= n;
    }
    return 0;
}

/* Decrypt complete frames from raw into rx. */
static int drain_raw(ap_conn_t *c)
{
    while (c->raw_len >= 2) {
        size_t n = c->raw[0] | (c->raw[1] << 8);
        if (n > 1024) {
            AP_LOGE(TAG, "bad frame length %u", (unsigned)n);
            return -1;
        }
        if (c->raw_len < 2 + n + 16) {
            return 0;
        }
        if (c->rx_len + n > sizeof(c->rx)) {
            return 0; /* wait for the reader to consume */
        }
        uint8_t nonce[12];
        ap_nonce_counter(c->in_counter++, nonce);
        if (ap_chachapoly_decrypt(c->in_key, nonce, c->raw, 2, c->raw + 2, n, c->raw + 2 + n,
                                  c->rx + c->rx_len) != 0) {
            AP_LOGE(TAG, "frame decrypt failed");
            return -1;
        }
        c->rx_len += n;
        size_t used = 2 + n + 16;
        memmove(c->raw, c->raw + used, c->raw_len - used);
        c->raw_len -= used;
    }
    return 0;
}

/* Read whatever is available (waiting up to timeout_ms). 1 = timeout. */
static int fill(ap_conn_t *c, int timeout_ms)
{
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(c->fd, &rfds);
    struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    int rc = select(c->fd + 1, &rfds, NULL, NULL, &tv);
    if (rc == 0) {
        return 1;
    }
    if (rc < 0) {
        return errno == EINTR ? 1 : -1;
    }
    uint8_t *dst;
    size_t space;
    if (c->encrypted) {
        dst = c->raw + c->raw_len;
        space = sizeof(c->raw) - c->raw_len;
    } else {
        dst = c->rx + c->rx_len;
        space = sizeof(c->rx) - c->rx_len;
    }
    if (space == 0) {
        return -1;
    }
    ssize_t n = recv(c->fd, dst, space, 0);
    if (n <= 0) {
        return -1;
    }
    if (c->encrypted) {
        c->raw_len += (size_t)n;
        return drain_raw(c);
    }
    c->rx_len += (size_t)n;
    return 0;
}

static const char *find_crlfcrlf(const uint8_t *p, size_t len)
{
    for (size_t i = 0; i + 3 < len; i++) {
        if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') {
            return (const char *)p + i;
        }
    }
    return NULL;
}

bool ap_msg_header(const ap_msg_t *msg, const char *name, char *out, size_t cap)
{
    size_t nlen = strlen(name);
    const char *line = msg->headers;
    while (line && *line) {
        const char *eol = strstr(line, "\r\n");
        size_t llen = eol ? (size_t)(eol - line) : strlen(line);
        if (llen > nlen && strncasecmp(line, name, nlen) == 0 && line[nlen] == ':') {
            const char *v = line + nlen + 1;
            while (*v == ' ') {
                v++;
            }
            size_t vlen = llen - (size_t)(v - line);
            if (vlen >= cap) {
                vlen = cap - 1;
            }
            memcpy(out, v, vlen);
            out[vlen] = 0;
            return true;
        }
        line = eol ? eol + 2 : NULL;
    }
    return false;
}

bool ap_conn_has_buffered(const ap_conn_t *c)
{
    return c->rx_len > 0;
}

int ap_conn_read_message(ap_conn_t *c, uint8_t *buf, size_t cap, ap_msg_t *msg, int timeout_ms)
{
    int64_t deadline = ap_now_us() + (int64_t)timeout_ms * 1000;
    for (;;) {
        const char *hdr_end = find_crlfcrlf(c->rx, c->rx_len);
        if (hdr_end) {
            size_t hdr_len = (size_t)(hdr_end - (const char *)c->rx) + 4;
            /* Find Content-Length without copying first. */
            size_t body_len = 0;
            for (size_t i = 0; i < hdr_len; i++) {
                if ((i == 0 || c->rx[i - 1] == '\n') &&
                    strncasecmp((const char *)c->rx + i, "Content-Length:", 15) == 0) {
                    body_len = (size_t)strtoul((const char *)c->rx + i + 15, NULL, 10);
                    break;
                }
            }
            size_t total = hdr_len + body_len;
            if (total + 1 > cap || total > sizeof(c->rx)) {
                AP_LOGE(TAG, "message too large (%u)", (unsigned)total);
                return -1;
            }
            if (c->rx_len >= total) {
                memcpy(buf, c->rx, total);
                memmove(c->rx, c->rx + total, c->rx_len - total);
                c->rx_len -= total;
                if (c->encrypted && drain_raw(c) != 0) {
                    return -1;
                }

                /* Split header block: NUL-terminate start line and headers. */
                buf[hdr_len - 2] = 0; /* ends header block at the blank line */
                char *start = (char *)buf;
                char *eol = strstr(start, "\r\n");
                memset(msg, 0, sizeof(*msg));
                msg->start_line = start;
                msg->cseq = -1;
                if (eol) {
                    *eol = 0;
                    msg->headers = eol + 2;
                } else {
                    msg->headers = start + strlen(start);
                }
                if (strncmp(start, "RTSP/", 5) == 0 || strncmp(start, "HTTP/", 5) == 0) {
                    const char *sp = strchr(start, ' ');
                    msg->status = sp ? atoi(sp + 1) : 0;
                }
                char tmp[16];
                if (ap_msg_header(msg, "CSeq", tmp, sizeof(tmp))) {
                    msg->cseq = atoi(tmp);
                }
                msg->body = buf + hdr_len;
                msg->body_len = body_len;
                return 0;
            }
        }
        /* Always poll the socket at least once, so timeout 0 still reads
         * whatever is already waiting. */
        int64_t remaining = (deadline - ap_now_us()) / 1000;
        if (remaining < 0) {
            remaining = 0;
        }
        int rc = fill(c, (int)remaining);
        if (rc < 0) {
            return -1;
        }
        if (rc == 1 && ap_now_us() >= deadline) {
            return 1;
        }
    }
}

void ap_conn_local_ip(const ap_conn_t *c, char *out, size_t cap)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    out[0] = 0;
    if (getsockname(c->fd, (struct sockaddr *)&addr, &len) == 0) {
        inet_ntop(AF_INET, &addr.sin_addr, out, (socklen_t)cap);
    }
}
