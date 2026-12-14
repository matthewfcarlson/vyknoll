#include <ctime>
#include "console.h"

#include <cstdarg>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "esp_wifi.h"
#include "esp_private/wifi.h"
#include "esp_netif.h"
#include "airplay_sender.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "app.h"
#include "display.h"
#include "alac_enc.h"
#include "audio_file.h"
#include "esp_timer.h"
#include "http_stream.h"
#include "nfc.h"
#include "player.h"
#include "settings.h"
#include "ui.h"
#include "plex.h"
#include "prefill.h"
#include "cache.h"
#include "receivers.h"
#include "sd_test.h"
#include "storage.h"

// Line-based development console on the native USB port (USB Serial/JTAG),
// so playback can be triggered on purpose instead of at boot.

static const char *TAG = "console";

// stdout goes to the UART console; replies go back over USB instead.
static void con_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void con_printf(const char *fmt, ...)
{
    char buf[1536]; // help is one call
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(buf) - 1) {
        n = sizeof(buf) - 1;
    }
    // Serial terminals want CRLF.
    for (int i = 0; i < n; i++) {
        if (buf[i] == '\n') {
            usb_serial_jtag_write_bytes("\r\n", 2, pdMS_TO_TICKS(50));
        } else {
            usb_serial_jtag_write_bytes(&buf[i], 1, pdMS_TO_TICKS(50));
        }
    }
}
#define printf con_printf

static int tokenize(char *line, char **argv, int max)
{
    int argc = 0;
    char *p = line;
    while (*p && argc < max) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p) {
            break;
        }
        if (*p == '"') {
            argv[argc++] = ++p;
            while (*p && *p != '"') {
                p++;
            }
        } else {
            argv[argc++] = p;
            while (*p && *p != ' ' && *p != '\t') {
                p++;
            }
        }
        if (*p) {
            *p++ = 0;
        }
    }
    return argc;
}

static void cmd_ls(const char *path)
{
    DIR *d = opendir(path);
    if (!d) {
        printf("cannot open %s\n", path);
        return;
    }
    while (struct dirent *e = readdir(d)) {
        char full[300];
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
            printf("  %s/\n", e->d_name);
        } else {
            bool ok = stat(full, &st) == 0;
            printf("  %-40s %ld %lld\n", e->d_name, (long)(ok ? st.st_size : -1),
                   (long long)(ok ? st.st_mtime : 0)); // size, last modified (epoch s)
        }
    }
    closedir(d);
}

// bench <path|url> alac: decodes the file in 352-frame packets, as the player
// does, and ALAC-encodes each one, timing the two apart (per 8 ms packet).
// "bench tone alac" encodes 20 s of generated audio instead (no file).
static void bench_alac(const char *path)
{
    const uint32_t frames = 352;
    alac_enc_t *e = alac_enc_create(frames);
    if (!e) {
        printf("no internal RAM for the encoder\n");
        return;
    }
    bool tone = strcmp(path, "tone") == 0;
    audio_file_t *f = nullptr;
    if (!tone) {
        f = is_http_url(path) ? http_audio_open(path) : audio_file_open(path);
        if (!f) {
            printf("cannot open %s\n", path);
            alac_enc_destroy(e);
            return;
        }
        if (is_http_url(path)) {
            vTaskDelay(pdMS_TO_TICKS(1500)); // let the download get ahead
        }
    }
    static int16_t pcm[352 * 2];
    int64_t dec_us = 0, enc_us = 0, enc_max = 0;
    uint64_t bytes = 0;
    uint32_t packets = 0, escapes = 0, seed = 1;
    for (;;) {
        int64_t t0 = esp_timer_get_time();
        size_t n;
        if (tone) {
            if (packets == 20 * 44100 / frames) {
                break;
            }
            // Two tones and some noise: compresses like quiet music.
            for (uint32_t i = 0; i < frames; i++) {
                uint32_t k = packets * frames + i;
                seed = seed * 1664525u + 1013904223u;
                int noise = (int)(seed >> 22) - 512;
                uint32_t a = (k * 440) % 44100, b = (k * 660) % 44100; // sawtooth phases
                pcm[2 * i] = (int16_t)((int)(a * 16384 / 44100) - 8192 + noise);
                pcm[2 * i + 1] = (int16_t)((int)(b * 16384 / 44100) - 8192 + noise);
            }
            n = frames;
        } else {
            n = audio_file_read(f, pcm, frames);
        }
        int64_t t1 = esp_timer_get_time();
        if (n < frames) {
            break;
        }
        const uint8_t *out;
        bytes += alac_enc_encode(e, pcm, frames, &out);
        int64_t t2 = esp_timer_get_time();
        escapes += alac_enc_last_was_escape(e);
        dec_us += t1 - t0;
        enc_us += t2 - t1;
        enc_max = std::max(enc_max, t2 - t1);
        packets++;
    }
    if (f) {
        audio_file_close(f);
    }
    if (packets) {
        printf("%lu packets: decode %lld us/packet, ALAC encode %lld us/packet (max %lld) of 7982; "
               "%llu%% of PCM, %lu uncompressed; encoder %u bytes internal RAM\n",
               (unsigned long)packets, (long long)(tone ? 0 : dec_us / packets),
               (long long)(enc_us / packets), (long long)enc_max,
               (unsigned long long)(bytes * 100 / ((uint64_t)packets * frames * 4)),
               (unsigned long)escapes, (unsigned)alac_enc_memory(e));
    }
    alac_enc_destroy(e);
}

// txdone: the Wi-Fi driver's tx-done callback (a private ESP-IDF API) tells
// the sender when each frame left, so its stats line can show how long
// timing replies sat in the driver and how many audio packets were in it.
// The first frames are kept so "txdone" can show what the driver passes.
static uint8_t s_txd_dump[3][48];
static uint16_t s_txd_dump_len[3];
static volatile uint32_t s_txd_frames, s_txd_udp, s_txd_failed;

static void txdone_cb(uint8_t ifidx, uint8_t *data, uint16_t *data_len, bool ok)
{
    uint32_t k = s_txd_frames++;
    uint16_t len = data_len ? *data_len : 0;
    if (k < 3 && data) {
        memcpy(s_txd_dump[k], data, len < 48 ? len : 48);
        s_txd_dump_len[k] = len;
    }
    if (!ok) {
        s_txd_failed++;
    }
    // The driver hands over the 802.11 frame before encryption: QoS data
    // header (26 bytes), room for the CCMP header (8), LLC/SNAP (8), then
    // the IP packet. (data_len does not match the IP length, so it is not
    // used.)
    static const uint8_t snap[8] = {0xaa, 0xaa, 0x03, 0, 0, 0, 0x08, 0x00};
    uint16_t port = 0;
    if (data && memcmp(data + 34, snap, 8) == 0 && data[42] == 0x45 && data[42 + 9] == 17) {
        port = (uint16_t)((data[62] << 8) | data[63]);
        s_txd_udp++;
    }
    ap_sender_tx_done(port);
}

// txlog: once a second, how many sends the Wi-Fi driver refused (queue
// full), against uptime, to line bursts up with other events.
static volatile bool s_txlog;

static void txlog_task(void *)
{
    uint32_t last = ap_sender_refused_total();
    int64_t next = esp_timer_get_time() + 1000000;
    while (s_txlog) {
        int64_t wait = next - esp_timer_get_time();
        if (wait > 0) {
            vTaskDelay(pdMS_TO_TICKS(wait / 1000) + 1);
        }
        next += 1000000;
        uint32_t now = ap_sender_refused_total();
        wifi_ap_record_t ap = {};
        esp_wifi_sta_get_ap_info(&ap);
        printf("txlog %lld.%lld refused %lu rssi %d\n", esp_timer_get_time() / 1000000,
               esp_timer_get_time() / 100000 % 10, (unsigned long)(now - last), ap.rssi);
        last = now;
    }
    vTaskDelete(nullptr);
}

// sniff: what the radio hears on our channel, per second, while staying
// connected (promiscuous mode). Tells an access point that goes quiet
// (its beacons stop) from a busy channel (other senders' frames) or a deaf
// radio (nothing heard at all).
struct SniffTx {
    uint8_t mac[6];
    uint8_t dst[6]; // group frames: the last group address it went to
    uint32_t n;
    int32_t rssi_sum; // others: signal; group frames: bytes
    uint8_t rate;     // group frames: PHY rate code (non-HT), sig_mode << 5
};
static struct {
    uint8_t bssid[6], self[6];
    volatile uint32_t beacons, from_ap, to_us, others, ctrl, bytes_others;
    volatile uint32_t group, group_bytes; // broadcast/multicast the AP relays
    SniffTx top[12], gtop[12];
    portMUX_TYPE mux;
} s_sniff = {.mux = portMUX_INITIALIZER_UNLOCKED};

static void sniff_cb(void *buf, wifi_promiscuous_pkt_type_t type)
{
    auto *pkt = static_cast<const wifi_promiscuous_pkt_t *>(buf);
    const uint8_t *f = pkt->payload;
    if (type == WIFI_PKT_CTRL) {
        s_sniff.ctrl++;
        return;
    }
    if (pkt->rx_ctrl.sig_len < 24) {
        return;
    }
    const uint8_t *a1 = f + 4, *a2 = f + 10, *a3 = f + 16;
    if (type == WIFI_PKT_MGMT && (f[0] >> 4) == 8 && memcmp(a3, s_sniff.bssid, 6) == 0) {
        s_sniff.beacons++;
    }
    if (memcmp(a1, s_sniff.self, 6) == 0) {
        s_sniff.to_us++; // our own sends are not heard, so only what comes to us
    }
    if (memcmp(a2, s_sniff.bssid, 6) == 0) {
        s_sniff.from_ap++;
        if (type == WIFI_PKT_DATA && (a1[0] & 1)) {
            // Group-addressed data from the AP: a3 is the LAN sender.
            s_sniff.group++;
            s_sniff.group_bytes += pkt->rx_ctrl.sig_len;
            portENTER_CRITICAL(&s_sniff.mux);
            SniffTx *slot = nullptr;
            for (auto &t : s_sniff.gtop) {
                if (t.n && memcmp(t.mac, a3, 6) == 0) {
                    slot = &t;
                    break;
                }
                if (!slot && !t.n) {
                    slot = &t;
                }
            }
            if (slot) {
                if (!slot->n) {
                    memcpy(slot->mac, a3, 6);
                }
                memcpy(slot->dst, a1, 6);
                slot->n++;
                slot->rssi_sum += pkt->rx_ctrl.sig_len;
                slot->rate = (uint8_t)(pkt->rx_ctrl.rate | (pkt->rx_ctrl.sig_mode << 5));
            }
            portEXIT_CRITICAL(&s_sniff.mux);
        }
    } else if (memcmp(a1, s_sniff.self, 6) != 0) {
        s_sniff.others++;
        s_sniff.bytes_others += pkt->rx_ctrl.sig_len;
        portENTER_CRITICAL(&s_sniff.mux);
        SniffTx *slot = nullptr;
        for (auto &t : s_sniff.top) {
            if (t.n && memcmp(t.mac, a2, 6) == 0) {
                slot = &t;
                break;
            }
            if (!slot && !t.n) {
                slot = &t;
            }
        }
        if (slot) {
            if (!slot->n) {
                memcpy(slot->mac, a2, 6);
            }
            slot->n++;
            slot->rssi_sum += pkt->rx_ctrl.rssi;
        }
        portEXIT_CRITICAL(&s_sniff.mux);
    }
}

static void cmd_sniff(int secs)
{
    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        printf("not connected\n");
        return;
    }
    memcpy(s_sniff.bssid, ap.bssid, 6);
    esp_wifi_get_mac(WIFI_IF_STA, s_sniff.self);
    wifi_promiscuous_filter_t filt = {.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT |
                                                     WIFI_PROMIS_FILTER_MASK_DATA |
                                                     WIFI_PROMIS_FILTER_MASK_CTRL};
    esp_wifi_set_promiscuous_filter(&filt);
    wifi_promiscuous_filter_t cfilt = {.filter_mask = WIFI_PROMIS_CTRL_FILTER_MASK_ALL};
    esp_wifi_set_promiscuous_ctrl_filter(&cfilt);
    esp_wifi_set_promiscuous_rx_cb(sniff_cb);
    esp_wifi_set_promiscuous(true);
    uint32_t refused0 = ap_sender_refused_total();
    int64_t next = esp_timer_get_time() + 1000000;
    for (int i = 0; i < secs; i++) {
        int64_t wait = next - esp_timer_get_time();
        if (wait > 0) {
            vTaskDelay(pdMS_TO_TICKS(wait / 1000) + 1);
        }
        next += 1000000;
        SniffTx top[12], gtop[12];
        portENTER_CRITICAL(&s_sniff.mux);
        uint32_t g = s_sniff.group, gb = s_sniff.group_bytes;
        s_sniff.group = s_sniff.group_bytes = 0;
        memcpy(gtop, s_sniff.gtop, sizeof(gtop));
        memset(s_sniff.gtop, 0, sizeof(s_sniff.gtop));
        uint32_t b = s_sniff.beacons, fa = s_sniff.from_ap, us = s_sniff.to_us,
                 ot = s_sniff.others, ct = s_sniff.ctrl, ob = s_sniff.bytes_others;
        s_sniff.beacons = s_sniff.from_ap = s_sniff.to_us = 0;
        s_sniff.others = s_sniff.ctrl = s_sniff.bytes_others = 0;
        memcpy(top, s_sniff.top, sizeof(top));
        memset(s_sniff.top, 0, sizeof(s_sniff.top));
        portEXIT_CRITICAL(&s_sniff.mux);
        const SniffTx *best = nullptr;
        for (const auto &t : top) {
            if (t.n && (!best || t.n > best->n)) {
                best = &t;
            }
        }
        const SniffTx *gbest = nullptr;
        for (const auto &t : gtop) {
            if (t.n && (!gbest || t.n > gbest->n)) {
                gbest = &t;
            }
        }
        char gwho[80] = "-";
        if (gbest) {
            snprintf(gwho, sizeof(gwho),
                     "%02x:%02x:%02x:%02x:%02x:%02x->%02x:%02x:%02x:%02x:%02x:%02x %lu (%lu B) rate %02x",
                     gbest->mac[0], gbest->mac[1], gbest->mac[2], gbest->mac[3], gbest->mac[4],
                     gbest->mac[5], gbest->dst[0], gbest->dst[1], gbest->dst[2], gbest->dst[3],
                     gbest->dst[4], gbest->dst[5], (unsigned long)gbest->n,
                     (unsigned long)gbest->rssi_sum, gbest->rate);
        }
        uint32_t refused = ap_sender_refused_total();
        int64_t now = esp_timer_get_time();
        char who[48] = "-";
        if (best) {
            snprintf(who, sizeof(who), "%02x:%02x:%02x:%02x:%02x:%02x %lu %ld dBm", best->mac[0],
                     best->mac[1], best->mac[2], best->mac[3], best->mac[4], best->mac[5],
                     (unsigned long)best->n, (long)(best->rssi_sum / (int32_t)best->n));
        }
        printf("sniff %lld.%lld beacons %lu ap %lu (group %lu, %lu B) us %lu others %lu (%lu KB) "
               "ctrl %lu refused %lu top %s group top %s\n",
               now / 1000000, now / 100000 % 10, (unsigned long)b, (unsigned long)fa,
               (unsigned long)g, (unsigned long)gb, (unsigned long)us, (unsigned long)ot,
               (unsigned long)(ob / 1024), (unsigned long)ct, (unsigned long)(refused - refused0),
               who, gwho);
        refused0 = refused;
    }
    esp_wifi_set_promiscuous(false);
}

static void run(int argc, char **argv)
{
    const char *c = argv[0];
    if (strcmp(c, "help") == 0) {
        printf("playback: play <receiver> <path> | stop | pause | next | prev | vol <0-100> | status\n"
               "rooms:    scan | room [name[,name...]] | rooms (open the picker on screen)\n"
               "screen:   quiet [seconds|off] (dark after that long idle; default 60)\n"
               "cache:    cache [water H L reserveMB | evict | rm <file>] (tracks; eviction test; delete a cached file) | prefill [now] (state; now: start a pass)\n"
               "plex:     albums [n] (recently added) | playlists | album <plex:key|plex:playlist:key|url|path> (plays in the rooms; playlists shuffled)\n"
               "          plex off|on (act as if the server were down, to test offline play)\n"
               "tags:     tags | learn <path> (assigns the last tag) | forget <uid> | tap <uid>\n"
               "display:  lcd (frames/s) | touchlog [on|off] | lcdtest (colour bars) | lcdcmd <hex> | lcdinit\n"
               "other:    ls [path] | heap | date | bench <path|url> [alac] | sdtest [MB] | format yes\n"
               "          alac [on|off] (ALAC instead of PCM, from the next play; saved)\n"
               "          lead [ms] (how far ahead audio is sent, from the next play)\n"
               "          stall <ms> (test: refuse AirPlay sends as a Wi-Fi stall does)\n"
               "wifi:     wifi [scan] | txlog [on|off] (refused sends per second) | sniff [s] (what the radio hears) | wifi bw 20|40 | udptest <ip> <port> [s] [pkt/s] | txdone [off] (time in the Wi-Fi driver, in the stats) | txcap <n>\n");
    } else if (strcmp(c, "scan") == 0) {
        static Receiver found[24];
        size_t n = receivers_scan(found, 24, 3000);
        for (size_t i = 0; i < n; i++) {
            printf("  %-24s %-15s %-20s %s\n", found[i].name, found[i].ip, found[i].model,
                   found[i].playable ? "" : "(pairing required)");
        }
    } else if (strcmp(c, "ls") == 0) {
        cmd_ls(argc > 1 ? argv[1] : STORAGE_ROOT);
    } else if (strcmp(c, "play") == 0 && argc >= 3) {
        player_play(argv[1], argv[2]);
    } else if (strcmp(c, "stop") == 0) {
        player_stop();
    } else if (strcmp(c, "pause") == 0) {
        player_pause();
    } else if (strcmp(c, "next") == 0) {
        player_next();
    } else if (strcmp(c, "prev") == 0) {
        player_prev();
    } else if (strcmp(c, "vol") == 0 && argc >= 2) {
        player_set_volume(atoi(argv[1]));
        settings_set_volume(atoi(argv[1]));
    } else if (strcmp(c, "room") == 0) {
        if (argc >= 2) {
            // One room, or several separated by commas.
            std::vector<std::string> rooms;
            std::string all(argv[1]);
            for (size_t start = 0; start <= all.size();) {
                size_t end = std::min(all.find(',', start), all.size());
                if (end > start) {
                    rooms.push_back(all.substr(start, end - start));
                }
                start = end + 1;
            }
            settings_set_rooms(rooms);
            player_set_rooms(argv[1]);
        }
        printf("rooms: %s\n", settings_rooms_joined().c_str());
    } else if (strcmp(c, "tags") == 0) {
        for (const auto &t : settings_tags()) {
            printf("  %-20s %s\n", t.uid.c_str(), t.path.c_str());
        }
        std::string last = app_last_tag();
        printf("last tag: %s  (reader %s)\n", last.empty() ? "none" : last.c_str(),
               nfc_present() ? "present" : "not found");
    } else if (strcmp(c, "learn") == 0 && argc >= 2) {
        std::string last = app_last_tag();
        if (last.empty()) {
            printf("place a tag on the reader first\n");
        } else {
            settings_tag_set(last.c_str(), argv[1]);
            printf("%s -> %s\n", last.c_str(), argv[1]);
        }
    } else if (strcmp(c, "forget") == 0 && argc >= 2) {
        printf(settings_tag_remove(argv[1]) ? "removed\n" : "no such tag\n");
    } else if (strcmp(c, "tap") == 0 && argc >= 2) {
        app_tag_placed(argv[1]);
    } else if (strcmp(c, "status") == 0) {
        PlayerStatus st = player_status();
        printf("state=%s receiver=%s track=%d/%d \"%s\" pos=%lu.%lus/%lus vol=%d\n",
               player_state_name(st.state), st.receiver, st.track_index + 1, st.track_count,
               st.track, (unsigned long)(st.position_ms / 1000),
               (unsigned long)(st.position_ms % 1000 / 100),
               (unsigned long)(st.duration_ms / 1000), st.volume);
    } else if (strcmp(c, "alac") == 0) {
        if (argc >= 2) {
            player_set_alac(strcmp(argv[1], "on") == 0);
            settings_set_alac(player_alac());
        }
        printf("ALAC %s (from the next play; saved)\n", player_alac() ? "on" : "off");
    } else if (strcmp(c, "stall") == 0 && argc >= 2) {
        ap_sender_stall(atoi(argv[1]));
        printf("refusing AirPlay sends for %d ms\n", atoi(argv[1]));
    } else if (strcmp(c, "lead") == 0) {
        if (argc >= 2) {
            player_set_lead_ms(atoi(argv[1]));
        }
        printf("lead %d ms (from the next play; until reboot)\n", player_lead_ms());
    } else if (strcmp(c, "sniff") == 0) {
        cmd_sniff(argc > 1 ? atoi(argv[1]) : 30);
    } else if (strcmp(c, "txcap") == 0 && argc >= 2) {
        ap_sender_set_tx_cap((unsigned)atoi(argv[1]));
        printf("at most %d audio packets in the Wi-Fi driver (0: no cap; needs txdone)\n", atoi(argv[1]));
    } else if (strcmp(c, "txdone") == 0) {
        static bool on;
        bool want = argc < 2 || strcmp(argv[1], "off") != 0;
        if (want != on) {
            esp_err_t err = esp_wifi_set_tx_done_cb(want ? txdone_cb : nullptr);
            on = want && err == ESP_OK;
            if (!want) {
                ap_sender_tx_done_stop();
            }
            printf("tx-done callback %s: %s\n", want ? "on" : "off", esp_err_to_name(err));
        }
        printf("%lu frames, %lu UDP, %lu failed\n", (unsigned long)s_txd_frames,
               (unsigned long)s_txd_udp, (unsigned long)s_txd_failed);
        for (int k = 0; k < 3 && k < (int)s_txd_frames; k++) {
            printf("frame %d, %u bytes:", k, s_txd_dump_len[k]);
            for (int i = 0; i < 48 && i < s_txd_dump_len[k]; i++) {
                printf(" %02x", s_txd_dump[k][i]);
            }
            printf("\n");
        }
    } else if (strcmp(c, "txlog") == 0) {
        bool on = argc < 2 || strcmp(argv[1], "off") != 0;
        if (on && !s_txlog) {
            s_txlog = true;
            xTaskCreate(txlog_task, "txlog", 6144, nullptr, 2, nullptr);
        }
        s_txlog = on;
        printf("txlog %s\n", on ? "on" : "off");
    } else if (strcmp(c, "bench") == 0 && argc >= 3 && strcmp(argv[2], "alac") == 0) {
        bench_alac(argv[1]);
    } else if (strcmp(c, "bench") == 0 && argc >= 2) {
        // Decode as fast as possible to measure decoder speed.
        audio_file_t *f = is_http_url(argv[1]) ? http_audio_open(argv[1]) : audio_file_open(argv[1]);
        if (!f) {
            printf("cannot open %s\n", argv[1]);
        } else {
            static int16_t pcm[1152 * 2];
            if (is_http_url(argv[1])) {
                vTaskDelay(pdMS_TO_TICKS(1500)); // let the download get ahead
            }
            int64_t t0 = esp_timer_get_time();
            size_t total = 0, n;
            while ((n = audio_file_read(f, pcm, 1152)) > 0) {
                total += n;
            }
            int64_t us = esp_timer_get_time() - t0;
            audio_file_close(f);
            printf("decoded %.2f s of audio in %.2f s (%.1fx realtime)\n", total / 44100.0,
                   us / 1e6, (total / 44100.0) / (us / 1e6));
        }
    } else if (strcmp(c, "lcd") == 0) {
        uint32_t a = display_vsync_count();
        vTaskDelay(pdMS_TO_TICKS(1000));
        printf("%lu frames/s\n", (unsigned long)(display_vsync_count() - a));
    } else if (strcmp(c, "touchlog") == 0) {
        display_touch_log(argc < 2 || strcmp(argv[1], "off") != 0);
    } else if (strcmp(c, "date") == 0) {
        time_t now = time(nullptr);
        char buf[32];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S UTC", gmtime(&now));
        printf("%s%s\n", buf, now < 1700000000 ? " (not set yet)" : "");
    } else if (strcmp(c, "prefill") == 0) {
        if (argc > 1 && strcmp(argv[1], "now") == 0) {
            prefill_now();
        }
        prefill_print(con_printf);
    } else if (strcmp(c, "plex") == 0 && argc >= 2) {
        plex_set_offline(strcmp(argv[1], "off") == 0);
        printf("plex server %s\n", plex_offline() ? "treated as down" : "in use");
    } else if (strcmp(c, "albums") == 0) {
        for (const auto &a : plex_recent_albums(argc > 1 ? atoi(argv[1]) : 20)) {
            printf("  %-12s %s - %s\n", plex_ref(a.key).c_str(), a.artist.c_str(), a.title.c_str());
        }
    } else if (strcmp(c, "quiet") == 0) {
        if (argc >= 2) {
            int secs = strcmp(argv[1], "off") == 0 ? 0 : atoi(argv[1]);
            settings_set_quiet_seconds(secs);
            ui_set_quiet_seconds(secs);
        }
        int q = settings_quiet_seconds();
        if (q > 0) {
            printf("screen goes dark after %d s without music or touches\n", q);
        } else {
            printf("quiet mode off\n");
        }
    } else if (strcmp(c, "playlists") == 0) {
        for (const auto &a : plex_playlists()) {
            printf("  %-22s %s (%s)\n", plex_ref(a.key).c_str(), a.title.c_str(), a.artist.c_str());
        }
    } else if (strcmp(c, "album") == 0 && argc >= 2) {
        app_play_album(argv[1]); // as if its tag were placed
    } else if (strcmp(c, "udptest") == 0 && argc >= 3) {
        // udptest <ip> <port> [seconds] [packets/s, 0 = flat out]: Wi-Fi
        // send capacity with AirPlay-sized packets.
        int secs = argc > 3 ? atoi(argv[3]) : 5;
        int rate = argc > 4 ? atoi(argv[4]) : 0;
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in to = {};
        to.sin_family = AF_INET;
        to.sin_port = htons(atoi(argv[2]));
        inet_pton(AF_INET, argv[1], &to.sin_addr);
        static uint8_t pkt[1424];
        uint32_t sent = 0, fail = 0, sec_sent = 0, sec_fail = 0;
        int64_t start = esp_timer_get_time(), end = start + (int64_t)secs * 1000000;
        int64_t next_line = start + 1000000;
        for (int64_t now = start; now < end; now = esp_timer_get_time()) {
            if (now >= next_line) {
                // Per second, against uptime, to find periodic stalls.
                printf("udp %lld.%lld sent %lu refused %lu\n", now / 1000000, now / 100000 % 10,
                       (unsigned long)(sent - sec_sent), (unsigned long)(fail - sec_fail));
                sec_sent = sent;
                sec_fail = fail;
                next_line += 1000000;
            }
            if (rate > 0 && (int64_t)sent * 1000000 / rate > now - start) {
                vTaskDelay(1);
                continue;
            }
            memcpy(pkt, &sent, 4);
            if (sendto(fd, pkt, sizeof(pkt), 0, (sockaddr *)&to, sizeof(to)) < 0) {
                fail++;
                vTaskDelay(1);
            } else {
                sent++;
            }
        }
        close(fd);
        printf("sent %lu packets (%lu KB/s), %lu ENOMEM-type failures\n", (unsigned long)sent,
               (unsigned long)(sent * sizeof(pkt) / 1024 / secs), (unsigned long)fail);
    } else if (strcmp(c, "wifi") == 0) {
        wifi_ap_record_t ap = {};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            printf("ssid %s, channel %d, rssi %d dBm, bssid %02x:%02x:%02x:%02x:%02x:%02x\n",
                   (const char *)ap.ssid, ap.primary, ap.rssi, ap.bssid[0], ap.bssid[1],
                   ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5]);
            wifi_bandwidth_t bw = WIFI_BW_HT20;
            esp_wifi_get_bandwidth(WIFI_IF_STA, &bw);
            printf("secondary channel %s, our bandwidth %s\n",
                   ap.second == WIFI_SECOND_CHAN_ABOVE   ? "above"
                   : ap.second == WIFI_SECOND_CHAN_BELOW ? "below"
                                                         : "none",
                   bw == WIFI_BW_HT40 ? "HT40" : "HT20");
            esp_netif_ip_info_t ip = {};
            esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"), &ip);
            printf("ip " IPSTR " gateway " IPSTR "\n", IP2STR(&ip.ip), IP2STR(&ip.gw));
        } else {
            printf("not connected\n");
        }
        if (argc > 2 && strcmp(argv[1], "bw") == 0) {
            // wifi bw 20|40: the channel width we offer; reconnects.
            esp_wifi_set_bandwidth(WIFI_IF_STA, atoi(argv[2]) == 40 ? WIFI_BW_HT40 : WIFI_BW_HT20);
            esp_wifi_disconnect(); // the event handler connects again
            printf("reconnecting with HT%d\n", atoi(argv[2]) == 40 ? 40 : 20);
        }
        if (argc > 1 && strcmp(argv[1], "scan") == 0) {
            wifi_scan_config_t sc = {};
            if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
                uint16_t n = 20;
                wifi_ap_record_t recs[20];
                esp_wifi_scan_get_ap_records(&n, recs);
                for (int i = 0; i < n; i++) {
                    if (strcmp((const char *)recs[i].ssid, (const char *)ap.ssid) == 0) {
                        printf("  %02x:%02x:%02x:%02x:%02x:%02x ch %2d %d dBm\n", recs[i].bssid[0],
                               recs[i].bssid[1], recs[i].bssid[2], recs[i].bssid[3],
                               recs[i].bssid[4], recs[i].bssid[5], recs[i].primary, recs[i].rssi);
                    }
                }
            }
        }
    } else if (strcmp(c, "cache") == 0 && argc >= 2 && strcmp(argv[1], "water") == 0) {
        if (argc >= 5) {
            cache_set_water(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]));
        }
        cache_print_water(printf);
    } else if (strcmp(c, "cache") == 0 && argc >= 3 && strcmp(argv[1], "rm") == 0) {
        int rc = cache_remove(argv[2]);
        printf("%s: %s\n", argv[2], rc == 0 ? "deleted" : rc > 0 ? "in use, kept" : "no such file");
    } else if (strcmp(c, "cache") == 0 && argc >= 2 && strcmp(argv[1], "evict") == 0) {
        cache_housekeep_now();
        printf("idle eviction runs at the next idle moment\n");
    } else if (strcmp(c, "cache") == 0) {
        cache_print(printf);
    } else if (strcmp(c, "albumsui") == 0) {
        ui_open_albums();
    } else if (strcmp(c, "rooms") == 0) {
        ui_open_rooms();
    } else if (strcmp(c, "lcdcmd") == 0 && argc >= 2) {
        display_panel_command((uint8_t)strtol(argv[1], nullptr, 16));
        printf("sent\n");
    } else if (strcmp(c, "lcdinit") == 0) {
        display_reinit_panel();
        printf("panel init sent\n");
    } else if (strcmp(c, "lcdtest") == 0) {
        display_test_pattern();
        printf("colour bars: white red green blue yellow cyan magenta black\n");
    } else if (strcmp(c, "format") == 0) {
        if (argc < 2 || strcmp(argv[1], "yes") != 0) {
            printf("erases the whole SD card; run 'format yes' to confirm\n");
        } else {
            printf("formatting...\n");
            int64_t t0 = esp_timer_get_time();
            bool ok = storage_format();
            uint64_t total = 0, free_b = 0;
            storage_info(&total, &free_b);
            printf("%s in %lld s: %llu MB, %llu MB free\n", ok ? "formatted" : "FAILED",
                   (esp_timer_get_time() - t0) / 1000000, (unsigned long long)(total >> 20),
                   (unsigned long long)(free_b >> 20));
        }
    } else if (strcmp(c, "sdtest") == 0) {
        sd_test(argc >= 2 ? atoi(argv[1]) : 8, con_printf);
    } else if (strcmp(c, "heap") == 0) {
        printf("internal free %u (min %u), psram free %u\n",
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
               (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    } else {
        printf("unknown command '%s' (try help)\n", c);
    }
}

static void console_task(void *)
{
    char line[256];
    size_t len = 0;
    for (;;) {
        uint8_t ch;
        if (usb_serial_jtag_read_bytes(&ch, 1, portMAX_DELAY) <= 0) {
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            if (len == 0) {
                continue;
            }
            line[len] = 0;
            len = 0;
            printf("> %s\n", line);
            char *argv[8];
            int argc = tokenize(line, argv, 8);
            if (argc > 0) {
                run(argc, argv);
            }
        } else if (len + 1 < sizeof(line)) {
            line[len++] = (char)ch;
        }
    }
}

void console_start()
{
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) {
        ESP_LOGE(TAG, "USB serial driver install failed");
        return;
    }
    xTaskCreate(console_task, "console", 16 * 1024, nullptr, 3, nullptr);
    ESP_LOGI(TAG, "console ready on USB (type help)");
}
