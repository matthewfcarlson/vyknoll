/* Host test for the sender's transmit queue: a two-member group streams to
 * fake receivers on loopback while a fake sendto() refuses sends with
 * ENOMEM in bursts (what the ESP32's Wi-Fi driver does when its transmit
 * queue is full). No network traffic leaves the machine.
 *
 *   cmake --build build/host_sender && build/host_sender/ap_sender_test
 *
 * Checks: packets arrive in order; a burst shorter than the queue loses
 * nothing; a longer one drops exactly the oldest packets (counted); one
 * member stuck does not delay the other; a resend asked for during a burst
 * goes out after it; the loop never stalls and the stream clock is never
 * skipped. */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/types.h>

static ssize_t fake_sendto(int fd, const void *buf, size_t len, int flags,
                           const struct sockaddr *to, socklen_t tolen);
#define AP_SENDTO fake_sendto

#include "airplay_sender.c"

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

static ssize_t fake_sendto(int fd, const void *buf, size_t len, int flags,
                           const struct sockaddr *to, socklen_t tolen)
{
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
    uint32_t start = ntp2ts(ntp_now(), AP_SENDER_SAMPLE_RATE);
    reset_stream(g[0], start, 0);
    reset_stream(g[1], start, 0);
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
    uint32_t start = ntp2ts(ntp_now(), AP_SENDER_SAMPLE_RATE);
    reset_stream(g[0], start, 0);
    reset_stream(g[1], start, 0);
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
    reset_stream(s, ntp2ts(ntp_now(), AP_SENDER_SAMPLE_RATE), 0);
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

int main(void)
{
    bursts_test();
    catchup_test();
    saturated_test();
    printf(s_failures ? "%d FAILED\n" : "all passed\n", s_failures);
    return s_failures ? 1 : 0;
}
