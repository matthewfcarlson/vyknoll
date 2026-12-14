#include "airplay_sender.h"

#include "alac_enc.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>

#include "ap_conn.h"
#include "ap_crypto.h"
#include "ap_platform.h"
#include "bplist.h"
#include "srp_client.h"
#include "tlv8.h"

static const char *TAG = "ap_sender";

#define USER_AGENT_PAIR "AirPlay/320.20"
#define USER_AGENT_RTSP "AirPlay/550.10"
#define TRANSIENT_PIN "3939"

/* How far ahead of playback audio is sent (the lead): 2.5 s unless the
 * config says otherwise. The slack absorbs Wi-Fi congestion (on the board
 * the transmit queue backs up for a second or two now and then on a busy
 * 2.4 GHz channel) at the cost of a later start. */
#define LEAD_FRAMES(ms) ((uint32_t)((uint64_t)(ms) * AP_SENDER_SAMPLE_RATE / 1000))
#define DEFAULT_LEAD_FRAMES LEAD_FRAMES(AP_SENDER_LEAD_MS)
#define LEAD_MS_MIN 500
#define LEAD_MS_MAX 10000
#define PCM_BYTES (AP_SENDER_FRAMES_PER_PACKET * 4)
/* A verbatim ALAC frame: 23 header bits, the samples, a 3-bit end tag,
 * padded to a byte (see alac_verbatim). */
#define ALAC_VERBATIM_BYTES ((23 + PCM_BYTES * 8 + 3 + 7) / 8)
#define PAYLOAD_MAX ALAC_VERBATIM_BYTES
#define RTP_HEADER 12
#define PACKET_BYTES (RTP_HEADER + PAYLOAD_MAX + 16 + 8)

/* Packets kept for resends: the lead's worth plus half a second. A HomePod
 * asks for a missing packet until a little after it plays (lead + 0.15 to
 * 0.3 s, ap_send AP_WITHHOLD). Indexed by a running packet count, not by
 * sequence number, so the 16-bit wrap does not shorten it. */
#define BACKLOG_EXTRA 64

/* Packets waiting for room in the Wi-Fi transmit queue (see flush_tx). They
 * are backlog entries, so the queue is only a count. At the default 2.5 s
 * lead it holds 128 packets, 1 s of audio; every packet of lead beyond
 * that adds one, so the queue is always the lead less about 1.5 s. Past
 * that the oldest is dropped (the receiver asks for it again). */
#ifndef AP_SENDER_TXQ
#define AP_SENDER_TXQ 128
#endif
#define TXQ_MIN 32
/* Resend requests waiting to go out, by sequence number. */
#define RTXQ_CAP 128

/* How often queued packets are retried while the transmit queue is full. */
#define TX_RETRY_US 2000

/* UDP sends go through this, so the host test can fake a full queue. */
#ifndef AP_SENDTO
#define AP_SENDTO sendto
#endif

#define RESP_CAP 8192
#define NTP_EPOCH_OFFSET 0x83AA7E80ULL /* seconds from 1900 to 1970 */

/* RTSP over a congested Wi-Fi queue.
 *
 * The keep-alive (POST /feedback) and the other RTSP requests go over TCP,
 * through the same Wi-Fi transmit queue as the audio. When the driver
 * refuses a TCP segment (ENOMEM), lwIP's tcp_output gives up quietly: send()
 * has already returned success, the segment stays unsent, and lwIP tries it
 * again only on the next write to the socket, on an incoming segment, or at
 * the retransmit timeout (1.5 s, then doubling: ESP-IDF never calls
 * tcp_txnow). Meanwhile our queued audio is retried every 2 ms and takes
 * every slot the driver frees, so each of those few attempts finds the
 * queue full, and the request never leaves: "no answer to feedback for
 * 10 s".
 *
 * (That is read from the lwIP source; the host test models it, the board
 * has not shown it directly.)
 *
 * So before an RTSP write while the driver has been refusing sends, audio,
 * resends and syncs stop for RTSP_QUIET_MS (every member: the queue is
 * shared) to let the driver free a few buffers, and the write (which runs
 * tcp_output at once) finds room. A keep-alive that goes unanswered while
 * congested is followed by another sooner, since each write retries the
 * stuck segment. Only lock-free timestamps are shared, as connections are
 * set up from other tasks while the player streams. */
#define CONGESTED_MS 1000   /* a send refused this recently: congested */
#define RTSP_QUIET_MS 25    /* audio held back before an RTSP write */
#define RTSP_QUIET_WRITE_MS 5 /* a keep-alive is written in its quiet's last ms */
#define FEEDBACK_US 2000000 /* keep-alive interval */
#define FEEDBACK_RETRY_US 1000000 /* while one is unanswered and congested */

/* A member is lost when its receiver stops answering:
 *  - no RTSP answer for 10 s of serviced time that was not congested, and
 *    nothing else (timing or resend requests) heard for 10 s; or
 *  - no answer for 30 s and nothing heard for 10 s; or
 *  - no answer for 60 s at all.
 * Serviced time: a caller that stalls (a slow track open) does not age the
 * receiver, since its answers are only read when we service the sockets. */
#define LIVE_SILENT_US 10000000LL
#define LIVE_HEARD_US 10000000LL
#define LIVE_DEAF_MAX_US 30000000LL
#define LIVE_MAX_US 60000000LL
#define LIVE_STEP_MAX_US 200000 /* longest gap between passes that counts */

/* Millisecond stamps that wrap every 49.7 days: each is only compared
 * within its short window, so a stale one never reads as current. */
static volatile uint32_t s_refused_ms;    /* last send the driver refused (0: none) */
static volatile uint32_t s_refused_total; /* sends the driver refused, ever */
static volatile uint32_t s_quiet_until_ms; /* audio held back until then */

static uint32_t now_ms(void) { return (uint32_t)(ap_now_us() / 1000); }

static void note_refused(void)
{
    uint32_t t = now_ms();
    s_refused_ms = t ? t : 1; /* 0 means never */
    s_refused_total++;
}

uint32_t ap_sender_refused_total(void) { return s_refused_total; }

static bool congested(void)
{
    uint32_t r = s_refused_ms;
    return r && now_ms() - r < CONGESTED_MS;
}

/* How long the current quiet has left, in ms (0: none). */
static uint32_t quiet_left_ms(void)
{
    uint32_t left = s_quiet_until_ms - now_ms();
    return left - 1 < RTSP_QUIET_MS ? left : 0;
}

static bool tx_quiet(void) { return quiet_left_ms() > 0; }

typedef struct {
    uint16_t seq;
    bool valid;
    uint16_t len;
    uint8_t data[PACKET_BYTES];
} backlog_entry_t;

struct ap_sender {
    char name[64];
    char device_id[24];

    char remote_ip[INET_ADDRSTRLEN];
    char local_ip[INET_ADDRSTRLEN];
    ap_conn_t rtsp;
    ap_conn_t events;
    bool connected;

    uint32_t session_id;
    char dacp_id[17];
    uint32_t active_remote;
    int cseq;

    uint8_t srp_key[64];
    uint8_t shk[32];
    uint64_t audio_counter;

    int timing_fd;
    int control_fd;
    int data_fd;
    uint16_t timing_port;
    uint16_t control_port;
    uint16_t data_port;
#ifdef AP_SENDER_PROBE
    uint8_t held_reply[32];        /* AP_TIMING_HOLD: a reply sent later */
    struct sockaddr_in held_to;
    int64_t held_due_us;           /* 0: none held */
#endif
    uint16_t remote_data_port;
    uint16_t remote_control_port;

    /* RTP clock, in frames; see pyatv's StreamContext. */
    uint16_t rtpseq;
    uint64_t start_ts;
    uint64_t head_ts;
    bool first_packet;
    bool first_sync;

    int64_t stream_start_us;
    uint64_t frames_sent;
    /* Keep-alives are sent without waiting for the answer (one slow reply
     * would stall every room in a group); answers are read by the service
     * loop. Too many unanswered means the receiver is gone. */
    bool send_only;           /* request_() returns once the request is sent */
    bool quiet_granted;       /* periodic() already held audio back for it */
    int outstanding;          /* requests sent without waiting, not answered */
    int64_t live_last_us;     /* last liveness pass */
    int64_t silent_us;        /* serviced time since the last RTSP answer */
    int64_t silent_clear_us;  /* the part of it that was not congested */
    int64_t last_heard_us;    /* last packet of any kind from the receiver */
    bool alac;                /* send ALAC, not PCM */
    uint32_t lead_cfg;        /* lead asked for in the config, frames */
    uint32_t lead;            /* lead of the current stream, frames */
    uint32_t txq_cap;         /* transmit queue limit, packets */
    uint32_t latency_min, latency_max; /* for the stream SETUP */

    /* Transmit queue. The send path never waits for the Wi-Fi driver: a
     * packet it refuses (ENOMEM and friends: its queue is full) stays queued
     * and is retried on the next pass of the service loop, which keeps
     * serving the sockets (and the other members) meanwhile. Audio packets
     * rtpseq - txq_len .. rtpseq - 1 are in the backlog, not yet sent;
     * rtxq holds the sequence numbers of resends not yet sent. */
    uint16_t txq_len;
    uint16_t rtxq[RTXQ_CAP];
    uint16_t rtxq_head, rtxq_len;
    struct sockaddr_in rtx_addr; /* where resend requests come from */
    int64_t last_service_us;     /* last time the sockets were looked at */

    /* Stream statistics, logged every 10 s while streaming. */
    uint32_t st_sent;       /* audio packets made */
    uint32_t st_late;       /* sent after waiting in the transmit queue */
    uint32_t st_txq_full;   /* sends refused because the Wi-Fi queue was full */
    uint32_t st_capped;     /* sends held back by the cap on audio in the driver */
    uint32_t st_txq_drop;   /* dropped from a full transmit queue */
    uint32_t st_txq_max;    /* deepest the transmit queue got */
    uint32_t st_send_fail;  /* other send errors (packet dropped) */
    uint32_t st_rtx_req, st_rtx_pkts, st_rtx_miss; /* requests, packets asked, too old */
    uint32_t st_rtx_sent, st_rtx_fail; /* resends sent; lost to overflow or errors */
    uint32_t st_rtx_not_kept;          /* "not kept" answers sent */
    uint32_t st_sync_fail, st_timing_fail;
    uint32_t st_timing_req;               /* timing requests received */
    /* Timing requests: the longest a request can have waited in our socket
     * before it was read (an upper bound), total and while congested. */
    int64_t st_twait_max_us, st_twait_cong_max_us;
    uint32_t st_treq_cong;                /* of the requests, while congested */
    uint32_t st_fb_sent, st_fb_answered;  /* keep-alives */
    int64_t st_max_silent_us;             /* longest wait for an RTSP answer */
    int64_t st_max_stall_us; /* longest time the sockets went unserviced */
    int st_last_errno;
    int64_t next_stats_us;
    int64_t next_sync_us;
    int64_t next_feedback_us;

    int16_t pending[AP_SENDER_FRAMES_PER_PACKET * 2];
    size_t pending_frames;

    backlog_entry_t *backlog;
    uint32_t backlog_n;  /* entries */
    uint32_t pkt_count;  /* packets made in this stream: indexes the backlog */
    uint8_t resp_buf[RESP_CAP];
    uint8_t event_buf[4096];
};

/* ---------------------------------------------------------------- clock */

static uint64_t ntp_now(void)
{
    /* Any steady clock works: the receiver only relates our timing replies to
     * our sync packets, both of which come from this clock. */
    int64_t us = ap_now_us();
    uint64_t sec = (uint64_t)(us / 1000000) + NTP_EPOCH_OFFSET;
    uint64_t frac = ((uint64_t)(us % 1000000) << 32) / 1000000;
    return (sec << 32) | frac;
}

static uint64_t ntp2ts(uint64_t ntp, uint32_t rate)
{
    return ((ntp >> 16) * rate) >> 16;
}

static uint64_t ts2ntp(uint64_t ts, uint32_t rate)
{
    return ((ts << 16) / rate) << 16;
}

static uint32_t rtptime(const ap_sender_t *s)
{
    return (uint32_t)(s->head_ts - s->start_ts + s->lead);
}

static void put_be16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = (uint8_t)v; }
static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24; p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static uint16_t get_be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }

/* ---------------------------------------------------------------- UDP */

static int udp_bind(uint16_t *port_out)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    socklen_t len = sizeof(addr);
    getsockname(fd, (struct sockaddr *)&addr, &len);
    *port_out = ntohs(addr.sin_port);
    return fd;
}

#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0
#endif

/* A test stall (ap_sender_stall): every UDP send is refused until then. */
static volatile uint32_t s_stall_until_ms;
static volatile bool s_stall_on;

void ap_sender_stall(int ms)
{
    s_stall_until_ms = now_ms() + (uint32_t)ms;
    s_stall_on = ms > 0;
}

static bool stalled(void)
{
    if (s_stall_on && (int32_t)(s_stall_until_ms - now_ms()) > 0) {
        return true;
    }
    s_stall_on = false;
    return false;
}

/* One attempt, never waits: 0, or the errno. */
static int udp_send(int fd, const struct sockaddr_in *addr, const void *data, size_t len)
{
    if (stalled()) {
        return ENOMEM; /* as the Wi-Fi driver's full queue */
    }
    if (AP_SENDTO(fd, data, len, MSG_DONTWAIT, (const struct sockaddr *)addr, sizeof(*addr)) >= 0) {
        return 0;
    }
    return errno ? errno : EIO;
}

static int udp_send_to(int fd, const char *ip, uint16_t port, const void *data, size_t len)
{
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, ip, &addr.sin_addr);
    return udp_send(fd, &addr, data, len);
}

/* The Wi-Fi driver's transmit queue is full (lwIP reports ENOMEM): the
 * packet can go out a little later. Audio is sent 2.5 s ahead of playback,
 * so it waits in our queue rather than holding up the loop. */
static bool tx_queue_full(int err)
{
    bool full = err == ENOMEM || err == EAGAIN || err == ENOBUFS
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
                || err == EWOULDBLOCK
#endif
        ;
    if (full) {
        note_refused();
    }
    return full;
}

/* ---------------------------------------------------------------- liveness */

static void heard(ap_sender_t *s) { s->last_heard_us = ap_now_us(); }

/* An RTSP answer arrived; async: to a request we did not wait for. */
static void answered(ap_sender_t *s, bool async)
{
    heard(s);
    s->silent_us = s->silent_clear_us = 0;
    if (async && s->outstanding > 0) {
        s->outstanding--;
    }
}

static void keepalive_reset(ap_sender_t *s)
{
    s->outstanding = 0;
    s->quiet_granted = false;
    s->silent_us = s->silent_clear_us = 0;
    s->live_last_us = 0;
    s->last_heard_us = ap_now_us();
}

/* Ages the session by the serviced time since the last pass. Returns a
 * reason if the receiver is to be given up, else NULL. */
static const char *liveness(ap_sender_t *s, int64_t now)
{
    int64_t dt = s->live_last_us ? now - s->live_last_us : 0;
    s->live_last_us = now;
    if (dt < 0) {
        dt = 0;
    } else if (dt > LIVE_STEP_MAX_US) {
        dt = LIVE_STEP_MAX_US; /* the caller stalled: not the receiver's fault */
    }
    s->silent_us += dt;
    if (!congested()) {
        s->silent_clear_us += dt;
    }
    if (s->silent_us > s->st_max_silent_us) {
        s->st_max_silent_us = s->silent_us;
    }
    bool deaf = now - s->last_heard_us > LIVE_HEARD_US;
    if (s->silent_us > LIVE_MAX_US) {
        return "no answer for 60 s";
    }
    if (deaf && s->silent_clear_us > LIVE_SILENT_US) {
        return "no answer for 10 s and nothing else heard";
    }
    if (deaf && s->silent_us > LIVE_DEAF_MAX_US) {
        return "no answer for 30 s (congested) and nothing else heard";
    }
    return NULL;
}

/* Before an RTSP write: if the driver has been refusing sends, hold every
 * member's audio back for a moment so the TCP segment finds room (see
 * RTSP_QUIET_MS). Serves this member's sockets meanwhile. */
static void service_aux(ap_sender_t *s, int timeout_ms);

static bool rtsp_quiet_wait(ap_sender_t *s)
{
    if (!congested()) {
        return false;
    }
    s_quiet_until_ms = now_ms() + RTSP_QUIET_MS;
    while (tx_quiet()) {
        service_aux(s, 5);
    }
    return true;
}

static int64_t quiet_left_us(void) { return (int64_t)quiet_left_ms() * 1000; }

/* Room in lwIP's send buffer (5.7 KB) for another request. Requests stuck
 * behind a full Wi-Fi queue pile up there, and once it is full a blocking
 * send() would stop the stream. lwIP reports a socket writable while more
 * than about half the buffer is free, which fits any request we send while
 * streaming. */
static bool rtsp_writable(const ap_sender_t *s)
{
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(s->rtsp.fd, &wfds);
    struct timeval tv = {0, 0};
    return select(s->rtsp.fd + 1, NULL, &wfds, NULL, &tv) > 0;
}

/* ---------------------------------------------------------------- RTSP */

static void service_aux(ap_sender_t *s, int timeout_ms);

typedef struct {
    int status;
    const uint8_t *body;
    size_t body_len;
} rtsp_resp_t;

/* Send a request on the main connection and wait for its response.
 * extra_headers: zero or more "Name: value\r\n" lines. */
static int request_(ap_sender_t *s, const char *method, const char *uri, const char *protocol,
                    const char *user_agent, const char *extra_headers, const char *content_type,
                    const uint8_t *body, size_t body_len, rtsp_resp_t *resp);

/* Times every request: a slow answer stalls the audio. */
static int request(ap_sender_t *s, const char *method, const char *uri, const char *protocol,
                   const char *user_agent, const char *extra_headers, const char *content_type,
                   const uint8_t *body, size_t body_len, rtsp_resp_t *resp)
{
    int64_t t0 = ap_now_us();
    int rc = request_(s, method, uri, protocol, user_agent, extra_headers, content_type, body,
                      body_len, resp);
    int64_t ms = (ap_now_us() - t0) / 1000;
    if (ms > 200) {
        AP_LOGW(TAG, "%s %s took %lld ms", method, uri, (long long)ms);
    }
    return rc;
}

static int request_(ap_sender_t *s, const char *method, const char *uri, const char *protocol,
                    const char *user_agent, const char *extra_headers, const char *content_type,
                    const uint8_t *body, size_t body_len, rtsp_resp_t *resp)
{
    char head[1024];
    int n;
    int cseq = -1;

    if (strcmp(protocol, "RTSP/1.0") == 0) {
        cseq = s->cseq++;
        n = snprintf(head, sizeof(head),
                     "%s %s %s\r\n"
                     "CSeq: %d\r\n"
                     "User-Agent: %s\r\n"
                     "DACP-ID: %s\r\n"
                     "Active-Remote: %u\r\n"
                     "Client-Instance: %s\r\n"
                     "%s",
                     method, uri, protocol, cseq, user_agent, s->dacp_id,
                     (unsigned)s->active_remote, s->dacp_id, extra_headers ? extra_headers : "");
    } else {
        n = snprintf(head, sizeof(head),
                     "%s %s %s\r\n"
                     "User-Agent: %s\r\n"
                     "Connection: keep-alive\r\n"
                     "%s",
                     method, uri, protocol, user_agent, extra_headers ? extra_headers : "");
    }
    if (content_type) {
        n += snprintf(head + n, sizeof(head) - (size_t)n, "Content-Type: %s\r\n", content_type);
    }
    n += snprintf(head + n, sizeof(head) - (size_t)n, "Content-Length: %u\r\n\r\n",
                  (unsigned)body_len);
    if (n >= (int)sizeof(head)) {
        return -1;
    }

    AP_LOGD(TAG, "> %s %s (%u bytes)", method, uri, (unsigned)body_len);
#ifndef ESP_PLATFORM
    if (getenv("AP_DUMP") && body_len) {
        char path[256];
        snprintf(path, sizeof(path), "%s/req_%d.bin", getenv("AP_DUMP"), cseq);
        FILE *f = fopen(path, "wb");
        if (f) {
            fwrite(body, 1, body_len, f);
            fclose(f);
        }
    }
#endif
    /* periodic() holds audio back itself before a keep-alive. */
    bool waited = !s->quiet_granted && rtsp_quiet_wait(s);
    s->quiet_granted = false;
    int sent = ap_conn_send(&s->rtsp, head, (size_t)n) != 0 ||
                       (body_len && ap_conn_send(&s->rtsp, body, body_len) != 0)
                   ? -1
                   : 0;
    if (waited) {
        s_quiet_until_ms = now_ms(); /* written (lwIP has tried to send it): audio resumes */
    }
    if (sent != 0) {
        AP_LOGE(TAG, "send %s failed", method);
        return -1;
    }
    if (s->send_only) {
        s->outstanding++;
        return 0;
    }

    int64_t deadline = ap_now_us() + 5000000;
    for (;;) {
        ap_msg_t msg;
        /* The receiver may wait for timing replies or event channel answers
         * before it responds here, so keep serving those sockets. */
        int rc = ap_conn_read_message(&s->rtsp, s->resp_buf, sizeof(s->resp_buf), &msg, 10);
        if (rc == 1 && ap_now_us() < deadline) {
            service_aux(s, 10);
            continue;
        }
        if (rc != 0) {
            AP_LOGE(TAG, "%s %s: no response (%d)", method, uri, rc);
            return -1;
        }
        bool ours = !(cseq >= 0 && msg.cseq >= 0 && msg.cseq != cseq);
        answered(s, !ours); /* the receiver is answering */
        if (!ours) {
            AP_LOGD(TAG, "skipping response for CSeq %d", msg.cseq); /* e.g. a keep-alive's */
            continue;
        }
        AP_LOGD(TAG, "< %s (%u bytes)", msg.start_line, (unsigned)msg.body_len);
#ifndef ESP_PLATFORM
        if (getenv("AP_DUMP") && msg.body_len) {
            char path[256];
            snprintf(path, sizeof(path), "%s/resp_%d.bin", getenv("AP_DUMP"), cseq);
            FILE *f = fopen(path, "wb");
            if (f) {
                fwrite(msg.body, 1, msg.body_len, f);
                fclose(f);
            }
        }
#endif
        if (resp) {
            resp->status = msg.status;
            resp->body = msg.body;
            resp->body_len = msg.body_len;
        }
        if (msg.status != 200) {
            AP_LOGE(TAG, "%s %s -> %s", method, uri, msg.start_line);
            return -1;
        }
        return 0;
    }
}

static int rtsp(ap_sender_t *s, const char *method, const char *uri, const char *headers,
                const char *content_type, const uint8_t *body, size_t len, rtsp_resp_t *resp)
{
    char default_uri[64];
    if (!uri) {
        snprintf(default_uri, sizeof(default_uri), "rtsp://%s/%u", s->local_ip,
                 (unsigned)s->session_id);
        uri = default_uri;
    }
    return request(s, method, uri, "RTSP/1.0", USER_AGENT_RTSP, headers, content_type, body, len,
                   resp);
}

/* A request whose answer we don't wait for: the group loop reads it (and
 * counts it as a sign of life). Used while streaming, where waiting would
 * stop audio for every member: OfficePod has taken 1.4 s to answer a
 * SET_PARAMETER, and the stream skipped ahead each time. */
static int rtsp_async(ap_sender_t *s, const char *headers, const char *content_type,
                      const uint8_t *body, size_t len)
{
    if (!rtsp_writable(s)) {
        /* Lost, not queued: the callers send these again on the next change
         * or track. -1 here does not mean the session failed. */
        AP_LOGW(TAG, "%s: send buffer full (%d requests unanswered), SET_PARAMETER skipped",
                s->remote_ip, s->outstanding);
        return -1;
    }
    s->send_only = true;
    int rc = rtsp(s, "SET_PARAMETER", NULL, headers, content_type, body, len, NULL);
    s->send_only = false;
    return rc;
}

/* ---------------------------------------------------------------- pairing */

#define PAIR_HEADERS "X-Apple-HKP: 4\r\n"

static int pair_transient(ap_sender_t *s)
{
    uint8_t tlv_buf[1024];
    tlv8_writer_t w;
    rtsp_resp_t resp;

    if (request(s, "POST", "/pair-pin-start", "HTTP/1.1", USER_AGENT_PAIR, PAIR_HEADERS,
                "application/octet-stream", NULL, 0, &resp) != 0) {
        return -1;
    }

    /* M1: method 0 (pair-setup), state 1, flags: transient */
    tlv8_writer_init(&w, tlv_buf, sizeof(tlv_buf));
    tlv8_add_u8(&w, TLV_METHOD, 0);
    tlv8_add_u8(&w, TLV_STATE, 1);
    tlv8_add_u8(&w, TLV_FLAGS, 0x10);
    if (request(s, "POST", "/pair-setup", "HTTP/1.1", USER_AGENT_PAIR, PAIR_HEADERS,
                "application/octet-stream", tlv_buf, w.len, &resp) != 0) {
        return -1;
    }

    /* M2: salt and B */
    uint8_t salt[16], server_pub[SRP_PRIME_BYTES], err;
    size_t salt_len = 0, pub_len = 0, err_len;
    if (tlv8_get(resp.body, resp.body_len, TLV_ERROR, &err, 1, &err_len)) {
        AP_LOGE(TAG, "pair-setup M2 error %u (is speaker access restricted?)", err);
        return -1;
    }
    if (!tlv8_get(resp.body, resp.body_len, TLV_SALT, salt, sizeof(salt), &salt_len) ||
        !tlv8_get(resp.body, resp.body_len, TLV_PUBLIC_KEY, server_pub, sizeof(server_pub),
                  &pub_len)) {
        AP_LOGE(TAG, "pair-setup M2 missing salt/public key");
        return -1;
    }

    uint8_t a[32];
    ap_random(a, sizeof(a));
    srp_client_result_t *srp = malloc(sizeof(*srp));
    if (!srp) {
        return -1;
    }
    int64_t t0 = ap_now_us();
    int rc = srp_client_compute("Pair-Setup", TRANSIENT_PIN, a, sizeof(a), salt, salt_len,
                                server_pub, pub_len, srp);
    memset(a, 0, sizeof(a));
    AP_LOGI(TAG, "SRP computed in %d ms", (int)((ap_now_us() - t0) / 1000));
    if (rc != 0) {
        free(srp);
        return -1;
    }

    /* M3: A and M1 */
    tlv8_writer_init(&w, tlv_buf, sizeof(tlv_buf));
    tlv8_add_u8(&w, TLV_STATE, 3);
    tlv8_add(&w, TLV_PUBLIC_KEY, srp->pub_a, srp->pub_a_len);
    tlv8_add(&w, TLV_PROOF, srp->proof, sizeof(srp->proof));
    if (w.overflow ||
        request(s, "POST", "/pair-setup", "HTTP/1.1", USER_AGENT_PAIR, PAIR_HEADERS,
                "application/octet-stream", tlv_buf, w.len, &resp) != 0) {
        free(srp);
        return -1;
    }

    /* M4: server proof */
    uint8_t m2[64];
    size_t m2_len = 0;
    if (tlv8_get(resp.body, resp.body_len, TLV_ERROR, &err, 1, &err_len)) {
        AP_LOGE(TAG, "pair-setup M4 error %u (SRP proof rejected)", err);
        free(srp);
        return -1;
    }
    if (tlv8_get(resp.body, resp.body_len, TLV_PROOF, m2, sizeof(m2), &m2_len) &&
        (m2_len != 64 || memcmp(m2, srp->expected_server_proof, 64) != 0)) {
        AP_LOGE(TAG, "pair-setup M4 server proof mismatch");
        free(srp);
        return -1;
    }

    memcpy(s->srp_key, srp->session_key, 64);
    free(srp);

    uint8_t out_key[32], in_key[32];
    ap_hkdf_sha512("Control-Salt", "Control-Write-Encryption-Key", s->srp_key, 64, out_key);
    ap_hkdf_sha512("Control-Salt", "Control-Read-Encryption-Key", s->srp_key, 64, in_key);
    ap_conn_enable_encryption(&s->rtsp, out_key, in_key);
    memset(out_key, 0, sizeof(out_key));
    memset(in_key, 0, sizeof(in_key));
    AP_LOGI(TAG, "transient pairing done, control channel encrypted");
    return 0;
}

/* ---------------------------------------------------------------- setup */

static void uuid_string(char out[37])
{
    uint8_t b[16];
    ap_random(b, sizeof(b));
    b[6] = (b[6] & 0x0F) | 0x40;
    b[8] = (b[8] & 0x3F) | 0x80;
    snprintf(out, 37,
             "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", b[0], b[1],
             b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14],
             b[15]);
}

static int setup_session(ap_sender_t *s, uint16_t *event_port)
{
    uint8_t body[1024];
    bplist_writer_t w;
    bplist_dict_builder_t d = {0};
    char uuid[37];
    uuid_string(uuid);

    bplist_writer_init(&w, body, sizeof(body));
    bplist_dict_put(&w, &d, "deviceID", bplist_add_string(&w, s->device_id));
    bplist_dict_put(&w, &d, "sessionUUID", bplist_add_string(&w, uuid));
    bplist_dict_put(&w, &d, "timingPort", bplist_add_int(&w, s->timing_port));
    bplist_dict_put(&w, &d, "timingProtocol", bplist_add_string(&w, "NTP"));
    bplist_dict_put(&w, &d, "isMultiSelectAirPlay", bplist_add_bool(&w, true));
    bplist_dict_put(&w, &d, "groupContainsGroupLeader", bplist_add_bool(&w, false));
    bplist_dict_put(&w, &d, "macAddress", bplist_add_string(&w, s->device_id));
    bplist_dict_put(&w, &d, "model", bplist_add_string(&w, "Vyknoll1,1"));
    bplist_dict_put(&w, &d, "name", bplist_add_string(&w, s->name));
    bplist_dict_put(&w, &d, "senderSupportsRelay", bplist_add_bool(&w, false));
    bplist_dict_put(&w, &d, "sourceVersion", bplist_add_string(&w, "690.7.1"));
    bplist_dict_put(&w, &d, "statsCollectionEnabled", bplist_add_bool(&w, false));
    size_t len = bplist_finish(&w, bplist_dict_add(&w, &d));
    if (len == 0) {
        AP_LOGE(TAG, "SETUP plist too big");
        return -1;
    }

    rtsp_resp_t resp;
    if (rtsp(s, "SETUP", NULL, NULL, "application/x-apple-binary-plist", body, len, &resp) != 0) {
        return -1;
    }
    bplist_reader_t r;
    int64_t port = 0;
    if (!bplist_reader_init(&r, resp.body, resp.body_len) ||
        !bplist_get_int(&r, bplist_dict_get(&r, (int64_t)r.top, "eventPort"), &port)) {
        AP_LOGE(TAG, "SETUP response without eventPort");
        return -1;
    }
    *event_port = (uint16_t)port;
    return 0;
}

static int open_event_channel(ap_sender_t *s, uint16_t port)
{
    for (int attempt = 0; attempt < 5; attempt++) {
        if (ap_conn_open(&s->events, s->remote_ip, port, 2000) == 0) {
            uint8_t out_key[32], in_key[32];
            /* Directions are swapped relative to the control channel: we
             * write with the "Read" key (see pyatv airplayv2.setup_channel). */
            ap_hkdf_sha512("Events-Salt", "Events-Read-Encryption-Key", s->srp_key, 64, out_key);
            ap_hkdf_sha512("Events-Salt", "Events-Write-Encryption-Key", s->srp_key, 64, in_key);
            ap_conn_enable_encryption(&s->events, out_key, in_key);
            AP_LOGI(TAG, "event channel open on port %u", port);
            return 0;
        }
        usleep(500 * 1000);
    }
    AP_LOGE(TAG, "event channel connect failed");
    return -1;
}

static int setup_stream(ap_sender_t *s)
{
    uint8_t body[1024];
    bplist_writer_t w;
    bplist_dict_builder_t st = {0}, root = {0};

    ap_random(s->shk, sizeof(s->shk));
    s->audio_counter = 0;

    bplist_writer_init(&w, body, sizeof(body));
    /* PCM 44100/16/2 (ct 1), or ALAC 44100/16/2 (ct 2) as OwnTone sends it
     * (src/outputs/airplay.c, the only difference from PCM). */
    bplist_dict_put(&w, &st, "audioFormat", bplist_add_int(&w, s->alac ? 0x40000 : 0x800));
    bplist_dict_put(&w, &st, "audioMode", bplist_add_string(&w, "default"));
    bplist_dict_put(&w, &st, "controlPort", bplist_add_int(&w, s->control_port));
    bplist_dict_put(&w, &st, "ct", bplist_add_int(&w, s->alac ? 2 : 1));
    bplist_dict_put(&w, &st, "isMedia", bplist_add_bool(&w, true));
    bplist_dict_put(&w, &st, "latencyMax", bplist_add_int(&w, s->latency_max));
    bplist_dict_put(&w, &st, "latencyMin", bplist_add_int(&w, s->latency_min));
    bplist_dict_put(&w, &st, "shk", bplist_add_data(&w, s->shk, sizeof(s->shk)));
    bplist_dict_put(&w, &st, "spf", bplist_add_int(&w, AP_SENDER_FRAMES_PER_PACKET));
    bplist_dict_put(&w, &st, "sr", bplist_add_int(&w, AP_SENDER_SAMPLE_RATE));
    bplist_dict_put(&w, &st, "type", bplist_add_int(&w, 0x60)); /* realtime */
    bplist_dict_put(&w, &st, "supportsDynamicStreamID", bplist_add_bool(&w, false));
    bplist_dict_put(&w, &st, "streamConnectionID", bplist_add_int(&w, s->session_id));
    int stream = bplist_dict_add(&w, &st);
    int streams = bplist_add_array(&w, &stream, 1);
    bplist_dict_put(&w, &root, "streams", streams);
    size_t len = bplist_finish(&w, bplist_dict_add(&w, &root));
    if (len == 0) {
        AP_LOGE(TAG, "stream SETUP plist too big");
        return -1;
    }

    rtsp_resp_t resp;
    if (rtsp(s, "SETUP", NULL, NULL, "application/x-apple-binary-plist", body, len, &resp) != 0) {
        return -1;
    }
    bplist_reader_t r;
    int64_t data_port = 0, control_port = 0;
    if (!bplist_reader_init(&r, resp.body, resp.body_len)) {
        AP_LOGE(TAG, "stream SETUP: bad plist");
        return -1;
    }
    int64_t first = bplist_array_get(&r, bplist_dict_get(&r, (int64_t)r.top, "streams"), 0);
    if (!bplist_get_int(&r, bplist_dict_get(&r, first, "dataPort"), &data_port) ||
        !bplist_get_int(&r, bplist_dict_get(&r, first, "controlPort"), &control_port)) {
        AP_LOGE(TAG, "stream SETUP: missing ports");
        return -1;
    }
    s->remote_data_port = (uint16_t)data_port;
    s->remote_control_port = (uint16_t)control_port;
    AP_LOGI(TAG, "stream ready: data port %u, control port %u", s->remote_data_port,
            s->remote_control_port);
    return 0;
}

/* ---------------------------------------------------------------- service */

/* When the service loop last returned from select(), and the time before
 * that: a request found waiting by a select() that returned at once may
 * have arrived any time since the previous return. */
static int64_t s_sel_enter_us, s_sel_ret_us, s_sel_prev_ret_us;

static void select_returned(int64_t enter_us)
{
    s_sel_enter_us = enter_us;
    s_sel_prev_ret_us = s_sel_ret_us;
    s_sel_ret_us = ap_now_us();
}

/* Longest the datagram just read can have waited in its socket. */
static int64_t read_wait_bound_us(void)
{
    int64_t now = ap_now_us();
    bool at_once = s_sel_ret_us - s_sel_enter_us < 500;
    int64_t since = at_once && s_sel_prev_ret_us ? s_sel_prev_ret_us : s_sel_ret_us;
    return since ? now - since : 0;
}

/* Time in the Wi-Fi driver (ap_sender_tx_done): a timing reply or sync is
 * stamped when it is handed to lwIP; the next frame the driver finishes
 * from that port ends it. Audio from the data ports is counted in and out.
 * Written from the driver's task; only statistics depend on it. */
#define TXD_SLOTS 16
typedef struct {
    volatile uint16_t port;
    volatile int64_t sent_us;  /* waiting for its tx-done (0: none) */
    volatile int64_t max_us, sum_us, cong_max_us;
    volatile uint32_t n, lost;
} txd_slot_t;
static txd_slot_t s_txd[TXD_SLOTS];
static volatile uint16_t s_txd_data_ports[8];
static volatile uint32_t s_audio_in, s_audio_out, s_txd_calls;
static volatile uint32_t s_audio_flight_max;
static volatile bool s_txd_on;

static txd_slot_t *txd_slot(uint16_t port, bool make)
{
    for (int i = 0; i < TXD_SLOTS; i++) {
        if (s_txd[i].port == port) {
            return &s_txd[i];
        }
    }
    for (int i = 0; make && i < TXD_SLOTS; i++) {
        if (!s_txd[i].port) {
            s_txd[i].port = port;
            return &s_txd[i];
        }
    }
    return NULL;
}

static bool s_txd_cong_at_send[TXD_SLOTS];

static void txd_sent(uint16_t port)
{
    txd_slot_t *t = s_txd_on ? txd_slot(port, true) : NULL;
    if (t) {
        if (t->sent_us) {
            t->lost++; /* the previous one never reported */
        }
        s_txd_cong_at_send[t - s_txd] = congested();
        t->sent_us = ap_now_us();
    }
}

/* Audio in the driver is capped (ap_sender_set_tx_cap) so that what else
 * we send (timing replies, syncs, RTSP) is not queued behind up to 32
 * audio frames: on a slow link each one can take tens of ms. */
static volatile uint32_t s_audio_cap;
static volatile int64_t s_audio_out_us; /* last audio tx-done */
static volatile uint32_t s_audio_resyncs;

void ap_sender_set_tx_cap(unsigned frames) { s_audio_cap = frames; }

static bool audio_capped(void)
{
    uint32_t cap = s_audio_cap;
    if (!cap || !s_txd_on) {
        return false;
    }
    uint32_t in = s_audio_in, out = s_audio_out;
    if (in - out < cap) {
        return false;
    }
    /* A tx-done that never came would hold audio back for good: after
     * 200 ms with none, count everything as gone. */
    if (ap_now_us() - s_audio_out_us > 200000) {
        s_audio_out = in;
        s_audio_out_us = ap_now_us();
        s_audio_resyncs++;
        return false;
    }
    return true;
}

static void txd_audio_sent(void)
{
    if (s_txd_on) {
        uint32_t f = ++s_audio_in - s_audio_out;
        if (f > s_audio_flight_max && f < 1000) {
            s_audio_flight_max = f;
        }
    }
}

void ap_sender_tx_done_stop(void)
{
    s_txd_on = false; /* the cap needs tx-done reports: off with them */
}

void ap_sender_tx_done(uint16_t src_port)
{
    s_txd_on = true;
    s_txd_calls++;
    if (!src_port) {
        return;
    }
    for (int i = 0; i < 8; i++) {
        if (s_txd_data_ports[i] == src_port) {
            s_audio_out++;
            s_audio_out_us = ap_now_us();
            return;
        }
    }
    txd_slot_t *t = txd_slot(src_port, false);
    if (t && t->sent_us) {
        int64_t d = ap_now_us() - t->sent_us;
        t->sent_us = 0;
        t->n++;
        t->sum_us += d;
        if (d > t->max_us) {
            t->max_us = d;
        }
        if (s_txd_cong_at_send[t - s_txd] && d > t->cong_max_us) {
            t->cong_max_us = d;
        }
    }
}

static void txd_watch_data_port(uint16_t port, bool on)
{
    for (int i = 0; i < 8; i++) {
        if (on ? !s_txd_data_ports[i] : s_txd_data_ports[i] == port) {
            s_txd_data_ports[i] = on ? port : 0;
            return;
        }
    }
}

/* "timing reply in driver avg/max (max while congested), n" for the stats
 * line, and resets the window. */
static void txd_report(uint16_t port, char *out, size_t cap)
{
    txd_slot_t *t = txd_slot(port, false);
    if (!t || !t->n) {
        snprintf(out, cap, "-");
        return;
    }
    snprintf(out, cap, "%u/%u ms (congested %u), %u, %u unmatched",
             (unsigned)(t->sum_us / t->n / 1000), (unsigned)(t->max_us / 1000),
             (unsigned)(t->cong_max_us / 1000), (unsigned)t->n, (unsigned)t->lost);
    t->n = t->lost = 0;
    t->sum_us = t->max_us = t->cong_max_us = 0;
}

#ifdef AP_SENDER_PROBE
/* Clock probes (ap_send AP_SYNC_WRAP, AP_SYNC_LATE, AP_TIMING_LATE): from
 * `from_s` seconds into the stream, sync packets carry the position of
 * late_ms ago (as if they had waited that long in the driver's queue), and
 * timing replies a transmit time late_ms early (likewise). AP_SYNC_WRAP=1
 * brings back the 32-bit start_ts (sync NTP 70 years off), for comparison. */
int ap_probe_sync_wrap;
int ap_probe_sync_late_ms, ap_probe_timing_late_ms;
/* AP_TIMING_HOLD=<ms>[,<from_s>]: timing replies keep their true stamps but
 * are sent ms later (a reply stuck in the driver). One held at a time. */
int ap_probe_timing_hold_ms;
double ap_probe_late_from_s;

static bool probe_late_active(const ap_sender_t *s)
{
    return s->frames_sent >= (uint64_t)(ap_probe_late_from_s * AP_SENDER_SAMPLE_RATE);
}
#endif

static void handle_timing(ap_sender_t *s)
{
    uint8_t req[128];
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    ssize_t n = recvfrom(s->timing_fd, req, sizeof(req), 0, (struct sockaddr *)&from, &flen);
    if (n < 32) {
        return;
    }
    uint64_t now = ntp_now(); /* first: a late stamp is an offset error */
    int64_t wait = read_wait_bound_us();
    heard(s);
    s->st_timing_req++;
    if (wait > s->st_twait_max_us) {
        s->st_twait_max_us = wait;
    }
    if (congested()) {
        s->st_treq_cong++;
        if (wait > s->st_twait_cong_max_us) {
            s->st_twait_cong_max_us = wait;
        }
    }
    uint8_t resp[32] = {0};
    resp[0] = req[0];
    resp[1] = 0x53 | 0x80;
    put_be16(resp + 2, 7);
    /* reference time = their send time */
    memcpy(resp + 8, req + 24, 8);
    put_be32(resp + 16, (uint32_t)(now >> 32));
    put_be32(resp + 20, (uint32_t)now);
#ifdef AP_SENDER_PROBE
    if (ap_probe_timing_late_ms && probe_late_active(s)) {
        now -= ((uint64_t)ap_probe_timing_late_ms << 32) / 1000;
    }
#endif
    put_be32(resp + 24, (uint32_t)(now >> 32));
    put_be32(resp + 28, (uint32_t)now);
#ifdef AP_SENDER_PROBE
    if (ap_probe_timing_hold_ms && probe_late_active(s)) {
        memcpy(s->held_reply, resp, sizeof(resp));
        s->held_to = from;
        s->held_due_us = ap_now_us() + (int64_t)ap_probe_timing_hold_ms * 1000;
        return;
    }
#endif
    /* Not queued: a late reply would carry a stale time. The receiver asks
     * again. */
    int err = udp_send(s->timing_fd, &from, resp, sizeof(resp));
    if (err != 0) {
        tx_queue_full(err); /* counts as congestion */
        s->st_timing_fail++;
    } else {
        txd_sent(s->timing_port);
    }
}

/* The backlog slot of seq, made `back` packets ago (1: the latest), or
 * NULL if that is further back than the backlog goes. */
static backlog_entry_t *backlog_slot(ap_sender_t *s, uint16_t seq)
{
    uint32_t back = (uint16_t)(s->rtpseq - seq);
    if (back == 0 || back > s->backlog_n || back > s->pkt_count) {
        return NULL;
    }
    return &s->backlog[(s->pkt_count - back) % s->backlog_n];
}

static backlog_entry_t *backlog_get(ap_sender_t *s, uint16_t seq)
{
    backlog_entry_t *e = backlog_slot(s, seq);
    return e && e->valid && e->seq == seq ? e : NULL;
}

#ifdef AP_SENDER_PROBE
/* Host-only experiment (ap_send AP_WITHHOLD, see tools/host_sender/main.c):
 * one packet in every `every` is never sent and its resends are refused;
 * each request for it is logged with its age. A receiver asks for a
 * missing packet until shortly before it plays, so the age of the last
 * request shows how far ahead the receiver really holds audio (it should
 * grow with the lead). */
int ap_probe_withhold_every;
/* AP_MAX_BACK=<n>: resends of packets more than n back are refused, as if
 * no longer kept (exercises the "not kept" reply). */
int ap_probe_max_back;
/* AP_WITHHOLD_REPLY=1: withheld packets get the "not kept" answer. */
int ap_probe_withhold_reply;

typedef struct {
    ap_sender_t *s;
    uint16_t seq;
    int64_t made_us, first_us, last_us;
    int asks;
} probe_t;
static probe_t s_probes[8];
static unsigned s_probe_next;

static void probe_report(const probe_t *p)
{
    if (!p->s) {
        return;
    }
    if (p->asks) {
        AP_LOGI(TAG, "probe %s seq %u: %d requests, first %lld ms, last %lld ms after it was made "
                     "(lead %u ms)",
                p->s->remote_ip, p->seq, p->asks, (long long)((p->first_us - p->made_us) / 1000),
                (long long)((p->last_us - p->made_us) / 1000), (unsigned)ap_sender_lead_ms(p->s));
    } else {
        AP_LOGI(TAG, "probe %s seq %u: never requested", p->s->remote_ip, p->seq);
    }
}

static bool probe_withhold(ap_sender_t *s, backlog_entry_t *e)
{
    int every = ap_probe_withhold_every;
    if (every <= 0 || s->txq_len || s->pkt_count % (uint32_t)every != (uint32_t)every / 2) {
        return false;
    }
    probe_t *p = &s_probes[s_probe_next++ % 8];
    probe_report(p);
    *p = (probe_t){.s = s, .seq = e->seq, .made_us = ap_now_us()};
    e->valid = false;
    return true;
}

static bool probe_asked(ap_sender_t *s, uint16_t seq)
{
    for (int i = 0; i < 8; i++) {
        probe_t *p = &s_probes[i];
        if (p->s == s && p->seq == seq) {
            p->last_us = ap_now_us();
            if (!p->asks++) {
                p->first_us = p->last_us;
            }
            return true;
        }
    }
    return false;
}

/* Logs the probes still open (call before destroying the senders). */
void ap_probe_report_all(void)
{
    for (int i = 0; i < 8; i++) {
        probe_report(&s_probes[(s_probe_next + i) % 8]);
        s_probes[(s_probe_next + i) % 8].s = NULL;
    }
}

int ap_sender_lead_ms(const ap_sender_t *s);

#endif

/* The answer to a resend request for a packet we no longer have, as iOS
 * sends it (OwnTone, outputs/airplay.c packets_resend): 80 d6 00 01, the
 * sequence number, 00 00. Without it a HomePod may ask for that packet
 * again every 100 ms until the next FLUSH (section 6 of
 * documents/airplay-buffering.md); with it, it asks once. Not queued: if the
 * driver refuses it, or an RTSP write's quiet holds UDP back, the next
 * request gets another. */
static void send_not_kept(ap_sender_t *s, uint16_t seq)
{
    if (tx_quiet()) {
        return;
    }
    uint8_t p[8] = {0x80, 0xD6, 0x00, 0x01, (uint8_t)(seq >> 8), (uint8_t)seq, 0, 0};
    int err = udp_send(s->control_fd, &s->rtx_addr, p, sizeof(p));
    if (err) {
        tx_queue_full(err); /* counts as congestion */
    } else {
        s->st_rtx_not_kept++;
    }
}

/* Sends what is queued, oldest first: resends (they are due sooner), then
 * audio in order. Stops at the first send refused for a full Wi-Fi queue
 * and leaves the rest for the next pass; a packet that fails for any other
 * reason is dropped so it cannot block the queue. Returns how many audio
 * packets went out. Sends nothing while an RTSP write is waiting for room
 * (tx_quiet). */
static unsigned flush_tx(ap_sender_t *s)
{
    if (!s->connected || tx_quiet()) {
        return 0;
    }
    while (s->rtxq_len) {
        uint16_t seq = s->rtxq[s->rtxq_head];
        backlog_entry_t *e = backlog_get(s, seq);
        int err = 0;
        if (e) {
            uint8_t pkt[4 + PACKET_BYTES];
            pkt[0] = 0x80;
            pkt[1] = 0xD6;
            memcpy(pkt + 2, e->data + 2, 2);
            memcpy(pkt + 4, e->data, e->len);
            err = udp_send(s->control_fd, &s->rtx_addr, pkt, 4 + (size_t)e->len);
            if (tx_queue_full(err)) {
                s->st_txq_full++;
                return 0;
            }
        }
        if (!e) {
            send_not_kept(s, seq); /* aged out while queued */
        }
        if (!e || err) {
            s->st_rtx_fail++; /* overwritten while queued, or a hard error */
            if (err) {
                s->st_last_errno = err;
            }
        } else {
            s->st_rtx_sent++;
        }
        s->rtxq_head = (uint16_t)((s->rtxq_head + 1) % RTXQ_CAP);
        s->rtxq_len--;
    }
    if (!s->txq_len) {
        return 0;
    }
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(s->remote_data_port);
    inet_pton(AF_INET, s->remote_ip, &addr.sin_addr);
    unsigned sent = 0;
    while (s->txq_len) {
        if (audio_capped()) {
            s->st_capped++;
            break; /* enough audio in the driver: the rest waits here */
        }
        backlog_entry_t *e = backlog_get(s, (uint16_t)(s->rtpseq - s->txq_len));
        int err = e ? udp_send(s->data_fd, &addr, e->data, e->len) : EINVAL;
        if (tx_queue_full(err)) {
            s->st_txq_full++;
            break;
        }
        s->txq_len--;
        if (err) {
            s->st_send_fail++;
            s->st_last_errno = err;
        } else {
            sent++;
            txd_audio_sent();
        }
    }
    return sent;
}

static void handle_control(ap_sender_t *s)
{
    uint8_t req[64];
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    ssize_t n = recvfrom(s->control_fd, req, sizeof(req), 0, (struct sockaddr *)&from, &flen);
    if (n < 8 || (req[1] & 0x7F) != 0x55) {
        return;
    }
    heard(s);
    uint16_t lost = get_be16(req + 4);
    uint16_t count = get_be16(req + 6);
    AP_LOGD(TAG, "retransmit request: %u (+%u), %u back", lost, count,
            (unsigned)(uint16_t)(s->rtpseq - lost));
    s->st_rtx_req++;
    s->rtx_addr = from;
    for (uint16_t i = 0; i < count && i < 64; i++) {
        uint16_t seq = (uint16_t)(lost + i);
        bool kept = backlog_get(s, seq) != NULL;
#ifdef AP_SENDER_PROBE
        if (ap_probe_max_back && (uint16_t)(s->rtpseq - seq) > ap_probe_max_back) {
            kept = false;
        }
#endif
        if (!kept) {
#ifdef AP_SENDER_PROBE
            if (probe_asked(s, seq)) {
                if (ap_probe_withhold_reply) {
                    send_not_kept(s, seq);
                }
                continue; /* withheld on purpose */
            }
#endif
            if (s->st_rtx_miss == 0) {
                AP_LOGI(TAG, "%s: resend of %u (+%u) not kept: %u packets back, backlog %u",
                        s->remote_ip, lost, count, (unsigned)(uint16_t)(s->rtpseq - seq),
                        (unsigned)s->backlog_n);
            }
            s->st_rtx_miss++;
            send_not_kept(s, seq);
            continue;
        }
        s->st_rtx_pkts++;
        bool queued = false;
        for (uint16_t k = 0; k < s->rtxq_len && !queued; k++) {
            queued = s->rtxq[(s->rtxq_head + k) % RTXQ_CAP] == seq;
        }
        /* Still in the audio queue: it goes out with that, in order. */
        if (queued || (uint16_t)(s->rtpseq - seq) <= s->txq_len) {
            continue;
        }
        if (s->rtxq_len == RTXQ_CAP) { /* full: the oldest goes */
            s->rtxq_head = (uint16_t)((s->rtxq_head + 1) % RTXQ_CAP);
            s->rtxq_len--;
            s->st_rtx_fail++;
        }
        s->rtxq[(s->rtxq_head + s->rtxq_len) % RTXQ_CAP] = seq;
        s->rtxq_len++;
    }
    s->st_late += flush_tx(s);
}

static void handle_events(ap_sender_t *s)
{
    ap_msg_t msg;
    int rc;
    while ((rc = ap_conn_read_message(&s->events, s->event_buf, sizeof(s->event_buf), &msg, 0)) ==
           0) {
        heard(s);
        AP_LOGD(TAG, "event: %s", msg.start_line);
        char reply[256];
        int n = snprintf(reply, sizeof(reply),
                         "RTSP/1.0 200 OK\r\nContent-Length: 0\r\nAudio-Latency: 0\r\n");
        char cseq[16];
        if (ap_msg_header(&msg, "CSeq", cseq, sizeof(cseq))) {
            n += snprintf(reply + n, sizeof(reply) - (size_t)n, "CSeq: %s\r\n", cseq);
        }
        n += snprintf(reply + n, sizeof(reply) - (size_t)n, "\r\n");
        ap_conn_send(&s->events, reply, (size_t)n);
    }
    if (rc < 0) {
        /* Closed or broken: stop watching it so select() does not spin. */
        AP_LOGW(TAG, "event channel closed");
        ap_conn_close(&s->events);
    }
}

/* Serve timing, control and event sockets for up to timeout_ms. */
static void service_aux(ap_sender_t *s, int timeout_ms)
{
    fd_set rfds;
    FD_ZERO(&rfds);
    int maxfd = -1;
    int fds[3] = {s->timing_fd, s->control_fd, s->events.fd};
    for (int i = 0; i < 3; i++) {
        if (fds[i] >= 0) {
            FD_SET(fds[i], &rfds);
            if (fds[i] > maxfd) {
                maxfd = fds[i];
            }
        }
    }
    if (maxfd < 0) {
        usleep((useconds_t)timeout_ms * 1000);
        return;
    }
    struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    int64_t enter = ap_now_us();
    int rc = select(maxfd + 1, &rfds, NULL, NULL, &tv);
    select_returned(enter);
    if (rc <= 0) {
        return;
    }
    if (s->timing_fd >= 0 && FD_ISSET(s->timing_fd, &rfds)) {
        handle_timing(s);
    }
    if (s->control_fd >= 0 && FD_ISSET(s->control_fd, &rfds)) {
        handle_control(s);
    }
    if (s->events.fd >= 0 && FD_ISSET(s->events.fd, &rfds)) {
        handle_events(s);
    }
}

/* 0, or the errno (the caller tries again soon). */
static int send_sync(ap_sender_t *s)
{
    uint8_t pkt[20];
    uint64_t head = s->head_ts;
#ifdef AP_SENDER_PROBE
    if (ap_probe_sync_late_ms && probe_late_active(s)) {
        head -= (uint64_t)ap_probe_sync_late_ms * AP_SENDER_SAMPLE_RATE / 1000;
    }
#endif
    uint64_t ntp = ts2ntp(head, AP_SENDER_SAMPLE_RATE);
#ifdef AP_SENDER_PROBE
    if (ap_probe_sync_wrap) {
        ntp = ts2ntp((uint32_t)s->start_ts + (head - s->start_ts), AP_SENDER_SAMPLE_RATE);
    }
#endif
    uint32_t now = (uint32_t)(head - s->start_ts + s->lead);
    pkt[0] = s->first_sync ? 0x90 : 0x80;
    pkt[1] = 0xD4;
    put_be16(pkt + 2, 0x0007);
    put_be32(pkt + 4, now - s->lead);
    put_be32(pkt + 8, (uint32_t)(ntp >> 32));
    put_be32(pkt + 12, (uint32_t)ntp);
    put_be32(pkt + 16, now);
    int err = udp_send_to(s->control_fd, s->remote_ip, s->remote_control_port, pkt, sizeof(pkt));
    if (err == 0) {
        s->first_sync = false;
    } else {
        tx_queue_full(err); /* counts as congestion */
        s->st_sync_fail++;
    }
    return err;
}

/* Periodic work for one member: the stats line and sync packets. */
static void periodic(ap_sender_t *s, int64_t now)
{
    if (s->st_sent && now >= s->next_stats_us) {
        if (s->next_stats_us) {
            /* late: sent after waiting for room in the Wi-Fi queue; full:
             * sends it refused; drop: lost from our full queue (the receiver
             * asks again); too old: resends asked for that we no longer
             * have; not kept: answers saying so; stall: longest time the
             * sockets were not read. */
            AP_LOGI(TAG,
                    "%s: %u packets, %u late, %u full, queue max %u, %u dropped, "
                    "%u failed (errno %d); resends: %u requests, %u packets, %u sent, "
                    "%u failed, %u too old, %u not kept; sync fail %u, timing fail %u; max stall %u ms; "
                    "timing requests %u; keep-alives %u sent, %u answered, "
                    "longest without an answer %u ms; lead %u ms, queue cap %u",
                    s->remote_ip, (unsigned)s->st_sent, (unsigned)s->st_late,
                    (unsigned)s->st_txq_full, (unsigned)s->st_txq_max, (unsigned)s->st_txq_drop,
                    (unsigned)s->st_send_fail, s->st_last_errno, (unsigned)s->st_rtx_req,
                    (unsigned)(s->st_rtx_pkts + s->st_rtx_miss), (unsigned)s->st_rtx_sent,
                    (unsigned)s->st_rtx_fail, (unsigned)s->st_rtx_miss, (unsigned)s->st_rtx_not_kept,
                    (unsigned)s->st_sync_fail, (unsigned)s->st_timing_fail,
                    (unsigned)(s->st_max_stall_us / 1000), (unsigned)s->st_timing_req,
                    (unsigned)s->st_fb_sent, (unsigned)s->st_fb_answered,
                    (unsigned)(s->st_max_silent_us / 1000),
                    (unsigned)((uint64_t)s->lead * 1000 / AP_SENDER_SAMPLE_RATE),
                    (unsigned)s->txq_cap);
            /* Timing: how long requests can have waited for us (upper
             * bound) and replies sat in the Wi-Fi driver (when the app
             * reports tx-done); the receiver's clock offset is off by about
             * half their difference. */
            char txd[80];
            txd_report(s->timing_port, txd, sizeof(txd));
            uint32_t flight = s_audio_flight_max;
            s_audio_flight_max = s_audio_in - s_audio_out;
            AP_LOGI(TAG, "%s: timing: %u requests (%u congested), waited up to %u ms (congested %u); "
                         "replies in driver avg/max %s; audio in driver max %u, cap %u, "
                         "held by it %u, resyncs %u",
                    s->remote_ip, (unsigned)s->st_timing_req, (unsigned)s->st_treq_cong,
                    (unsigned)(s->st_twait_max_us / 1000), (unsigned)(s->st_twait_cong_max_us / 1000),
                    txd, s_txd_on ? (unsigned)flight : 0, (unsigned)s_audio_cap,
                    (unsigned)s->st_capped, (unsigned)s_audio_resyncs);
            s->st_capped = 0;
            s->st_twait_max_us = s->st_twait_cong_max_us = 0;
            s->st_treq_cong = 0;
            s->st_timing_req = s->st_fb_sent = s->st_fb_answered = 0;
            s->st_max_silent_us = s->silent_us;
            s->st_sent = s->st_late = s->st_txq_full = s->st_txq_drop = 0;
            s->st_txq_max = s->txq_len;
            s->st_send_fail = 0;
            s->st_rtx_req = s->st_rtx_pkts = s->st_rtx_miss = 0;
            s->st_rtx_sent = s->st_rtx_fail = s->st_rtx_not_kept = 0;
            s->st_sync_fail = s->st_timing_fail = 0;
            s->st_max_stall_us = 0;
            s->st_last_errno = 0;
        }
        s->next_stats_us = now + 10000000;
    }
#ifdef AP_SENDER_PROBE
    if (s->held_due_us && now >= s->held_due_us) {
        s->held_due_us = 0;
        udp_send(s->timing_fd, &s->held_to, s->held_reply, sizeof(s->held_reply));
    }
#endif
    if (s->remote_control_port && now >= s->next_sync_us && !tx_quiet()) {
        /* A sync refused by a full queue is tried again shortly (with the
         * time it is then sent at). */
        s->next_sync_us = now + (send_sync(s) == 0 ? 1000000 : 20000);
    }
}

/* The /feedback keep-alive and the check that the receiver is still there.
 * Sends no UDP, so service_group runs it for every member before anything
 * else goes out. Returns -1 if the session failed. */
static int keepalive(ap_sender_t *s, int64_t now)
{
    if (s->rtsp.fd < 0) {
        return 0;
    }
    const char *lost = liveness(s, now);
    if (lost) {
        AP_LOGW(TAG, "%s: %s (%d keep-alives unanswered)", s->remote_ip, lost, s->outstanding);
        return -1;
    }
    if (now >= s->next_feedback_us) {
        if (!rtsp_writable(s)) {
            /* lwIP's send buffer is half full of requests it could not send
             * yet: another would risk blocking the stream. */
            s->next_feedback_us = now + FEEDBACK_RETRY_US;
            return 0;
        }
        if (congested() && !s->quiet_granted) {
            /* Hold audio back first and write once the driver has had time
             * to free some room: near the end of the quiet, while nothing
             * else is sent yet (members writing at the same time all find
             * room). */
            s_quiet_until_ms = now_ms() + RTSP_QUIET_MS;
            s->quiet_granted = true;
            return 0;
        }
        if (s->quiet_granted && quiet_left_ms() > RTSP_QUIET_WRITE_MS) {
            return 0;
        }
        s->send_only = true;
        int rc = rtsp(s, "POST", "/feedback", NULL, NULL, NULL, 0, NULL);
        s->send_only = false;
        if (rc != 0) {
            AP_LOGW(TAG, "%s: feedback failed", s->remote_ip);
            return -1;
        }
        s->st_fb_sent++;
        /* Unanswered while congested: the request may be stuck in lwIP, and
         * the next write is what retries it. */
        s->next_feedback_us =
            now + (s->outstanding > 1 && congested() ? FEEDBACK_RETRY_US : FEEDBACK_US);
    }
    return 0;
}

static void drop_member(ap_sender_t *s)
{
    AP_LOGW(TAG, "%s: session lost", s->remote_ip);
    s->connected = false;
}

static size_t live_members(ap_sender_t *const *ss, size_t n)
{
    size_t live = 0;
    for (size_t i = 0; i < n; i++) {
        live += ss[i] && ss[i]->connected;
    }
    return live;
}

/* Wait until deadline_us, servicing every member's sockets and periodic
 * tasks. A member whose session fails is marked disconnected and skipped.
 * Returns the number of members still connected. */
static unsigned s_turn; /* which member flushes first (player thread only) */

static size_t service_group(ap_sender_t *const *ss, size_t n, int64_t deadline_us)
{
    for (;;) {
        int64_t now = ap_now_us();
        int64_t wait = deadline_us - now;
        if (wait < 0) {
            wait = 0;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        int maxfd = -1;
        /* Members share the Wi-Fi queue, and the first to flush takes every
         * slot it freed: take turns at going first, or on a congested link
         * one room gets all the airtime and the next none. */
        size_t first = n ? s_turn++ % n : 0;
        /* Every member's keep-alive first: those due after a quiet are all
         * written before any UDP goes out. */
        for (size_t j = 0; j < n; j++) {
            ap_sender_t *s = ss[(first + j) % n];
            if (s && s->connected && keepalive(s, now) != 0) {
                drop_member(s);
            }
        }
        for (size_t j = 0; j < n; j++) {
            ap_sender_t *s = ss[(first + j) % n];
            if (!s || !s->connected) {
                continue;
            }
            if (s->last_service_us && now - s->last_service_us > s->st_max_stall_us) {
                s->st_max_stall_us = now - s->last_service_us;
            }
            periodic(s, now);
            s->st_late += flush_tx(s);
            now = ap_now_us();
            int64_t until_sync = s->next_sync_us - now;
            if (tx_quiet() && until_sync < quiet_left_us()) {
                until_sync = quiet_left_us(); /* syncs wait for the quiet to end */
            }
            if (s->remote_control_port && until_sync < wait) {
                wait = until_sync < 0 ? 0 : until_sync;
            }
            /* A keep-alive waiting for its quiet is due near the end of it. */
            int64_t until_feedback = s->quiet_granted
                                         ? quiet_left_us() - RTSP_QUIET_WRITE_MS * 1000
                                         : s->next_feedback_us - now;
            if (s->rtsp.fd >= 0 && until_feedback < wait) {
                wait = until_feedback < 0 ? 0 : until_feedback;
            }
            /* Packets waiting for the Wi-Fi queue: look again soon. Not 0:
             * that would spin a core the decoder needs. */
            if ((s->txq_len || s->rtxq_len) && wait > TX_RETRY_US) {
                wait = TX_RETRY_US;
            }
            int fds[4] = {s->timing_fd, s->control_fd, s->events.fd, s->rtsp.fd};
            for (int k = 0; k < 4; k++) {
                if (fds[k] >= 0) {
                    FD_SET(fds[k], &rfds);
                    if (fds[k] > maxfd) {
                        maxfd = fds[k];
                    }
                }
            }
        }
        if (maxfd < 0) {
            return 0;
        }
        struct timeval tv = {(time_t)(wait / 1000000), (int)(wait % 1000000)};
        int64_t enter = ap_now_us();
        int rc = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        select_returned(enter);
        if (rc < 0 && errno != EINTR) {
            return 0;
        }
        int64_t served = ap_now_us();
        for (size_t i = 0; i < n; i++) {
            if (ss[i] && ss[i]->connected) {
                ss[i]->last_service_us = served;
            }
        }
        for (size_t i = 0; rc > 0 && i < n; i++) {
            ap_sender_t *s = ss[i];
            if (!s || !s->connected) {
                continue;
            }
            if (s->timing_fd >= 0 && FD_ISSET(s->timing_fd, &rfds)) {
                handle_timing(s);
            }
            if (s->control_fd >= 0 && FD_ISSET(s->control_fd, &rfds)) {
                handle_control(s);
            }
            if (s->events.fd >= 0 && FD_ISSET(s->events.fd, &rfds)) {
                handle_events(s);
            }
            if (s->rtsp.fd >= 0 && FD_ISSET(s->rtsp.fd, &rfds)) {
                /* Answers to keep-alives, or the receiver closing the
                 * connection. Every complete answer: those that came in the
                 * same read would otherwise wait in the buffer for more data. */
                ap_msg_t msg;
                int r;
                while ((r = ap_conn_read_message(&s->rtsp, s->resp_buf, sizeof(s->resp_buf), &msg,
                                                 0)) == 0) {
                    answered(s, true);
                    s->st_fb_answered++;
                }
                if (r < 0) {
                    AP_LOGE(TAG, "%s closed the connection", s->remote_ip);
                    drop_member(s);
                }
            }
        }
        size_t live = live_members(ss, n);
        if (live == 0 || ap_now_us() >= deadline_us) {
            return live;
        }
    }
}

/* Single-session form: 0, or -1 if the session failed. */
static int service_until(ap_sender_t *s, int64_t deadline_us)
{
    return service_group(&s, 1, deadline_us) == 1 ? 0 : -1;
}

/* ---------------------------------------------------------------- audio */

/* An ALAC frame holding the samples uncompressed ("escape" frame), as
 * Apple's ALACEncoder::EncodeStereoEscape writes it: element tag CPE (1)
 * and instance 0, 12 unused bits, then partialFrame 0, bytesShifted 0,
 * escape 1, the samples interleaved L R as 16-bit values, the END tag (7),
 * and padding to a byte. Bits go most significant first. A full frame of
 * 352 (the spf in SETUP) needs no sample count. It is 4 bytes larger than
 * PCM: this only tells whether a receiver takes ALAC (ct 2) from us; the
 * saving needs a real encoder. */
static size_t alac_verbatim(const int16_t *frames, uint8_t *out)
{
    size_t bit = 0;
    memset(out, 0, ALAC_VERBATIM_BYTES);
#define PUT_BITS(v, nbits)                                                                         \
    for (int b_ = (nbits)-1; b_ >= 0; b_--, bit++) {                                               \
        if (((uint32_t)(v) >> b_) & 1) {                                                           \
            out[bit >> 3] |= (uint8_t)(0x80 >> (bit & 7));                                         \
        }                                                                                          \
    }
    PUT_BITS(1, 3);  /* ID_CPE: a channel pair */
    PUT_BITS(0, 4);  /* element instance */
    PUT_BITS(0, 12); /* unused */
    PUT_BITS(1, 4);  /* partialFrame 0, bytesShifted 0 (2 bits), escape 1 */
    for (int i = 0; i < AP_SENDER_FRAMES_PER_PACKET * 2; i++) {
        PUT_BITS((uint16_t)frames[i], 16);
    }
    PUT_BITS(7, 3); /* ID_END */
#undef PUT_BITS
    return (bit + 7) / 8;
}

/* The ALAC encoder: one for the process, as only the player thread sends
 * audio and a group's members all get the same frames. Made on first use
 * (internal RAM, about 7 KB) and kept. */
static alac_enc_t *s_alac;
static int64_t s_alac_retry_us; /* no memory last time: try again then */
/* Encoder statistics, logged every 10 s while ALAC streams. */
static uint32_t s_alac_packets, s_alac_escapes, s_alac_max_us;
static uint64_t s_alac_bytes, s_alac_us;
static int64_t s_alac_next_log_us;
static uint32_t s_alac_encodes; /* packets encoded, ever (for the host test) */

/* One packet of ALAC: compressed, or an escape frame if that is not
 * smaller (or there is no encoder). Points *out at the frame. */
static size_t alac_payload(const int16_t *frames, uint8_t *buf, const uint8_t **out)
{
    int64_t t0 = ap_now_us();
    /* Internal RAM is lowest while rooms connect (their tasks' stacks), just
     * when the first packet goes out: if it is short, try again later. */
    if (!s_alac && t0 >= s_alac_retry_us) {
        s_alac = alac_enc_create(AP_SENDER_FRAMES_PER_PACKET);
        if (s_alac) {
            AP_LOGI(TAG, "ALAC encoder ready (%u bytes)", (unsigned)alac_enc_memory(s_alac));
        } else {
            s_alac_retry_us = t0 + 5000000;
            AP_LOGW(TAG, "no memory for the ALAC encoder: uncompressed ALAC for now");
        }
    }
    size_t len = s_alac ? alac_enc_encode(s_alac, frames, AP_SENDER_FRAMES_PER_PACKET, out) : 0;
    if (len == 0 || len > ALAC_VERBATIM_BYTES) {
        len = alac_verbatim(frames, buf);
        *out = buf;
    }
    uint32_t us = (uint32_t)(ap_now_us() - t0);
    s_alac_encodes++;
    s_alac_packets++;
    s_alac_escapes += *out == buf || alac_enc_last_was_escape(s_alac);
    s_alac_bytes += len;
    s_alac_us += us;
    if (us > s_alac_max_us) {
        s_alac_max_us = us;
    }
    if (t0 >= s_alac_next_log_us) {
        if (s_alac_next_log_us) {
            AP_LOGI(TAG, "ALAC: %u packets, %u%% of PCM, %u uncompressed, encode %u us avg, %u max",
                    (unsigned)s_alac_packets,
                    (unsigned)(s_alac_bytes * 100 / ((uint64_t)s_alac_packets * PCM_BYTES)),
                    (unsigned)s_alac_escapes, (unsigned)(s_alac_us / s_alac_packets),
                    (unsigned)s_alac_max_us);
        }
        s_alac_packets = s_alac_escapes = s_alac_max_us = 0;
        s_alac_bytes = s_alac_us = 0;
        s_alac_next_log_us = t0 + 10000000;
    }
    return len;
}

/* The payload of one packet, PCM (big-endian) or ALAC. Points *out at it
 * (buf, or the encoder's buffer). */
static size_t make_payload(bool alac, const int16_t *frames, uint8_t *buf, const uint8_t **out)
{
    if (alac) {
        return alac_payload(frames, buf, out);
    }
    for (int i = 0; i < AP_SENDER_FRAMES_PER_PACKET * 2; i++) {
        uint16_t v = (uint16_t)frames[i];
        buf[2 * i] = (uint8_t)(v >> 8);
        buf[2 * i + 1] = (uint8_t)v;
    }
    *out = buf;
    return PCM_BYTES;
}

/* Encrypts a payload for s and queues it. The backlog keeps the packet as
 * sent, with its length, for resends. */
static int send_packet(ap_sender_t *s, const uint8_t *payload, size_t plen)
{
    uint8_t pkt[PACKET_BYTES];

    if (plen > PAYLOAD_MAX) {
        return -1;
    }
    pkt[0] = 0x80;
    pkt[1] = s->first_packet ? 0xE0 : 0x60;
    put_be16(pkt + 2, s->rtpseq);
    put_be32(pkt + 4, rtptime(s));
    put_be32(pkt + 8, s->session_id);

    uint8_t nonce[12];
    ap_nonce_counter(s->audio_counter, nonce);
    if (ap_chachapoly_encrypt(s->shk, nonce, pkt + 4, 8, payload, plen, pkt + RTP_HEADER,
                              pkt + RTP_HEADER + plen) != 0) {
        return -1;
    }
    memcpy(pkt + RTP_HEADER + plen + 16, nonce + 4, 8);
    s->audio_counter++;
    size_t len = RTP_HEADER + plen + 16 + 8;

    /* Into the backlog, then out through the transmit queue: the stream
     * clock moves on whether or not the Wi-Fi driver took the packet yet. */
    backlog_entry_t *e = &s->backlog[s->pkt_count % s->backlog_n];
    s->pkt_count++;
    e->seq = s->rtpseq;
    e->valid = true;
    e->len = (uint16_t)len;
    memcpy(e->data, pkt, len);

    s->first_packet = false;
    s->rtpseq++;
    s->head_ts += AP_SENDER_FRAMES_PER_PACKET;
    s->frames_sent += AP_SENDER_FRAMES_PER_PACKET;
    s->st_sent++;

#ifdef AP_SENDER_PROBE
    if (probe_withhold(s, e)) {
        return 0;
    }
#endif
    bool was_empty = s->txq_len == 0;
    if (++s->txq_len > s->txq_cap) {
        s->txq_len = (uint16_t)s->txq_cap; /* the oldest is dropped */
        s->st_txq_drop++;
    }
    unsigned out = flush_tx(s);
    /* Counted late unless it went straight out. */
    s->st_late += out - (was_empty && out ? 1 : 0);
    if (s->txq_len > s->st_txq_max) {
        s->st_txq_max = s->txq_len;
    }
    return 0;
}

static unsigned s_clock_skips;
unsigned ap_sender_clock_skips(void) { return s_clock_skips; }

static ap_sender_t *leader(ap_sender_t *const *ss, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (ss[i] && ss[i]->connected) {
            return ss[i];
        }
    }
    return NULL;
}

/* Send one packet to every member when its time has come (pacing at real
 * time). Members share one timeline (see ap_group_flush), so the leader's
 * clock is everyone's. Returns the number of members still connected. */
static size_t paced_send_group(ap_sender_t *const *ss, size_t n, const int16_t *frames)
{
    ap_sender_t *l = leader(ss, n);
    if (!l) {
        return 0;
    }
    if (l->stream_start_us == 0) {
        int64_t now = ap_now_us();
        for (size_t i = 0; i < n; i++) {
            if (ss[i] && ss[i]->connected) {
                ss[i]->stream_start_us = now;
            }
        }
    }
    int64_t due = l->stream_start_us +
                  (int64_t)(l->frames_sent * 1000000ULL / AP_SENDER_SAMPLE_RATE);
    /* Behind schedule (the caller stalled, e.g. opening a track). Up to the
     * receiver's buffer, sending fast catches up without a gap. Beyond it,
     * those packets would arrive too late and be dropped, which loses audio
     * instead of pausing it: skip the RTP clock ahead so playback resumes
     * where it stopped, after a gap. A full Wi-Fi queue does not count:
     * sends never wait for it (packets queue, see flush_tx), so only the
     * caller can fall behind. */
    int64_t behind = ap_now_us() - due;
    const int64_t max_behind = (int64_t)l->lead * 1000000 / AP_SENDER_SAMPLE_RATE - 300000;
    if (behind > max_behind) {
        uint64_t skip = (uint64_t)(behind - 200000) * AP_SENDER_SAMPLE_RATE / 1000000;
        skip -= skip % AP_SENDER_FRAMES_PER_PACKET;
        AP_LOGW(TAG, "%lld ms behind: skipping the stream clock ahead", (long long)(behind / 1000));
        s_clock_skips++;
        for (size_t i = 0; i < n; i++) {
            ap_sender_t *s = ss[i];
            if (s && s->connected) {
                s->frames_sent += skip;
                s->head_ts += skip;
                s->next_sync_us = 0; /* announce the new timeline right away */
            }
        }
        due = l->stream_start_us + (int64_t)(l->frames_sent * 1000000ULL / AP_SENDER_SAMPLE_RATE);
    }
    /* Every member's transmit queue is full: the Wi-Fi driver is what holds
     * things up (typically while catching up after a stall). Making more
     * packets would only drop the oldest, which are due soonest, so wait for
     * room, serving the sockets. Bounded so the oldest queued packet is
     * still ahead of playout (lead - queue - 0.3 s: 1.2 s behind at most,
     * whatever the lead), which is also well short of the clock skip. Past
     * that, or if only some members are full, packets are made on time and
     * a full queue drops its oldest (the receiver asks for it again). */
    const int64_t max_hold = ((int64_t)l->lead - (int64_t)l->txq_cap * AP_SENDER_FRAMES_PER_PACKET) *
                                 1000000 / AP_SENDER_SAMPLE_RATE -
                             300000;
    for (;;) {
        bool all_full = true;
        for (size_t i = 0; i < n && all_full; i++) {
            if (ss[i] && ss[i]->connected && ss[i]->txq_len < ss[i]->txq_cap) {
                all_full = false;
            }
        }
        if (!all_full || ap_now_us() - due >= max_hold) {
            break;
        }
        if (service_group(ss, n, ap_now_us() + TX_RETRY_US) == 0) {
            return 0;
        }
    }
    if (service_group(ss, n, due) == 0) {
        return 0;
    }
    /* The payload is made once for the group (ALAC is encoded once) and
     * encrypted for each member. Members that want PCM go first, then those
     * that want ALAC (in practice a group is all one or the other). */
    uint8_t buf[PAYLOAD_MAX];
    size_t first = s_turn++ % n; /* take turns, as in service_group */
    for (int alac = 0; alac < 2; alac++) {
        const uint8_t *payload = NULL;
        size_t plen = 0;
        for (size_t k = 0; k < n; k++) {
            ap_sender_t *s = ss[(first + k) % n];
            if (!s || !s->connected || s->alac != (alac != 0)) {
                continue;
            }
            if (!payload) {
                plen = make_payload(alac != 0, frames, buf, &payload);
            }
            if (send_packet(s, payload, plen) != 0) {
                drop_member(s);
            }
        }
    }
    return live_members(ss, n);
}

/* ---------------------------------------------------------------- API */

/* Sets the lead of the next stream: the queue limit follows it and the
 * backlog is resized to cover it (emptied either way). 0, or -1 if there
 * was no memory for the backlog (the old one is kept). */
static int set_lead(ap_sender_t *s, uint32_t lead)
{
    uint32_t lead_pk = lead / AP_SENDER_FRAMES_PER_PACKET;
    uint32_t n = lead_pk + BACKLOG_EXTRA;
    if (n != s->backlog_n || !s->backlog) {
        backlog_entry_t *b = calloc(n, sizeof(backlog_entry_t));
        if (!b) {
            AP_LOGE(TAG, "no memory for a %u-packet backlog (%u KB)", (unsigned)n,
                    (unsigned)(n * sizeof(backlog_entry_t) / 1024));
            return -1;
        }
        free(s->backlog);
        s->backlog = b;
        s->backlog_n = n;
    } else {
        for (uint32_t i = 0; i < n; i++) {
            s->backlog[i].valid = false;
        }
    }
    int64_t cap = (int64_t)AP_SENDER_TXQ + lead_pk - DEFAULT_LEAD_FRAMES / AP_SENDER_FRAMES_PER_PACKET;
    s->txq_cap = cap < TXQ_MIN ? TXQ_MIN : (uint32_t)cap;
    s->lead = lead;
    return 0;
}

ap_sender_t *ap_sender_create(const ap_sender_config_t *config)
{
    ap_sender_t *s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    int lead_ms = config && config->lead_ms ? config->lead_ms : AP_SENDER_LEAD_MS;
    lead_ms = lead_ms < LEAD_MS_MIN ? LEAD_MS_MIN : lead_ms > LEAD_MS_MAX ? LEAD_MS_MAX : lead_ms;
    s->lead_cfg = LEAD_FRAMES(lead_ms);
    if (set_lead(s, s->lead_cfg) != 0) {
        free(s);
        return NULL;
    }
    s->latency_min = config && config->latency_min > 0 ? (uint32_t)config->latency_min : 11025;
    s->latency_max = config && config->latency_max > 0 ? (uint32_t)config->latency_max : 88200;
    snprintf(s->name, sizeof(s->name), "%s", config && config->name ? config->name : "Vyknoll");
    snprintf(s->device_id, sizeof(s->device_id), "%s",
             config && config->device_id ? config->device_id : "AA:BB:CC:DD:EE:FF");
    s->alac = config && config->alac;
    s->rtsp.fd = -1;
    s->events.fd = -1;
    s->timing_fd = s->control_fd = s->data_fd = -1;
    return s;
}

void ap_sender_destroy(ap_sender_t *s)
{
    if (!s) {
        return;
    }
    ap_sender_disconnect(s);
    free(s->backlog);
    memset(s, 0, sizeof(*s));
    free(s);
}

int ap_sender_connect(ap_sender_t *s, const char *ip, uint16_t port)
{
    ap_sender_disconnect(s);
    snprintf(s->remote_ip, sizeof(s->remote_ip), "%s", ip);

    uint8_t rnd[16];
    ap_random(rnd, sizeof(rnd));
    memcpy(&s->session_id, rnd, 4);
    memcpy(&s->active_remote, rnd + 4, 4);
    snprintf(s->dacp_id, sizeof(s->dacp_id), "%02X%02X%02X%02X%02X%02X%02X%02X", rnd[8], rnd[9],
             rnd[10], rnd[11], rnd[12], rnd[13], rnd[14], rnd[15]);
    s->cseq = 0;
    keepalive_reset(s);

    if (ap_conn_open(&s->rtsp, ip, port, 3000) != 0) {
        AP_LOGE(TAG, "connect to %s:%u failed", ip, port);
        return -1;
    }
    ap_conn_local_ip(&s->rtsp, s->local_ip, sizeof(s->local_ip));

    s->timing_fd = udp_bind(&s->timing_port);
    s->control_fd = udp_bind(&s->control_port);
    s->data_fd = udp_bind(&s->data_port);
    if (s->timing_fd < 0 || s->control_fd < 0 || s->data_fd < 0) {
        AP_LOGE(TAG, "UDP sockets failed");
        goto fail;
    }

    if (pair_transient(s) != 0) {
        goto fail;
    }
    uint16_t event_port;
    if (setup_session(s, &event_port) != 0 || open_event_channel(s, event_port) != 0 ||
        setup_stream(s) != 0) {
        goto fail;
    }

    if (rtsp(s, "RECORD", NULL, NULL, NULL, NULL, 0, NULL) != 0) {
        goto fail;
    }
    s->connected = true;
    txd_watch_data_port(s->data_port, true);
    if (ap_sender_flush(s) != 0) {
        goto fail;
    }
    keepalive_reset(s);
    s->next_feedback_us = ap_now_us() + FEEDBACK_US;
    AP_LOGI(TAG, "streaming session with %s established (%s, lead %u ms, latency %u-%u)", ip,
            s->alac ? "ALAC" : "PCM", (unsigned)((uint64_t)s->lead * 1000 / AP_SENDER_SAMPLE_RATE),
            (unsigned)s->latency_min, (unsigned)s->latency_max);
    return 0;

fail:
    ap_sender_disconnect(s);
    return -1;
}

/* Restart s on the given timeline (RTSP FLUSH): sample 0 of the new
 * stream plays at NTP time start_ts on every receiver given the same one.
 * The next packet sent carries sample `at` (0 for a fresh stream; a group's
 * current position for a receiver joining it), which the FLUSH announces. */
static int reset_stream(ap_sender_t *s, uint64_t start_ts, uint64_t at, uint32_t lead)
{
    if (set_lead(s, lead) != 0) {
        return -1;
    }
    uint16_t seq;
    ap_random(&seq, sizeof(seq));
    s->rtpseq = seq;
    s->start_ts = start_ts;
    s->head_ts = s->start_ts + at;
    s->first_packet = true;
    s->first_sync = true;
    s->frames_sent = at;
    s->stream_start_us = 0;
    s->pending_frames = 0;
    s->next_sync_us = 0;
    s->txq_len = 0; /* audio not sent yet belongs to the old stream */
    s->rtxq_len = 0;
    s->last_service_us = 0;
    s->pkt_count = 0;
    return 0;
}

/* lead: the group's (the first member's); members must agree on it, as
 * it sets when each sample plays. */
static int flush_to(ap_sender_t *s, uint64_t start_ts, uint64_t at, uint32_t lead)
{
    if (!s->connected) {
        return -1;
    }
    if (reset_stream(s, start_ts, at, lead) != 0) {
        s->connected = false;
        return -1;
    }
    char hdr[128];
    snprintf(hdr, sizeof(hdr), "Range: npt=0-\r\nSession: 0\r\nRTP-Info: seq=%u;rtptime=%u\r\n",
             s->rtpseq, (unsigned)rtptime(s));
    if (rtsp(s, "FLUSH", NULL, hdr, NULL, NULL, 0, NULL) != 0) {
        s->connected = false;
        return -1;
    }
    return 0;
}

int ap_sender_flush(ap_sender_t *s)
{
    /* Fresh RTP clock (pyatv StreamContext.reset). */
    return flush_to(s, ntp2ts(ntp_now(), AP_SENDER_SAMPLE_RATE), 0, s->lead_cfg);
}

int ap_group_flush(ap_sender_t *const *ss, size_t n)
{
    uint64_t start = ntp2ts(ntp_now(), AP_SENDER_SAMPLE_RATE);
    ap_sender_t *l = leader(ss, n);
    for (size_t i = 0; i < n; i++) {
        if (ss[i] && ss[i]->connected && flush_to(ss[i], start, 0, l->lead_cfg) != 0) {
            drop_member(ss[i]);
        }
    }
    return (int)live_members(ss, n);
}

int ap_group_join(ap_sender_t *const *ss, size_t n, ap_sender_t *joiner)
{
    ap_sender_t *l = leader(ss, n);
    if (!joiner->connected) {
        return -1;
    }
    if (!l || l == joiner) {
        return 0; /* alone: its own timeline is the group's */
    }
    /* Same timeline as the leader, positioned at its current head: the
     * joiner's first packet carries the same timestamp as everyone's next. */
    if (flush_to(joiner, l->start_ts, l->head_ts - l->start_ts, l->lead) != 0) {
        return -1;
    }
    joiner->frames_sent = l->frames_sent;
    joiner->stream_start_us = l->stream_start_us;
    joiner->pending_frames = l->pending_frames;
    memcpy(joiner->pending, l->pending, sizeof(joiner->pending));
    return 0;
}

int ap_sender_set_volume(ap_sender_t *s, float db)
{
    if (!s->connected) {
        return -1;
    }
    char body[32];
    int n = snprintf(body, sizeof(body), "volume: %.2f", (double)db);
    return rtsp_async(s, NULL, "text/parameters", (const uint8_t *)body, (size_t)n);
}

/* DMAP item: 4-char code, 32-bit big-endian length, data. */
static size_t dmap_string(uint8_t *out, size_t cap, size_t pos, const char *code, const char *v)
{
    if (!v || !v[0]) {
        return pos;
    }
    size_t len = strlen(v);
    if (pos + 8 + len > cap) {
        return pos;
    }
    memcpy(out + pos, code, 4);
    put_be32(out + pos + 4, (uint32_t)len);
    memcpy(out + pos + 8, v, len);
    return pos + 8 + len;
}

int ap_sender_set_metadata(ap_sender_t *s, const char *title, const char *artist,
                           const char *album)
{
    if (!s->connected) {
        return -1;
    }
    uint8_t body[1024];
    size_t n = 8; /* mlit header filled in below */
    n = dmap_string(body, sizeof(body), n, "minm", title);
    n = dmap_string(body, sizeof(body), n, "asar", artist);
    n = dmap_string(body, sizeof(body), n, "asal", album);
    memcpy(body, "mlit", 4);
    put_be32(body + 4, (uint32_t)(n - 8));
    char headers[64];
    snprintf(headers, sizeof(headers), "RTP-Info: seq=%u;rtptime=%u\r\n", (unsigned)s->rtpseq,
             (unsigned)rtptime(s));
    return rtsp_async(s, headers, "application/x-dmap-tagged", body, n);
}

int ap_sender_set_progress(ap_sender_t *s, uint64_t elapsed_frames, uint64_t total_frames)
{
    if (!s->connected) {
        return -1;
    }
    uint32_t now = rtptime(s);
    uint32_t start = now - (uint32_t)elapsed_frames;
    uint32_t end = start + (uint32_t)total_frames;
    char body[64];
    int n = snprintf(body, sizeof(body), "progress: %u/%u/%u", (unsigned)start, (unsigned)now,
                     (unsigned)end);
    return rtsp_async(s, NULL, "text/parameters", (const uint8_t *)body, (size_t)n);
}

int ap_sender_set_volume_pct(ap_sender_t *s, float pct)
{
    if (pct <= 0.0f) {
        return ap_sender_set_volume(s, -144.0f);
    }
    if (pct > 100.0f) {
        pct = 100.0f;
    }
    return ap_sender_set_volume(s, -30.0f + 30.0f * pct / 100.0f);
}

int ap_group_write(ap_sender_t *const *ss, size_t n, const int16_t *pcm, size_t frames)
{
    ap_sender_t *l = leader(ss, n);
    if (!l) {
        return 0;
    }
    while (frames > 0) {
        size_t take = AP_SENDER_FRAMES_PER_PACKET - l->pending_frames;
        if (take > frames) {
            take = frames;
        }
        /* Members stay in lockstep: same pending count, same data. */
        size_t at = l->pending_frames;
        for (size_t i = 0; i < n; i++) {
            ap_sender_t *s = ss[i];
            if (s && s->connected) {
                memcpy(s->pending + at * 2, pcm, take * 4);
                s->pending_frames = at + take;
            }
        }
        pcm += take * 2;
        frames -= take;
        if (at + take == AP_SENDER_FRAMES_PER_PACKET) {
            for (size_t i = 0; i < n; i++) {
                if (ss[i] && ss[i]->connected) {
                    ss[i]->pending_frames = 0;
                }
            }
            if (paced_send_group(ss, n, l->pending) == 0) {
                return 0;
            }
            l = leader(ss, n);
        }
    }
    return (int)live_members(ss, n);
}

int ap_group_drain(ap_sender_t *const *ss, size_t n)
{
    static const int16_t silence[AP_SENDER_FRAMES_PER_PACKET * 2];
    ap_sender_t *l = leader(ss, n);
    if (!l) {
        return 0;
    }
    if (l->pending_frames &&
        ap_group_write(ss, n, silence, AP_SENDER_FRAMES_PER_PACKET - l->pending_frames) == 0) {
        return 0;
    }
    for (uint32_t sent = 0; sent < l->lead; sent += AP_SENDER_FRAMES_PER_PACKET) {
        if (ap_group_write(ss, n, silence, AP_SENDER_FRAMES_PER_PACKET) == 0) {
            return 0;
        }
    }
    return (int)live_members(ss, n);
}

int ap_group_idle(ap_sender_t *const *ss, size_t n, int ms)
{
    return (int)service_group(ss, n, ap_now_us() + (int64_t)ms * 1000);
}

int ap_sender_write(ap_sender_t *s, const int16_t *pcm, size_t frames)
{
    if (!s->connected) {
        return -1;
    }
    return ap_group_write(&s, 1, pcm, frames) == 1 ? 0 : -1;
}

int ap_sender_drain(ap_sender_t *s)
{
    if (!s->connected) {
        return -1;
    }
    return ap_group_drain(&s, 1) == 1 ? 0 : -1;
}

int ap_sender_idle(ap_sender_t *s, int ms)
{
    if (!s->connected) {
        return -1;
    }
    return service_until(s, ap_now_us() + (int64_t)ms * 1000);
}

int ap_sender_connected(const ap_sender_t *s)
{
    return s && s->connected;
}

int ap_sender_lead_ms(const ap_sender_t *s)
{
    return (int)((uint64_t)s->lead * 1000 / AP_SENDER_SAMPLE_RATE);
}

const char *ap_sender_remote_ip(const ap_sender_t *s)
{
    return s->remote_ip;
}

void ap_sender_disconnect(ap_sender_t *s)
{
    if (s->connected) {
        rtsp(s, "TEARDOWN", NULL, "Session: 0\r\n", NULL, NULL, 0, NULL);
    }
    s->connected = false;
    ap_conn_close(&s->events);
    ap_conn_close(&s->rtsp);
    if (s->timing_fd >= 0) close(s->timing_fd);
    if (s->control_fd >= 0) close(s->control_fd);
    if (s->data_fd >= 0) close(s->data_fd);
    if (s->data_port) {
        txd_watch_data_port(s->data_port, false);
        s->data_port = 0;
    }
    txd_slot_t *t = s->timing_port ? txd_slot(s->timing_port, false) : NULL;
    if (t) {
        t->sent_us = 0;
        t->port = 0;
    }
    s->timing_fd = s->control_fd = s->data_fd = -1;
    s->remote_control_port = 0;
    s->txq_len = 0;
    s->rtxq_len = 0;
    memset(s->srp_key, 0, sizeof(s->srp_key));
}
