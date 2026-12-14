/* Host test for the sender's transmit queue: a two-member group streams to
 * fake receivers on loopback while a fake sendto() refuses sends with
 * ENOMEM in bursts (what the ESP32's Wi-Fi driver does when its transmit
 * queue is full). No network traffic leaves the machine.
 *
 *   cmake --build build/host_sender && build/host_sender/ap_sender_test
 *
 * Transmit queue checks: packets arrive in order; a burst shorter than the
 * queue loses nothing; a longer one drops exactly the oldest packets
 * (counted); one member stuck does not delay the other; a resend asked for
 * during a burst goes out after it; the loop never stalls and the stream
 * clock is never skipped.
 *
 * Keep-alive checks (RTSP POST /feedback over TCP, answered by a fake
 * receiver): with the Wi-Fi queue saturated by audio, the requests still get
 * out (lwIP only retries a TCP segment the driver refused on the next write
 * or at a backed-off retransmit, so the sender has to leave room for it);
 * answers held back for 12 s while sends are refused do not lose the member;
 * a receiver that goes silent is still dropped after about 10 s.
 * AP_TEST_QUICK=1 skips these (they take about 75 s). */

#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/types.h>

static ssize_t fake_sendto(int fd, const void *buf, size_t len, int flags,
                           const struct sockaddr *to, socklen_t tolen);
static ssize_t fake_tcp_send(int fd, const void *buf, size_t len, int flags);
#define AP_SENDTO fake_sendto
#define AP_TCP_SEND fake_tcp_send

#include "airplay_sender.c"
#define TAG ap_conn_tag
#include "ap_conn.c"
#undef TAG

int ap_host_debug;

/* ------------------------------------------------------------ fake driver */

static int64_t s_t0;
static int64_t elapsed_ms(void) { return (ap_now_us() - s_t0) / 1000; }

typedef struct {
    int fd;
    int64_t from_ms, to_ms;
} block_t;
static block_t s_blocks[16];
static int s_nblocks;
static unsigned s_refused;

static void block(int fd, int64_t from_ms, int64_t to_ms)
{
    s_blocks[s_nblocks++] = (block_t){fd, from_ms, to_ms};
}

/* A driver that only drains s_rate_per_s packets a second from one fd. */
static int s_rate_fd = -1;
static int s_rate_per_s;
static double s_tokens;
static int64_t s_tokens_us;

/* A shared driver for the keep-alive tests: the UDP sockets in s_shared
 * drain s_shared_rate packets a second between them (a few packets of
 * queue), and TCP goes through the same queue. As in lwIP, a TCP segment the
 * driver refuses is kept and only tried again on the next write or at a
 * retransmit timeout (1.5 s, doubling). The rule for TCP is deterministic:
 * a segment gets a slot only if no UDP send was tried on the shared queue
 * in the last 1/rate seconds (otherwise the sender's 2 ms retries took the
 * slot first). */
static int s_shared[8];
static int s_nshared;
static int s_shared_rate;
static double s_sh_tokens;
static int64_t s_sh_tokens_us, s_sh_last_udp_us;

typedef struct {
    int fd;
    uint8_t held[16384];
    size_t held_len;
    int64_t retry_us, rto_us;
    unsigned refused, through;
} tcp_hold_t;
static tcp_hold_t s_tcp[2];
static int s_ntcp;

static bool shared_fd(int fd)
{
    for (int i = 0; i < s_nshared; i++) {
        if (s_shared[i] == fd) {
            return true;
        }
    }
    return false;
}

static int64_t s_tcp_refuse_to_ms; /* every TCP attempt refused until then */

static bool tcp_slot(void)
{
    return elapsed_ms() >= s_tcp_refuse_to_ms &&
           ap_now_us() - s_sh_last_udp_us >= 1000000 / s_shared_rate;
}

static void tcp_release(tcp_hold_t *t)
{
    if (t->held_len && send(t->fd, t->held, t->held_len, 0) == (ssize_t)t->held_len) {
        t->through++;
    }
    t->held_len = 0;
    t->rto_us = 0;
}

/* lwIP's retransmit timer: held bytes are tried again after 1.5 s, 3 s... */
static void tcp_pump(void)
{
    int64_t now = ap_now_us();
    for (int i = 0; i < s_ntcp; i++) {
        tcp_hold_t *t = &s_tcp[i];
        if (t->held_len && now >= t->retry_us) {
            if (tcp_slot()) {
                tcp_release(t);
            } else {
                t->refused++;
                t->rto_us *= 2;
                t->retry_us = now + t->rto_us;
            }
        }
    }
}

static ssize_t fake_tcp_send(int fd, const void *buf, size_t len, int flags)
{
    tcp_hold_t *t = NULL;
    for (int i = 0; i < s_ntcp; i++) {
        if (s_tcp[i].fd == fd) {
            t = &s_tcp[i];
        }
    }
    if (!t || !s_shared_rate) {
        return send(fd, buf, len, flags);
    }
    /* lwIP takes the bytes into its send buffer whatever the driver does. */
    if (t->held_len + len > sizeof(t->held)) {
        errno = EAGAIN; /* the send buffer is full: lwIP would block */
        return -1;
    }
    memcpy(t->held + t->held_len, buf, len);
    t->held_len += len;
    if (tcp_slot()) {
        tcp_release(t);
    } else {
        t->refused++;
        if (!t->rto_us) {
            t->rto_us = 1500000;
            t->retry_us = ap_now_us() + t->rto_us;
        }
    }
    return (ssize_t)len;
}

static ssize_t fake_sendto(int fd, const void *buf, size_t len, int flags,
                           const struct sockaddr *to, socklen_t tolen)
{
    if (s_shared_rate && shared_fd(fd)) {
        int64_t us = ap_now_us();
        tcp_pump();
        s_sh_last_udp_us = us;
        s_sh_tokens += (double)(us - s_sh_tokens_us) * s_shared_rate / 1e6;
        s_sh_tokens_us = us;
        if (s_sh_tokens > 4) {
            s_sh_tokens = 4;
        }
        if (s_sh_tokens < 1) {
            s_refused++;
            errno = ENOMEM;
            return -1;
        }
        s_sh_tokens -= 1;
    }
    if (fd == s_rate_fd) {
        int64_t us = ap_now_us();
        s_tokens += (double)(us - s_tokens_us) * s_rate_per_s / 1e6;
        s_tokens_us = us;
        if (s_tokens > 4) {
            s_tokens = 4; /* a few packets of driver queue */
        }
        if (s_tokens < 1) {
            s_refused++;
            errno = ENOMEM;
            return -1;
        }
        s_tokens -= 1;
    }
    int64_t now = elapsed_ms();
    for (int i = 0; i < s_nblocks; i++) {
        if (s_blocks[i].fd == fd && now >= s_blocks[i].from_ms && now < s_blocks[i].to_ms) {
            s_refused++;
            errno = ENOMEM;
            return -1;
        }
    }
    return sendto(fd, buf, len, flags, to, tolen);
}

/* ------------------------------------------------------------ receivers */

typedef struct {
    int data, ctrl;
    uint16_t data_port, ctrl_port;
    bool have;
    uint16_t last_seq;
    unsigned got, gaps, out_of_order, syncs, resends;
    uint16_t resend_seq[8];
    int64_t resend_ms[8];
    unsigned not_kept; /* 8-byte "packet not kept" answers */
    uint16_t not_kept_seq[8];
    int64_t last_arrival_ms, max_gap_ms; /* inter-arrival, inside the window */
    unsigned in_window;                  /* packets that arrived inside it */
    int64_t gap_from_ms, gap_to_ms;
} rx_t;

static int bind_local(uint16_t *port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        perror("bind");
        exit(2);
    }
    int big = 4 << 20;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &big, sizeof(big));
    socklen_t l = sizeof(a);
    getsockname(fd, (struct sockaddr *)&a, &l);
    *port = ntohs(a.sin_port);
    return fd;
}

static void drain(rx_t *r)
{
    uint8_t buf[2048];
    ssize_t n;
    while ((n = recv(r->data, buf, sizeof(buf), MSG_DONTWAIT)) >= 4) {
        uint16_t seq = get_be16(buf + 2);
        int64_t now = elapsed_ms();
        if (r->have) {
            uint16_t d = (uint16_t)(seq - r->last_seq);
            if (d == 0 || d > 0x8000) {
                r->out_of_order++;
            } else {
                r->gaps += d - 1u;
            }
            if (now >= r->gap_from_ms && now < r->gap_to_ms &&
                now - r->last_arrival_ms > r->max_gap_ms) {
                r->max_gap_ms = now - r->last_arrival_ms;
            }
        }
        if (now >= r->gap_from_ms && now < r->gap_to_ms) {
            r->in_window++;
        }
        r->have = true;
        r->last_seq = seq;
        r->last_arrival_ms = now;
        r->got++;
    }
    while ((n = recv(r->ctrl, buf, sizeof(buf), MSG_DONTWAIT)) >= 4) {
        if (buf[1] == 0xD4) {
            r->syncs++;
        } else if (buf[1] == 0xD6 && n == 8) {
            if (r->not_kept < 8) {
                r->not_kept_seq[r->not_kept] = get_be16(buf + 4);
            }
            r->not_kept++;
        } else if (buf[1] == 0xD6 && r->resends < 8) {
            r->resend_seq[r->resends] = get_be16(buf + 2);
            r->resend_ms[r->resends] = elapsed_ms();
            r->resends++;
        }
    }
}

/* A sender in streaming state without RTSP: UDP sockets only. */
static ap_sender_t *member(rx_t *r)
{
    ap_sender_t *s = ap_sender_create(NULL);
    r->data = bind_local(&r->data_port);
    r->ctrl = bind_local(&r->ctrl_port);
    uint16_t unused;
    s->timing_fd = udp_bind(&s->timing_port);
    s->control_fd = udp_bind(&s->control_port);
    s->data_fd = udp_bind(&unused);
    snprintf(s->remote_ip, sizeof(s->remote_ip), "127.0.0.1");
    s->remote_data_port = r->data_port;
    s->remote_control_port = r->ctrl_port;
    ap_random(s->shk, sizeof(s->shk));
    s->connected = true;
    s->next_feedback_us = INT64_MAX; /* no RTSP connection to keep alive */
    return s;
}

static int s_failures;
#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("FAIL: " __VA_ARGS__);                                                          \
            printf("  (%s)\n", #cond);                                                             \
            s_failures++;                                                                          \
        }                                                                                          \
    } while (0)

static void free_member(ap_sender_t *s, rx_t *r)
{
    s->connected = false; /* no TEARDOWN: there is no RTSP connection */
    ap_sender_destroy(s);
    close(r->data);
    close(r->ctrl);
}

/* Shared bursts, one member stuck, a resend during a burst, a short caller
 * stall. */
static void bursts_test(void)
{
    printf("-- bursts\n");
    s_nblocks = 0;
    rx_t rx[2] = {0};
    ap_sender_t *g[2] = {member(&rx[0]), member(&rx[1])};
    uint64_t start = ntp2ts(ntp_now(), AP_SENDER_SAMPLE_RATE);
    reset_stream(g[0], start, 0, DEFAULT_LEAD_FRAMES);
    reset_stream(g[1], start, 0, DEFAULT_LEAD_FRAMES);
    uint16_t first_a = g[0]->rtpseq;

    /* A burst on the shared Wi-Fi queue (both members, 300 ms: about 38
     * packets, fits the queue), then member B alone stuck for 1.7 s (about
     * 213 packets: the queue overflows). */
    const int64_t burst_from = 500, burst_to = 800, stuck_from = 1500, stuck_to = 3200;
    for (int i = 0; i < 2; i++) {
        block(g[i]->data_fd, burst_from, burst_to);
        block(g[i]->control_fd, burst_from, burst_to);
    }
    block(g[1]->data_fd, stuck_from, stuck_to);
    block(g[1]->control_fd, stuck_from, stuck_to);
    rx[0].gap_from_ms = stuck_from;
    rx[0].gap_to_ms = stuck_to;

    const int packets = 500; /* 4 s */
    static const int16_t silence[AP_SENDER_FRAMES_PER_PACKET * 2];
    unsigned skips = ap_sender_clock_skips();
    bool asked = false, stalled = false;
    s_t0 = ap_now_us();
    int64_t longest_write_us = 0;
    for (int i = 0; i < packets; i++) {
        if (!asked && elapsed_ms() >= 600) {
            /* Member A's receiver asks for 3 packets during the burst. */
            uint8_t req[8] = {0x80, 0xD5, 0, 1};
            put_be16(req + 4, (uint16_t)(first_a + 10));
            put_be16(req + 6, 3);
            struct sockaddr_in to = {0};
            to.sin_family = AF_INET;
            to.sin_port = htons(g[0]->control_port);
            to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            sendto(rx[0].ctrl, req, sizeof(req), 0, (struct sockaddr *)&to, sizeof(to));
            asked = true;
        }
        if (!stalled && elapsed_ms() >= 1000) {
            /* The caller stalls for 60 ms (a slow decoder read): the sender
             * catches up by sending fast, and the stall shows in the stats. */
            usleep(60 * 1000);
            stalled = true;
        }
        int64_t w0 = ap_now_us();
        if (ap_group_write(g, 2, silence, AP_SENDER_FRAMES_PER_PACKET) != 2) {
            printf("FAIL: a member was dropped\n");
            exit(1);
        }
        if (ap_now_us() - w0 > longest_write_us) {
            longest_write_us = ap_now_us() - w0;
        }
        drain(&rx[0]);
        drain(&rx[1]);
    }
    int64_t took_ms = elapsed_ms();
    ap_group_idle(g, 2, 200);
    drain(&rx[0]);
    drain(&rx[1]);

    int64_t expect_ms = (int64_t)(packets - 1) * AP_SENDER_FRAMES_PER_PACKET * 1000 /
                        AP_SENDER_SAMPLE_RATE;
    printf("%d packets in %lld ms (real time %lld ms), longest write %lld ms, %u sends refused\n",
           packets, (long long)took_ms, (long long)expect_ms, (long long)(longest_write_us / 1000),
           s_refused);
    for (int i = 0; i < 2; i++) {
        ap_sender_t *s = g[i];
        printf("member %c: received %u, gaps %u, out of order %u, late %u, queue max %u, "
               "dropped %u, max stall %lld ms, syncs %u (failed %u)\n",
               'A' + i, rx[i].got, rx[i].gaps, rx[i].out_of_order, (unsigned)s->st_late,
               (unsigned)s->st_txq_max, (unsigned)s->st_txq_drop,
               (long long)(s->st_max_stall_us / 1000), rx[i].syncs, (unsigned)s->st_sync_fail);
    }

    CHECK(ap_sender_clock_skips() == skips, "the stream clock was skipped\n");
    CHECK(took_ms < expect_ms + 300, "pacing fell behind: %lld ms for %lld\n",
          (long long)took_ms, (long long)expect_ms);
    for (int i = 0; i < 2; i++) {
        ap_sender_t *s = g[i];
        CHECK(rx[i].out_of_order == 0, "member %c: packets out of order\n", 'A' + i);
        CHECK(rx[i].gaps == s->st_txq_drop, "member %c: %u missing, %u counted dropped\n",
              'A' + i, rx[i].gaps, (unsigned)s->st_txq_drop);
        CHECK(rx[i].got + s->st_txq_drop == (unsigned)packets, "member %c: %u + %u != %d\n",
              'A' + i, rx[i].got, (unsigned)s->st_txq_drop, packets);
        /* The only stall is the caller's 60 ms: sends never wait. */
        CHECK(s->st_max_stall_us >= 60000 && s->st_max_stall_us < 300000,
              "member %c: sockets unserviced for %lld ms (caller stalled 60)\n", 'A' + i,
              (long long)(s->st_max_stall_us / 1000));
        CHECK(s->st_late >= 30, "member %c: only %u late after a 300 ms burst\n", 'A' + i,
              (unsigned)s->st_late);
        CHECK(rx[i].syncs >= 3, "member %c: %u syncs\n", 'A' + i, rx[i].syncs);
        CHECK(s->txq_len == 0 && s->rtxq_len == 0, "member %c: queue not empty at the end\n",
              'A' + i);
    }
    /* A: the shared burst fits the queue; B being stuck does not touch it. */
    CHECK(g[0]->st_txq_drop == 0, "member A lost %u packets\n", (unsigned)g[0]->st_txq_drop);
    CHECK(g[0]->st_txq_max >= 30 && g[0]->st_txq_max < AP_SENDER_TXQ,
          "member A queue max %u\n", (unsigned)g[0]->st_txq_max);
    /* About 213 of A's packets are due while B is stuck. If B's failures
     * held up the loop (the old 40 ms retries) A would get a fraction. */
    CHECK(rx[0].in_window >= 170, "member A got %u packets while B was stuck (max gap %lld ms)\n",
          rx[0].in_window, (long long)rx[0].max_gap_ms);
    /* B: 1.7 s stuck is about 213 packets; the queue keeps 128. */
    CHECK(g[1]->st_txq_max == AP_SENDER_TXQ, "member B queue max %u\n",
          (unsigned)g[1]->st_txq_max);
    CHECK(g[1]->st_txq_drop >= 70 && g[1]->st_txq_drop <= 100, "member B dropped %u\n",
          (unsigned)g[1]->st_txq_drop);
    CHECK(g[1]->st_sync_fail > 0, "member B: no sync failed while stuck\n");
    /* The resend asked for at 600 ms goes out when the burst ends. */
    CHECK(g[0]->st_rtx_req == 1 && g[0]->st_rtx_sent == 3 && g[0]->st_rtx_fail == 0,
          "resends: %u requests, %u sent, %u failed\n", (unsigned)g[0]->st_rtx_req,
          (unsigned)g[0]->st_rtx_sent, (unsigned)g[0]->st_rtx_fail);
    CHECK(rx[0].resends == 3, "member A received %u resends\n", rx[0].resends);
    for (unsigned k = 0; k < rx[0].resends && k < 3; k++) {
        CHECK(rx[0].resend_seq[k] == (uint16_t)(first_a + 10 + k), "resend %u has seq %u\n", k,
              rx[0].resend_seq[k]);
        CHECK(rx[0].resend_ms[k] >= burst_to && rx[0].resend_ms[k] < burst_to + 150,
              "resend %u arrived at %lld ms\n", k, (long long)rx[0].resend_ms[k]);
    }

    fflush(stdout);
    /* The board's 10 s stats line, as it would read for this run. */
    for (int i = 0; i < 2; i++) {
        g[i]->next_stats_us = 1;
    }
    ap_group_idle(g, 2, 1);

    for (int i = 0; i < 2; i++) {
        free_member(g[i], &rx[i]);
    }
}

/* The caller stalls 0.85 s (a slow track open), then both members' queues
 * are blocked for 250 ms just as the sender catches up: 106 + 31 packets,
 * more than the queue holds. Without the hold the catch-up would drop the
 * packets due soonest; with it nothing is lost and the clock never skips. */
static void catchup_test(void)
{
    printf("-- catch-up into a full queue\n");
    s_nblocks = 0;
    rx_t rx[2] = {0};
    ap_sender_t *g[2] = {member(&rx[0]), member(&rx[1])};
    uint64_t start = ntp2ts(ntp_now(), AP_SENDER_SAMPLE_RATE);
    reset_stream(g[0], start, 0, DEFAULT_LEAD_FRAMES);
    reset_stream(g[1], start, 0, DEFAULT_LEAD_FRAMES);
    static const int16_t silence[AP_SENDER_FRAMES_PER_PACKET * 2];
    unsigned skips = ap_sender_clock_skips();
    s_t0 = ap_now_us();
    const int packets = 300;
    for (int i = 0; i < packets; i++) {
        if (i == 50) {
            usleep(850 * 1000);
            int64_t now = elapsed_ms();
            for (int k = 0; k < 2; k++) {
                block(g[k]->data_fd, now, now + 250);
                block(g[k]->control_fd, now, now + 250);
            }
        }
        if (ap_group_write(g, 2, silence, AP_SENDER_FRAMES_PER_PACKET) != 2) {
            printf("FAIL: a member was dropped\n");
            exit(1);
        }
        drain(&rx[0]);
        drain(&rx[1]);
    }
    ap_group_idle(g, 2, 200);
    drain(&rx[0]);
    drain(&rx[1]);
    for (int i = 0; i < 2; i++) {
        ap_sender_t *s = g[i];
        printf("member %c: received %u, gaps %u, out of order %u, late %u, queue max %u, "
               "dropped %u, max stall %lld ms\n",
               'A' + i, rx[i].got, rx[i].gaps, rx[i].out_of_order, (unsigned)s->st_late,
               (unsigned)s->st_txq_max, (unsigned)s->st_txq_drop,
               (long long)(s->st_max_stall_us / 1000));
        CHECK(rx[i].out_of_order == 0, "member %c: packets out of order\n", 'A' + i);
        CHECK(s->st_txq_drop == 0 && rx[i].gaps == 0 && rx[i].got == (unsigned)packets,
              "member %c: %u received, %u dropped\n", 'A' + i, rx[i].got,
              (unsigned)s->st_txq_drop);
        CHECK(s->st_txq_max == AP_SENDER_TXQ, "member %c: queue max %u (the hold never ran)\n",
              'A' + i, (unsigned)s->st_txq_max);
    }
    CHECK(ap_sender_clock_skips() == skips, "the stream clock was skipped\n");
    for (int i = 0; i < 2; i++) {
        free_member(g[i], &rx[i]);
    }
}

/* Wi-Fi saturated (the board log: a download competing for the queue):
 * the driver takes half the packets the stream needs, for 3.2 s. The sender must
 * never skip the clock or stall; packets may be dropped. */
static void saturated_test(void)
{
    printf("-- saturated queue, one member\n");
    s_nblocks = 0;
    rx_t rx = {0};
    ap_sender_t *s = member(&rx);
    ap_sender_t *g[1] = {s};
    reset_stream(s, ntp2ts(ntp_now(), AP_SENDER_SAMPLE_RATE), 0, DEFAULT_LEAD_FRAMES);
    static const int16_t silence[AP_SENDER_FRAMES_PER_PACKET * 2];
    unsigned skips = ap_sender_clock_skips();
    s_t0 = ap_now_us();
    /* The driver takes only 60 packets/s on the data socket: half of
     * what the stream needs. */
    s_rate_fd = s->data_fd;
    s_rate_per_s = 60;
    const int packets = 400; /* 3.2 s */
    for (int i = 0; i < packets; i++) {
        if (ap_group_write(g, 1, silence, AP_SENDER_FRAMES_PER_PACKET) != 1) {
            printf("FAIL: the member was dropped\n");
            exit(1);
        }
        drain(&rx);
    }
    int64_t took_ms = elapsed_ms();
    ap_group_idle(g, 1, 300);
    drain(&rx);
    printf("received %u, gaps %u, out of order %u, late %u, queue max %u, dropped %u, "
           "max stall %lld ms, %lld ms for %d packets\n",
           rx.got, rx.gaps, rx.out_of_order, (unsigned)s->st_late, (unsigned)s->st_txq_max,
           (unsigned)s->st_txq_drop, (long long)(s->st_max_stall_us / 1000), (long long)took_ms,
           packets);
    CHECK(ap_sender_clock_skips() == skips, "the stream clock was skipped\n");
    CHECK(rx.out_of_order == 0, "packets out of order\n");
    CHECK(rx.gaps == s->st_txq_drop, "%u missing, %u counted dropped\n", rx.gaps,
          (unsigned)s->st_txq_drop);
    CHECK(s->st_max_stall_us < 100000, "sockets unserviced for %lld ms\n",
          (long long)(s->st_max_stall_us / 1000));
    CHECK(took_ms < 3200 + 1300 + 300, "%lld ms: the hold is not bounded\n",(long long)took_ms);
    s_rate_fd = -1;
    free_member(s, &rx);
}

/* A longer lead (config lead_ms): the transmit queue grows with it, so a
 * 3 s stall that overflows the 2.5 s lead's 1 s queue loses nothing at 6 s.
 * The backlog covers the lead across the sequence number wrap. */
static void lead_test(void)
{
    printf("-- lead\n");
    static const int16_t silence[AP_SENDER_FRAMES_PER_PACKET * 2];
    const int leads[2] = {2500, 6000};
    unsigned dropped[2];
    for (int k = 0; k < 2; k++) {
        s_nblocks = 0;
        rx_t rx = {0};
        ap_sender_t *s = member(&rx);
        ap_sender_t *g[1] = {s};
        CHECK(reset_stream(s, ntp2ts(ntp_now(), AP_SENDER_SAMPLE_RATE), 0, LEAD_FRAMES(leads[k])) == 0,
              "no backlog for %d ms\n", leads[k]);
        s->rtpseq = 65000; /* wraps during the run */
        unsigned skips = ap_sender_clock_skips();
        s_t0 = ap_now_us();
        block(s->data_fd, 300, 3300);
        const int packets = 560; /* 4.5 s */
        for (int i = 0; i < packets; i++) {
            if (ap_group_write(g, 1, silence, AP_SENDER_FRAMES_PER_PACKET) != 1) {
                printf("FAIL: the member was dropped\n");
                exit(1);
            }
            drain(&rx);
        }
        ap_group_idle(g, 1, 300);
        drain(&rx);
        dropped[k] = s->st_txq_drop;
        printf("lead %d ms: queue cap %u, backlog %u, received %u, gaps %u, queue max %u, "
               "dropped %u\n",
               leads[k], (unsigned)s->txq_cap, (unsigned)s->backlog_n, rx.got, rx.gaps,
               (unsigned)s->st_txq_max, (unsigned)s->st_txq_drop);
        CHECK(ap_sender_clock_skips() == skips, "the stream clock was skipped\n");
        CHECK(rx.gaps == s->st_txq_drop, "%u missing, %u counted dropped\n", rx.gaps,
              (unsigned)s->st_txq_drop);
        uint32_t back = s->backlog_n - BACKLOG_EXTRA;
        back = back < s->pkt_count ? back : s->pkt_count;
        CHECK(backlog_get(s, (uint16_t)(s->rtpseq - back)) != NULL,
              "lead %d: packet %u back not kept\n", leads[k], (unsigned)back);
        CHECK(backlog_get(s, (uint16_t)(s->rtpseq - s->backlog_n - 1)) == NULL,
              "lead %d: a packet beyond the backlog is found\n", leads[k]);
        free_member(s, &rx);
    }
    CHECK(dropped[0] > 0, "2.5 s lead: a 3 s stall dropped nothing (test too weak)\n");
    CHECK(dropped[1] == 0, "6 s lead: %u dropped in a 3 s stall\n", dropped[1]);
    s_nblocks = 0;
}

/* ------------------------------------------------------------ keep-alive */

/* A fake receiver's RTSP side: reads requests on the sender's RTSP
 * connection and answers them, or holds the answers back. */
typedef struct {
    int listen_fd, fd;
    char buf[8192];
    size_t len;
    unsigned requests, answered;
    int pending[64]; /* CSeqs not answered yet */
    int npending;
    int64_t hold_from_ms, hold_to_ms; /* answers held back in this window */
    bool dead;                        /* never answers */
    int64_t last_request_ms, max_request_gap_ms; /* between requests reaching it */
    bool timing;                      /* sends a timing request every second */
    int64_t next_timing_ms;
    int timing_fd;
} rtsp_rx_t;

static void rtsp_member(ap_sender_t *s, rtsp_rx_t *r)
{
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    r->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (r->listen_fd < 0 || bind(r->listen_fd, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        listen(r->listen_fd, 1) != 0) {
        perror("listen");
        exit(2);
    }
    socklen_t l = sizeof(a);
    getsockname(r->listen_fd, (struct sockaddr *)&a, &l);
    if (ap_conn_open(&s->rtsp, "127.0.0.1", ntohs(a.sin_port), 1000) != 0) {
        printf("FAIL: RTSP connect\n");
        exit(2);
    }
    r->fd = accept(r->listen_fd, NULL, NULL);
    r->timing_fd = socket(AF_INET, SOCK_DGRAM, 0);
    s_tcp[s_ntcp++] = (tcp_hold_t){.fd = s->rtsp.fd};
    s->next_feedback_us = ap_now_us() + 2000000; /* as after ap_sender_connect */
}

static void rtsp_serve(rtsp_rx_t *r, ap_sender_t *s)
{
    int64_t now = elapsed_ms();
    if (r->timing && now >= r->next_timing_ms) {
        uint8_t req[32] = {0x80, 0xD2, 0, 7};
        struct sockaddr_in to = {0};
        to.sin_family = AF_INET;
        to.sin_port = htons(s->timing_port);
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sendto(r->timing_fd, req, sizeof(req), 0, (struct sockaddr *)&to, sizeof(to));
        r->next_timing_ms = now + 1000;
    }
    uint8_t junk[64];
    while (recv(r->timing_fd, junk, sizeof(junk), MSG_DONTWAIT) > 0) {
    }
    ssize_t n;
    while ((n = recv(r->fd, r->buf + r->len, sizeof(r->buf) - 1 - r->len, MSG_DONTWAIT)) > 0) {
        r->len += (size_t)n;
    }
    for (;;) {
        r->buf[r->len] = 0;
        char *end = strstr(r->buf, "\r\n\r\n");
        if (!end) {
            break;
        }
        size_t hdr = (size_t)(end - r->buf) + 4;
        char *cl = strstr(r->buf, "Content-Length:");
        size_t body = cl && cl < end ? (size_t)atoi(cl + 15) : 0;
        if (r->len < hdr + body) {
            break;
        }
        char *cs = strstr(r->buf, "CSeq:");
        int cseq = cs && cs < end ? atoi(cs + 5) : -1;
        memmove(r->buf, r->buf + hdr + body, r->len - hdr - body);
        r->len -= hdr + body;
        if (r->requests && now - r->last_request_ms > r->max_request_gap_ms) {
            r->max_request_gap_ms = now - r->last_request_ms;
        }
        r->last_request_ms = now;
        r->requests++;
        if (r->npending < 64) {
            r->pending[r->npending++] = cseq;
        }
    }
    bool hold = r->dead || (now >= r->hold_from_ms && now < r->hold_to_ms);
    for (int i = 0; !hold && i < r->npending; i++) {
        char out[128];
        int len = snprintf(out, sizeof(out),
                           "RTSP/1.0 200 OK\r\nCSeq: %d\r\nContent-Length: 0\r\n\r\n",
                           r->pending[i]);
        if (send(r->fd, out, (size_t)len, 0) == len) {
            r->answered++;
        }
    }
    if (!hold) {
        r->npending = 0;
    }
}

/* Streams to n members until `ms` or until one is dropped. Returns the time
 * of the first drop (ms), or -1. */
static int64_t keepalive_run(ap_sender_t **g, rx_t *rx, rtsp_rx_t *rr, size_t n, int64_t ms)
{
    static const int16_t silence[AP_SENDER_FRAMES_PER_PACKET * 2];
    while (elapsed_ms() < ms) {
        int live = ap_group_write(g, n, silence, AP_SENDER_FRAMES_PER_PACKET);
        for (size_t i = 0; i < n; i++) {
            drain(&rx[i]);
            rtsp_serve(&rr[i], g[i]);
        }
        tcp_pump();
        if (live != (int)n) {
            return elapsed_ms();
        }
    }
    return -1;
}

static void keepalive_setup(ap_sender_t **g, rx_t *rx, rtsp_rx_t *rr, size_t n)
{
    s_nblocks = 0;
    s_ntcp = 0;
    s_nshared = 0;
    s_shared_rate = 0;
    uint64_t start = ntp2ts(ntp_now(), AP_SENDER_SAMPLE_RATE);
    for (size_t i = 0; i < n; i++) {
        g[i] = member(&rx[i]);
        reset_stream(g[i], start, 0, DEFAULT_LEAD_FRAMES);
        rtsp_member(g[i], &rr[i]);
    }
    s_t0 = ap_now_us();
}

static void keepalive_free(ap_sender_t **g, rx_t *rx, rtsp_rx_t *rr, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        free_member(g[i], &rx[i]);
        close(rr[i].fd);
        close(rr[i].listen_fd);
        close(rr[i].timing_fd);
    }
    s_ntcp = 0;
    s_nshared = 0;
    s_shared_rate = 0;
}

/* Two members on a Wi-Fi queue that takes 100 packets/s (they need 250) for
 * 14 s: a UDP send that finds the queue full is retried within 2 ms, so a
 * TCP segment only gets out if the sender leaves room for it. The
 * keep-alives must keep reaching the receivers. */
static void priority_test(void)
{
    printf("-- keep-alive through a saturated queue, two members\n");
    rx_t rx[2] = {0};
    rtsp_rx_t rr[2] = {0};
    ap_sender_t *g[2];
    keepalive_setup(g, rx, rr, 2);
    for (int i = 0; i < 2; i++) {
        s_shared[s_nshared++] = g[i]->data_fd;
        s_shared[s_nshared++] = g[i]->control_fd;
        rr[i].timing = true;
    }
    s_sh_tokens = 0;
    s_sh_tokens_us = ap_now_us();
    s_shared_rate = 100;
    int64_t dropped = keepalive_run(g, rx, rr, 2, 14000);
    for (int i = 0; i < 2; i++) {
        printf("member %c: %u requests reached the receiver (longest gap %lld ms), %u answered, "
               "TCP refused %u times; %u packets received, %u dropped\n",
               'A' + i, rr[i].requests, (long long)rr[i].max_request_gap_ms, rr[i].answered,
               s_tcp[i].refused, rx[i].got, (unsigned)g[i]->st_txq_drop);
    }
    CHECK(dropped < 0, "a member was dropped at %lld ms\n", (long long)dropped);
    for (int i = 0; i < 2; i++) {
        CHECK(rr[i].requests >= 5, "member %c: only %u keep-alives got out in 14 s\n", 'A' + i,
              rr[i].requests);
        CHECK(rr[i].max_request_gap_ms < 4500, "member %c: %lld ms without a keep-alive\n",
              'A' + i, (long long)rr[i].max_request_gap_ms);
        CHECK(s_tcp[i].refused <= 1, "member %c: %u keep-alive writes found no room\n", 'A' + i,
              s_tcp[i].refused);
    }
    /* The members take turns at the queue: neither is starved. */
    CHECK(rx[0].got * 2 > rx[1].got && rx[1].got * 2 > rx[0].got,
          "unfair share: %u and %u packets\n", rx[0].got, rx[1].got);
    keepalive_free(g, rx, rr, 2);
}

/* The first 8 s of TCP attempts all refused (the keep-alives pile up in
 * lwIP), then the saturated queue as above: the sender must keep writing,
 * since each write retries what is stuck, and get through soon after,
 * not at lwIP's backed-off retransmit. */
static void tcp_refused_test(void)
{
    printf("-- keep-alive after 8 s of refused TCP sends\n");
    rx_t rx[1] = {0};
    rtsp_rx_t rr[1] = {0};
    ap_sender_t *g[1];
    keepalive_setup(g, rx, rr, 1);
    s_shared[s_nshared++] = g[0]->data_fd;
    s_shared[s_nshared++] = g[0]->control_fd;
    rr[0].timing = true;
    s_sh_tokens = 0;
    s_sh_tokens_us = ap_now_us();
    s_shared_rate = 60;
    s_tcp_refuse_to_ms = 8000;
    unsigned first_after = 0;
    int64_t first_after_ms = -1;
    static const int16_t silence[AP_SENDER_FRAMES_PER_PACKET * 2];
    int64_t dropped = -1;
    while (elapsed_ms() < 12000 && dropped < 0) {
        if (ap_group_write(g, 1, silence, AP_SENDER_FRAMES_PER_PACKET) != 1) {
            dropped = elapsed_ms();
        }
        drain(&rx[0]);
        rtsp_serve(&rr[0], g[0]);
        tcp_pump();
        if (first_after_ms < 0 && rr[0].requests > first_after) {
            if (elapsed_ms() >= 8000) {
                first_after_ms = elapsed_ms();
            }
            first_after = rr[0].requests;
        }
    }
    printf("%u requests reached the receiver, the first after the refusals at %lld ms; "
           "%u answered, TCP refused %u times\n",
           rr[0].requests, (long long)first_after_ms, rr[0].answered, s_tcp[0].refused);
    CHECK(dropped < 0, "the member was dropped at %lld ms\n", (long long)dropped);
    CHECK(first_after_ms >= 8000 && first_after_ms < 10000,
          "keep-alives got through at %lld ms (refusals ended at 8000)\n",
          (long long)first_after_ms);
    s_tcp_refuse_to_ms = 0;
    keepalive_free(g, rx, rr, 1);
}

/* Answers held back 12 s. Two cases, one rule each: every UDP send refused
 * meanwhile and the receiver sends nothing else (congested time does not
 * count); or no congestion but timing requests keep coming (a receiver
 * still heard gets 30 s). The member must survive both. */
static void withheld_test(bool congested_link, bool timing)
{
    printf("-- keep-alive answers held back for 12 s, %s, %s\n",
           congested_link ? "every send refused" : "no congestion",
           timing ? "timing requests heard" : "nothing else heard");
    rx_t rx[1] = {0};
    rtsp_rx_t rr[1] = {0};
    ap_sender_t *g[1];
    keepalive_setup(g, rx, rr, 1);
    if (congested_link) {
        block(g[0]->data_fd, 1000, 13000);
        block(g[0]->control_fd, 1000, 13000);
        block(g[0]->timing_fd, 1000, 13000);
    }
    rr[0].timing = timing;
    rr[0].hold_from_ms = 1000;
    rr[0].hold_to_ms = 13000;
    int64_t dropped = keepalive_run(g, rx, rr, 1, 16000);
    printf("%u requests, %u answered, dropped at %lld ms; %u packets received, %u dropped\n",
           rr[0].requests, rr[0].answered, (long long)dropped, rx[0].got,
           (unsigned)g[0]->st_txq_drop);
    CHECK(dropped < 0, "the member was dropped at %lld ms\n", (long long)dropped);
    CHECK(rr[0].answered >= 6, "only %u answers\n", rr[0].answered);
    keepalive_free(g, rx, rr, 1);
}

/* The millisecond stamps wrap every 49.7 days: stale ones must not read as
 * a quiet or as congestion, whatever the uptime. */
static void wrap_test(void)
{
    printf("-- stale quiet and congestion stamps\n");
    uint32_t saved_quiet = s_quiet_until_ms, saved_refused = s_refused_ms;
    s_quiet_until_ms = now_ms() + 0x40000000u;
    s_refused_ms = now_ms() - 0x40000000u;
    CHECK(!tx_quiet(), "a quiet 12 days ahead holds audio back\n");
    CHECK(!congested(), "a refusal 12 days ago counts as congestion\n");
    s_quiet_until_ms = now_ms() - 0x80000000u;
    s_refused_ms = now_ms() + 5;
    CHECK(!tx_quiet() && !congested(), "stamps half a wrap away count\n");
    s_quiet_until_ms = now_ms() + RTSP_QUIET_MS;
    note_refused();
    CHECK(tx_quiet() && congested(), "a current quiet or refusal is not seen\n");
    s_quiet_until_ms = saved_quiet;
    s_refused_ms = saved_refused;
}

/* The sync packet's NTP time is on the clock our timing replies give: the
 * receiver maps RTP time to its own clock through them. (Until 2026-12-14 a
 * 32-bit start_ts wrapped it to a time 70 years before that clock.) */
static void sync_clock_test(void)
{
    printf("-- sync packet clock\n");
    s_nblocks = 0;
    rx_t rx[2] = {0};
    ap_sender_t *g[2] = {member(&rx[0]), member(&rx[1])};
    reset_stream(g[0], ntp2ts(ntp_now(), AP_SENDER_SAMPLE_RATE), 0, DEFAULT_LEAD_FRAMES);
    static const int16_t silence[AP_SENDER_FRAMES_PER_PACKET * 2];
    s_t0 = ap_now_us();
    for (int i = 0; i < 50; i++) {
        ap_group_write(g, 1, silence, AP_SENDER_FRAMES_PER_PACKET);
    }
    g[1]->rtsp.fd = -1; /* joins without RTSP: position it as flush_to would */
    reset_stream(g[1], g[0]->start_ts, g[0]->head_ts - g[0]->start_ts, g[0]->lead);
    for (int k = 0; k < 2; k++) {
        uint8_t pkt[64];
        ssize_t n;
        while ((n = recv(rx[k].ctrl, pkt, sizeof(pkt), MSG_DONTWAIT)) > 0) {
        }
        send_sync(g[k]);
        n = recv(rx[k].ctrl, pkt, sizeof(pkt), 0);
        uint64_t ntp = ((uint64_t)get_be16(pkt + 8) << 48) | ((uint64_t)get_be16(pkt + 10) << 32) |
                       ((uint64_t)get_be16(pkt + 12) << 16) | get_be16(pkt + 14);
        int64_t diff_ms = ((int64_t)(ntp >> 32) - (int64_t)(ntp_now() >> 32)) * 1000;
        printf("member %d: sync NTP %lld ms from our clock\n", k, (long long)diff_ms);
        CHECK(n == 20 && pkt[1] == 0xD4, "member %d: no sync packet\n", k);
        CHECK(diff_ms >= -2000 && diff_ms <= 2000,
              "member %d: sync NTP %lld ms away from the timing clock\n", k, (long long)diff_ms);
    }
    free_member(g[0], &rx[0]);
    free_member(g[1], &rx[1]);
}

/* A resend asked for that is no longer in the backlog gets the 8-byte "not
 * kept" answer (80 d6 00 01, seq, 00 00), once per request; one still kept
 * is sent. Without the answer a HomePod can ask for the packet every 100 ms
 * until the next FLUSH. */
static void not_kept_test(void)
{
    printf("-- resend of a packet no longer kept\n");
    s_nblocks = 0;
    rx_t rx[1] = {0};
    ap_sender_t *g[1] = {member(&rx[0])};
    reset_stream(g[0], ntp2ts(ntp_now(), AP_SENDER_SAMPLE_RATE), 0, DEFAULT_LEAD_FRAMES);
    uint16_t first = g[0]->rtpseq;
    static const int16_t silence[AP_SENDER_FRAMES_PER_PACKET * 2];
    s_t0 = ap_now_us();
    for (int i = 0; i < 20; i++) {
        ap_group_write(g, 1, silence, AP_SENDER_FRAMES_PER_PACKET);
    }
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons(g[0]->control_port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (int k = 0; k < 2; k++) {
        /* Two packets from before the stream (never kept), then one kept. */
        uint8_t req[8] = {0x80, 0xD5, 0, 1};
        put_be16(req + 4, k == 0 ? (uint16_t)(first - 50) : (uint16_t)(first + 5));
        put_be16(req + 6, k == 0 ? 2 : 1);
        sendto(rx[0].ctrl, req, sizeof(req), 0, (struct sockaddr *)&to, sizeof(to));
    }
    ap_group_idle(g, 1, 100);
    drain(&rx[0]);
    printf("%u not-kept answers, %u resends\n", rx[0].not_kept, rx[0].resends);
    CHECK(rx[0].not_kept == 2, "%u not-kept answers (expected 2)\n", rx[0].not_kept);
    for (unsigned k = 0; k < rx[0].not_kept && k < 2; k++) {
        CHECK(rx[0].not_kept_seq[k] == (uint16_t)(first - 50 + k), "not-kept answer %u is for %u\n",
              k, rx[0].not_kept_seq[k]);
    }
    CHECK(rx[0].resends == 1 && rx[0].resend_seq[0] == (uint16_t)(first + 5),
          "%u resends (expected 1, of %u)\n", rx[0].resends, (uint16_t)(first + 5));
    CHECK(g[0]->st_rtx_miss == 2 && g[0]->st_rtx_not_kept == 2 && g[0]->st_rtx_sent == 1,
          "stats: %u too old, %u not kept, %u sent\n", (unsigned)g[0]->st_rtx_miss,
          (unsigned)g[0]->st_rtx_not_kept, (unsigned)g[0]->st_rtx_sent);
    free_member(g[0], &rx[0]);
}

/* A receiver that is gone: no answers, no timing requests, no congestion.
 * It must still be dropped after about 10 s. */
static void dead_test(void)
{
    printf("-- silent receiver\n");
    rx_t rx[1] = {0};
    rtsp_rx_t rr[1] = {0};
    ap_sender_t *g[1];
    keepalive_setup(g, rx, rr, 1);
    rr[0].dead = true;
    int64_t dropped = keepalive_run(g, rx, rr, 1, 16000);
    printf("%u requests, dropped at %lld ms\n", rr[0].requests, (long long)dropped);
    CHECK(dropped >= 9500 && dropped <= 13000, "dropped at %lld ms (expected about 10 s)\n",
          (long long)dropped);
    keepalive_free(g, rx, rr, 1);
}

/* ------------------------------------------------------------ ALAC */

static uint32_t get_bits(const uint8_t *p, size_t *bit, int n)
{
    uint32_t v = 0;
    for (int i = 0; i < n; i++, (*bit)++) {
        v = (v << 1) | ((p[*bit >> 3] >> (7 - (*bit & 7))) & 1);
    }
    return v;
}

/* Reads a verbatim frame back field by field. */
static void alac_test(void)
{
    printf("-- ALAC verbatim frame\n");
    int16_t pcm[AP_SENDER_FRAMES_PER_PACKET * 2];
    for (int i = 0; i < AP_SENDER_FRAMES_PER_PACKET * 2; i++) {
        pcm[i] = (int16_t)(i * 7919 - 32768 + (i & 1) * 12345);
    }
    pcm[0] = -32768;
    pcm[1] = 32767;
    uint8_t out[PAYLOAD_MAX];
    size_t len = alac_verbatim(pcm, out);
    size_t bit = 0;
    CHECK(len == 1412, "frame is %zu bytes\n", len);
    CHECK(get_bits(out, &bit, 3) == 1, "not a CPE element\n");
    CHECK(get_bits(out, &bit, 4) == 0, "instance\n");
    CHECK(get_bits(out, &bit, 12) == 0, "unused bits\n");
    CHECK(get_bits(out, &bit, 1) == 0, "partial frame flag\n");
    CHECK(get_bits(out, &bit, 2) == 0, "bytes shifted\n");
    CHECK(get_bits(out, &bit, 1) == 1, "escape flag\n");
    int bad = 0;
    for (int i = 0; i < AP_SENDER_FRAMES_PER_PACKET * 2; i++) {
        bad += (int16_t)get_bits(out, &bit, 16) != pcm[i];
    }
    CHECK(bad == 0, "%d samples differ\n", bad);
    CHECK(get_bits(out, &bit, 3) == 7, "no END tag\n");
    CHECK((bit + 7) / 8 == len, "%zu bits for %zu bytes\n", bit, len);
}

/* Receives every data packet waiting on r, by sequence number from first. */
static void collect(rx_t *r, uint16_t first, uint8_t (*pkts)[PACKET_BYTES], size_t *lens, int cap)
{
    uint8_t buf[2048];
    ssize_t n;
    while ((n = recv(r->data, buf, sizeof(buf), MSG_DONTWAIT)) >= 4) {
        int idx = (uint16_t)(get_be16(buf + 2) - first);
        if (idx < cap && (size_t)n <= PACKET_BYTES) {
            memcpy(pkts[idx], buf, (size_t)n);
            lens[idx] = (size_t)n;
        }
    }
}

/* The payload of a data packet as the receiver decrypts it (0: bad tag). */
static size_t open_packet(const ap_sender_t *s, const uint8_t *pkt, size_t len, uint8_t *out)
{
    if (len < RTP_HEADER + 24) {
        return 0;
    }
    size_t plen = len - RTP_HEADER - 24;
    uint8_t nonce[12] = {0};
    memcpy(nonce + 4, pkt + len - 8, 8);
    return ap_chachapoly_decrypt(s->shk, nonce, pkt + 4, 8, pkt + RTP_HEADER, plen,
                                 pkt + RTP_HEADER + plen, out) == 0
               ? plen
               : 0;
}

/* Two ALAC members: each packet is encoded once for the group, both
 * receivers decrypt the same compressed frame, equal to what a separate
 * encoder makes of the same audio, and a resend repeats a packet exactly,
 * whatever its length. */
static void alac_group_test(void)
{
    printf("-- ALAC group\n");
    s_nblocks = 0;
    enum { PACKETS = 60 };
    rx_t rx[2] = {0};
    ap_sender_t *g[2] = {member(&rx[0]), member(&rx[1])};
    g[0]->alac = g[1]->alac = true;
    uint64_t start = ntp2ts(ntp_now(), AP_SENDER_SAMPLE_RATE);
    reset_stream(g[0], start, 0, DEFAULT_LEAD_FRAMES);
    reset_stream(g[1], start, 0, DEFAULT_LEAD_FRAMES);
    uint16_t first[2] = {g[0]->rtpseq, g[1]->rtpseq};

    /* Two tones and a little noise, louder packet by packet (sizes vary);
     * every fifth packet is loud noise, which goes out uncompressed. */
    static int16_t pcm[PACKETS][AP_SENDER_FRAMES_PER_PACKET * 2];
    uint32_t seed = 1;
    for (int p = 0; p < PACKETS; p++) {
        for (int i = 0; i < AP_SENDER_FRAMES_PER_PACKET; i++) {
            seed = seed * 1664525u + 1013904223u;
            int noise = (int)(seed >> 16) - 32768;
            double t = (double)(p * AP_SENDER_FRAMES_PER_PACKET + i) / AP_SENDER_SAMPLE_RATE;
            double a = 300.0 * (p % 10 + 1);
            if (p % 5 == 4) {
                pcm[p][2 * i] = (int16_t)noise;
                seed = seed * 1664525u + 1013904223u;
                pcm[p][2 * i + 1] = (int16_t)((int)(seed >> 16) - 32768);
            } else {
                pcm[p][2 * i] = (int16_t)(a * sin(2 * M_PI * 440 * t) + noise / 512);
                pcm[p][2 * i + 1] = (int16_t)(a * sin(2 * M_PI * 660 * t) + noise / 1024);
            }
        }
    }
    static uint8_t pkts[2][PACKETS][PACKET_BYTES];
    static size_t lens[2][PACKETS];
    memset(lens, 0, sizeof(lens));
    uint32_t encodes = s_alac_encodes;
    s_t0 = ap_now_us();
    for (int p = 0; p < PACKETS; p++) {
        if (ap_group_write(g, 2, pcm[p], AP_SENDER_FRAMES_PER_PACKET) != 2) {
            printf("FAIL: a member was dropped\n");
            exit(1);
        }
        for (int i = 0; i < 2; i++) {
            collect(&rx[i], first[i], pkts[i], lens[i], PACKETS);
        }
    }
    ap_group_idle(g, 2, 50);
    for (int i = 0; i < 2; i++) {
        collect(&rx[i], first[i], pkts[i], lens[i], PACKETS);
    }
    CHECK(s_alac_encodes - encodes == PACKETS, "%u encodes for %d packets in 2 rooms\n",
          (unsigned)(s_alac_encodes - encodes), PACKETS);

    alac_enc_t *ref = alac_enc_create(AP_SENDER_FRAMES_PER_PACKET);
    unsigned bad = 0, missing = 0, escapes = 0;
    size_t total = 0;
    for (int p = 0; p < PACKETS; p++) {
        const uint8_t *want;
        size_t want_len = alac_enc_encode(ref, pcm[p], AP_SENDER_FRAMES_PER_PACKET, &want);
        escapes += alac_enc_last_was_escape(ref);
        total += want_len;
        for (int i = 0; i < 2; i++) {
            uint8_t pt[PAYLOAD_MAX];
            size_t n = lens[i][p] ? open_packet(g[i], pkts[i][p], lens[i][p], pt) : 0;
            missing += lens[i][p] == 0;
            bad += lens[i][p] && (n != want_len || memcmp(pt, want, n) != 0);
        }
    }
    alac_enc_destroy(ref);
    printf("%d packets: %zu bytes of ALAC (%.0f%% of PCM), %u uncompressed\n", PACKETS, total,
           100.0 * (double)total / (PACKETS * PCM_BYTES), escapes);
    CHECK(missing == 0 && bad == 0, "%u packets missing, %u differ from the reference\n", missing,
          bad);
    CHECK(escapes == PACKETS / 5, "%u uncompressed packets, expected %d\n", escapes, PACKETS / 5);
    /* 48 tone packets at well under half size, 12 noise ones at 1412. */
    CHECK(total < PACKETS * PCM_BYTES * 7 / 10, "only %zu bytes saved\n",
          PACKETS * PCM_BYTES - total);

    /* Member A's receiver asks again for packets 7..9 (one uncompressed). */
    uint8_t req[8] = {0x80, 0xD5, 0, 1};
    put_be16(req + 4, (uint16_t)(first[0] + 7));
    put_be16(req + 6, 3);
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons(g[0]->control_port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(rx[0].ctrl, req, sizeof(req), 0, (struct sockaddr *)&to, sizeof(to));
    ap_group_idle(g, 2, 50);
    unsigned resent = 0, same = 0;
    uint8_t buf[2048];
    ssize_t n;
    while ((n = recv(rx[0].ctrl, buf, sizeof(buf), MSG_DONTWAIT)) >= 4) {
        if (buf[1] != 0xD6) {
            continue; /* a sync */
        }
        int idx = (uint16_t)(get_be16(buf + 2) - first[0]);
        resent++;
        same += idx >= 7 && idx <= 9 && (size_t)n == 4 + lens[0][idx] &&
                memcmp(buf + 4, pkts[0][idx], lens[0][idx]) == 0;
    }
    CHECK(resent == 3 && same == 3, "%u resends, %u equal to the packets sent\n", resent, same);
    CHECK(lens[0][7] != lens[0][9], "resent packets all the same size (%zu)\n", lens[0][7]);

    for (int i = 0; i < 2; i++) {
        free_member(g[i], &rx[i]);
    }
}

/* ap_sender_test --alac-dump in.raw out.bin: verbatim frames of 352 frames
 * of s16le stereo, back to back, for comparing with another encoder. */
static int alac_dump(const char *in, const char *out)
{
    FILE *fi = fopen(in, "rb"), *fo = fopen(out, "wb");
    if (!fi || !fo) {
        return 1;
    }
    int16_t pcm[AP_SENDER_FRAMES_PER_PACKET * 2];
    uint8_t frame[PAYLOAD_MAX];
    while (fread(pcm, 4, AP_SENDER_FRAMES_PER_PACKET, fi) == AP_SENDER_FRAMES_PER_PACKET) {
        fwrite(frame, 1, alac_verbatim(pcm, frame), fo);
    }
    fclose(fi);
    fclose(fo);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "--alac-dump") == 0) {
        return alac_dump(argv[2], argv[3]);
    }
    alac_test();
    alac_group_test();
    bursts_test();
    catchup_test();
    saturated_test();
    lead_test();
    wrap_test();
    not_kept_test();
    sync_clock_test();
    if (!getenv("AP_TEST_QUICK")) {
        priority_test();
        tcp_refused_test();
        withheld_test(true, false);
        withheld_test(false, true);
        dead_test();
    }
    printf(s_failures ? "%d FAILED\n" : "all passed\n", s_failures);
    return s_failures ? 1 : 0;
}
