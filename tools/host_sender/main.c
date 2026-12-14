/* Host test driver for the AirPlay sender core.
 *
 *   ap_send <ip> [seconds=3] [volume%=30] [file]
 *     Streams a 440 Hz tone, an MP3/FLAC/WAV file, or raw 44.1 kHz s16le
 *     stereo PCM (any other extension) to the receiver.
 *   ap_send --decode <file> <out.raw>
 *     Decodes a file to raw 44.1 kHz s16le stereo without any network.
 *   ap_send --srp <a_hex> <salt_hex> <B_hex>
 *     Prints A, M1, K for comparing against srptools. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "airplay_sender.h"
#include "ap_platform.h"
#include "audio_file.h"
#include "srp_client.h"

int ap_host_debug = 0;

static size_t unhex(const char *s, uint8_t *out, size_t cap)
{
    size_t n = strlen(s) / 2;
    if (n > cap) n = cap;
    for (size_t i = 0; i < n; i++) sscanf(s + 2 * i, "%2hhx", &out[i]);
    return n;
}

static void hex(const char *label, const uint8_t *p, size_t n)
{
    printf("%s=", label);
    for (size_t i = 0; i < n; i++) printf("%02x", p[i]);
    printf("\n");
}

static int srp_mode(int argc, char **argv)
{
    static uint8_t a[64], salt[64], b[512];
    size_t al = unhex(argv[2], a, sizeof(a));
    size_t sl = unhex(argv[3], salt, sizeof(salt));
    size_t bl = unhex(argv[4], b, sizeof(b));
    srp_client_result_t r;
    if (srp_client_compute("Pair-Setup", "3939", a, al, salt, sl, b, bl, &r) != 0) {
        fprintf(stderr, "srp failed\n");
        return 1;
    }
    hex("A", r.pub_a, r.pub_a_len);
    hex("M1", r.proof, 64);
    hex("K", r.session_key, 64);
    hex("M2", r.expected_server_proof, 64);
    return 0;
}

/* Forward-only FILE source, to check decoders work on streams (HTTP). */
typedef struct {
    FILE *f;
    int64_t pos;
} fwd_t;
static size_t fwd_read(void *c, void *buf, size_t n)
{
    fwd_t *x = c;
    size_t r = fread(buf, 1, n, x->f);
    x->pos += (int64_t)r;
    return r;
}
static int fwd_seek(void *c, int64_t off, int origin)
{
    fwd_t *x = c;
    int64_t target = origin == 0 ? off : origin == 1 ? x->pos + off : -1;
    if (target < x->pos) {
        fprintf(stderr, "backward/end seek refused (origin %d, off %lld)\n", origin, (long long)off);
        return -1;
    }
    char tmp[4096];
    while (x->pos < target) {
        size_t want = (size_t)(target - x->pos) < sizeof(tmp) ? (size_t)(target - x->pos) : sizeof(tmp);
        if (fwd_read(c, tmp, want) != want) return -1;
    }
    return 0;
}
static int fwd_tell(void *c, int64_t *p)
{
    *p = ((fwd_t *)c)->pos;
    return 0;
}
static void fwd_close(void *c)
{
    fclose(((fwd_t *)c)->f);
    free(c);
}
static const audio_io_t FWD_IO = {fwd_read, fwd_seek, fwd_tell, fwd_close};

/* Experiments compiled into ap_send (AP_SENDER_PROBE, airplay_sender.c). */
extern int ap_probe_withhold_every;
extern int ap_probe_max_back;
extern int ap_probe_withhold_reply;
void ap_probe_report_all(void);
extern int ap_probe_sync_wrap, ap_probe_sync_late_ms, ap_probe_timing_late_ms;
extern double ap_probe_late_from_s;
extern int ap_probe_timing_hold_ms;

int main(int argc, char **argv)
{
    if (getenv("AP_DEBUG")) ap_host_debug = 1;
    /* --alac anywhere: send ALAC (compressed) instead of PCM. Taken out
     * before the positional arguments are read. */
    int alac = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--alac") == 0) {
            alac = 1;
            memmove(&argv[i], &argv[i + 1], (size_t)(argc - i) * sizeof(*argv));
            argc--;
            i--;
        }
    }
    if (argc >= 5 && strcmp(argv[1], "--srp") == 0) return srp_mode(argc, argv);
    if (argc >= 4 && (strcmp(argv[1], "--decode") == 0 || strcmp(argv[1], "--decode-fwd") == 0)) {
        audio_file_t *f;
        if (strcmp(argv[1], "--decode-fwd") == 0) {
            fwd_t *x = calloc(1, sizeof(*x));
            x->f = fopen(argv[2], "rb");
            if (!x->f) return 1;
            f = audio_file_open_io(&FWD_IO, x, argv[2]);
        } else {
            f = audio_file_open(argv[2]);
        }
        FILE *out = fopen(argv[3], "wb");
        if (!f || !out) return 1;
        int16_t pcm[1024 * 2];
        size_t n, total = 0;
        while ((n = audio_file_read(f, pcm, 1024)) > 0) {
            fwrite(pcm, 4, n, out);
            total += n;
        }
        fprintf(stderr, "%u Hz %u ch -> %zu frames at 44100\n", audio_file_source_rate(f),
                audio_file_source_channels(f), total);
        const audio_meta_t *m = audio_file_meta(f);
        fprintf(stderr, "title=[%s] artist=[%s] album=[%s]\n", m->title, m->artist, m->album);
        audio_file_close(f);
        fclose(out);
        return 0;
    }
    if (argc < 2) {
        fprintf(stderr, "usage: %s [--alac] <ip>[,<ip>...] [seconds] [volume%%] [file]\n"
                        "  --alac sends ALAC (lossless, about a third smaller) instead of PCM\n"
                        "  several IPs play in sync; AP_JOIN_AFTER=<s> connects the second one\n"
                        "  that many seconds into the stream (tests joining a playing group)\n",
                argv[0]);
        return 2;
    }
    const char *ip = argv[1];
    double seconds = argc > 2 ? atof(argv[2]) : 3.0;
    float volume = argc > 3 ? (float)atof(argv[3]) : 30.0f;
    FILE *raw = NULL;
    audio_file_t *af = NULL;
    if (argc > 4) {
        if (audio_file_is_supported(argv[4])) {
            af = audio_file_open(argv[4]);
            if (!af) {
                fprintf(stderr, "cannot decode %s\n", argv[4]);
                return 1;
            }
            fprintf(stderr, "decoding %u Hz, %u channels\n", audio_file_source_rate(af),
                    audio_file_source_channels(af));
        } else {
            raw = fopen(argv[4], "rb");
        }
    }

    fprintf(stderr, "to %s for %.1f s at volume %.0f%%, %s, %s\n", ip, seconds, (double)volume,
            alac ? "ALAC" : "PCM", argc > 4 ? argv[4] : "440 Hz tone");
    ap_sender_config_t cfg = {.name = "Vyknoll", .device_id = "02:56:59:48:4F:53", /* not the boards' */
                              .alac = alac};
    /* AP_LEAD_MS=<ms>: lead; AP_LATENCY=<min>,<max>: SETUP latencyMin/Max
     * in frames; AP_HOLD=<at_s>,<dur_s>: refuse every UDP send for dur_s
     * seconds from at_s into the stream (a Wi-Fi stall); AP_WITHHOLD=<n>:
     * never send one packet in n and log when the receiver asks for it
     * (AP_WITHHOLD_REPLY=1: answer those requests "not kept");
     * AP_MAX_BACK=<n>: treat packets more than n back as no longer kept. */
    if (getenv("AP_LEAD_MS")) cfg.lead_ms = atoi(getenv("AP_LEAD_MS"));
    if (getenv("AP_LATENCY")) sscanf(getenv("AP_LATENCY"), "%d,%d", &cfg.latency_min, &cfg.latency_max);
    if (getenv("AP_WITHHOLD_REPLY")) ap_probe_withhold_reply = atoi(getenv("AP_WITHHOLD_REPLY"));
    if (getenv("AP_MAX_BACK")) ap_probe_max_back = atoi(getenv("AP_MAX_BACK"));
    /* AP_SYNC_WRAP=1: the old sync NTP (32-bit start_ts); AP_SYNC_LATE and
     * AP_TIMING_LATE=<ms>[,<from_s>]: syncs / timing replies as if they had
     * waited ms in the driver queue, from from_s seconds in. */
    if (getenv("AP_SYNC_WRAP")) ap_probe_sync_wrap = atoi(getenv("AP_SYNC_WRAP"));
    if (getenv("AP_SYNC_LATE"))
        sscanf(getenv("AP_SYNC_LATE"), "%d,%lf", &ap_probe_sync_late_ms, &ap_probe_late_from_s);
    if (getenv("AP_TIMING_HOLD"))
        sscanf(getenv("AP_TIMING_HOLD"), "%d,%lf", &ap_probe_timing_hold_ms, &ap_probe_late_from_s);
    if (getenv("AP_TIMING_LATE"))
        sscanf(getenv("AP_TIMING_LATE"), "%d,%lf", &ap_probe_timing_late_ms, &ap_probe_late_from_s);
    if (getenv("AP_WITHHOLD")) ap_probe_withhold_every = atoi(getenv("AP_WITHHOLD"));
    double hold_at = -1, hold_dur = 0;
    if (getenv("AP_HOLD")) sscanf(getenv("AP_HOLD"), "%lf,%lf", &hold_at, &hold_dur);
    enum { MAX_RX = 8 };
    ap_sender_t *group[MAX_RX] = {0};
    char *ips[MAX_RX];
    size_t n = 0;
    char *list = strdup(ip);
    for (char *tok = strtok(list, ","); tok && n < MAX_RX; tok = strtok(NULL, ",")) {
        ips[n++] = tok;
    }
    double join_after = getenv("AP_JOIN_AFTER") ? atof(getenv("AP_JOIN_AFTER")) : -1;
    size_t start_now = (join_after >= 0 && n > 1) ? 1 : n;
    for (size_t i = 0; i < start_now; i++) {
        group[i] = ap_sender_create(&cfg);
        if (!group[i] || ap_sender_connect(group[i], ips[i], 7000) != 0) {
            fprintf(stderr, "connect to %s failed\n", ips[i]);
            return 1;
        }
        ap_sender_set_volume_pct(group[i], volume);
    }
    if (ap_group_flush(group, start_now) != (int)start_now) {
        fprintf(stderr, "flush failed\n");
        return 1;
    }
    for (size_t i = 0; i < start_now && af; i++) {
        const audio_meta_t *m = audio_file_meta(af);
        if (m->title[0] || m->artist[0] || m->album[0]) {
            int rc = ap_sender_set_metadata(group[i], m->title, m->artist, m->album);
            fprintf(stderr, "metadata -> %d\n", rc);
        }
        if (audio_file_length_frames(af)) {
            int rc = ap_sender_set_progress(group[i], 0, audio_file_length_frames(af));
            fprintf(stderr, "progress -> %d\n", rc);
        }
    }

    int64_t t_start = ap_now_us();
    fprintf(stderr, "stream starts; lead %d ms: sound expected at +%d ms\n",
            ap_sender_lead_ms(group[0]), ap_sender_lead_ms(group[0]));
    int16_t buf[352 * 2];
    long total = (long)(seconds * 44100);
    double phase = 0;
    size_t members = start_now;
    for (long done = 0; done < total; done += 352) {
        if (members < n && done >= (long)(join_after * 44100)) {
            /* Joining connects synchronously here (about a second), which the
             * playing members ride out on their 1.5 s buffer. */
            ap_sender_t *j = ap_sender_create(&cfg);
            if (j && ap_sender_connect(j, ips[members], 7000) == 0) {
                ap_sender_set_volume_pct(j, volume);
                int rc = ap_group_join(group, members, j);
                fprintf(stderr, "%s joined -> %d\n", ips[members], rc);
                group[members] = j;
            } else {
                fprintf(stderr, "join %s failed\n", ips[members]);
            }
            members++;
        }
        if (hold_at >= 0 && done >= (long)(hold_at * 44100)) {
            fprintf(stderr, "refusing sends for %.1f s\n", hold_dur);
            ap_sender_stall((int)(hold_dur * 1000));
            hold_at = -1;
        }
        if (af) {
            size_t got = audio_file_read(af, buf, 352);
            if (got == 0) break;
            if (got < 352) memset(buf + got * 2, 0, (352 - got) * 4);
        } else if (raw) {
            size_t got = fread(buf, 4, 352, raw);
            if (got == 0) break;
            if (got < 352) memset(buf + got * 2, 0, (352 - got) * 4);
        } else {
            for (int i = 0; i < 352; i++) {
                int16_t v = (int16_t)(4000 * sin(phase));
                phase += 2 * M_PI * 440 / 44100;
                buf[2 * i] = buf[2 * i + 1] = v;
            }
        }
        int live = ap_group_write(group, members, buf, 352);
        if (live == 0) {
            fprintf(stderr, "stream failed\n");
            return 1;
        }
    }
    if (af) audio_file_close(af);
    int live = ap_group_drain(group, members);
    fprintf(stderr, "%d of %zu receivers still connected after %.1f s\n", live, members,
            (double)(ap_now_us() - t_start) / 1e6);
    ap_probe_report_all();
    for (size_t i = 0; i < members; i++) {
        ap_sender_destroy(group[i]);
    }
    fprintf(stderr, "done\n");
    return 0;
}
