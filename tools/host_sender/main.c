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

int main(int argc, char **argv)
{
    if (getenv("AP_DEBUG")) ap_host_debug = 1;
    if (argc >= 5 && strcmp(argv[1], "--srp") == 0) return srp_mode(argc, argv);
    if (argc >= 4 && strcmp(argv[1], "--decode") == 0) {
        audio_file_t *f = audio_file_open(argv[2]);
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
        audio_file_close(f);
        fclose(out);
        return 0;
    }
    if (argc < 2) {
        fprintf(stderr, "usage: %s <ip> [seconds] [volume%%] [file.raw]\n", argv[0]);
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

    ap_sender_config_t cfg = {.name = "Vyknoll", .device_id = "02:56:59:4B:4E:4C"};
    ap_sender_t *s = ap_sender_create(&cfg);
    if (!s || ap_sender_connect(s, ip, 7000) != 0) {
        fprintf(stderr, "connect failed\n");
        return 1;
    }
    ap_sender_set_volume_pct(s, volume);

    int16_t buf[352 * 2];
    long total = (long)(seconds * 44100);
    double phase = 0;
    for (long done = 0; done < total; done += 352) {
        if (af) {
            size_t n = audio_file_read(af, buf, 352);
            if (n == 0) break;
            if (n < 352) memset(buf + n * 2, 0, (352 - n) * 4);
        } else if (raw) {
            size_t n = fread(buf, 4, 352, raw);
            if (n == 0) break;
            if (n < 352) memset(buf + n * 2, 0, (352 - n) * 4);
        } else {
            for (int i = 0; i < 352; i++) {
                int16_t v = (int16_t)(4000 * sin(phase));
                phase += 2 * M_PI * 440 / 44100;
                buf[2 * i] = buf[2 * i + 1] = v;
            }
        }
        if (ap_sender_write(s, buf, 352) != 0) {
            fprintf(stderr, "stream failed\n");
            ap_sender_destroy(s);
            return 1;
        }
    }
    if (af) audio_file_close(af);
    ap_sender_drain(s);
    ap_sender_destroy(s);
    fprintf(stderr, "done\n");
    return 0;
}
