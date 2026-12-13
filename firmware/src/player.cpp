#include "player.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <vector>

#include "psram_task.h"
#include "airplay_sender.h"
#include "audio_file.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "cache.h"
#include "http_stream.h"
#include "plex.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "receivers.h"
#include "sdkconfig.h"

static const char *TAG = "player";

namespace {

enum class Cmd { Play, Stop, Pause, Next, Prev, Volume, Rooms };

struct Command {
    Cmd cmd;
    int value;
    char receiver[256]; // room names separated by commas
    char path[512];     // percent-encoded album URLs get long
    char title[128];    // what the screen shows while the tracks load ("" if unknown)
};

// How long an idle session is kept open after playback ends, so the next
// tag on the same receiver starts quickly.
constexpr int64_t IDLE_DISCONNECT_US = 30LL * 1000 * 1000;

QueueHandle_t s_queue;
SemaphoreHandle_t s_lock;
PlayerStatus s_status;

// The rooms playing, as one AirPlay group: every member gets the same
// packets on one shared timeline (airplay_sender's ap_group_* calls).
// Each session keeps its lead's worth of resend history in PSRAM: about
// 550 KB at 2.5 s, 820 KB at 4 s, 1.2 MB at 6 s (lead + 0.5 s of packets).
constexpr size_t MAX_ROOMS = 6;
struct Member {
    ap_sender_t *s;
    char name[64];
    bool alac;   // the format the session was set up with
    int lead_ms; // and its lead
};
Member s_members[MAX_ROOMS];
size_t s_member_count;
bool s_connected; // at least one member
char s_connected_receiver[64]; // for the status line: "OfficePod + 2"
std::vector<std::string> s_rooms; // the rooms asked for

ap_sender_t *s_group[MAX_ROOMS]; // s_members' senders, for the group calls

// Connections run in background tasks, so a room joining does not hold up
// the rooms already playing (pairing takes about a second, more when a
// receiver is slow, and the receivers only buffer 1.5 s).
struct Pending {
    char room[64];
    ap_sender_t *s;
    bool done;      // set by the connector task under s_lock
    bool cancelled; // set by the player: destroy the session when done
    bool alac;      // the format asked for (s_alac when the connection began)
    int lead_ms;    // the lead asked for (s_lead_ms then)
};
std::vector<Pending *> s_pending;

void sync_group()
{
    for (size_t i = 0; i < s_member_count; i++) {
        s_group[i] = s_members[i].s;
    }
    s_connected = s_member_count > 0;
    if (s_member_count == 0) {
        s_connected_receiver[0] = 0;
    } else if (s_member_count == 1) {
        snprintf(s_connected_receiver, sizeof(s_connected_receiver), "%s", s_members[0].name);
    } else {
        // Long names are cut: this is only for the status line.
        snprintf(s_connected_receiver, sizeof(s_connected_receiver), "%.48s + %u",
                 s_members[0].name, (unsigned)(s_member_count - 1));
    }
}

// Drops members whose session failed (the group calls disconnect them).
void prune_members()
{
    size_t kept = 0;
    for (size_t i = 0; i < s_member_count; i++) {
        if (ap_sender_connected(s_members[i].s)) {
            s_members[kept++] = s_members[i];
        } else {
            ESP_LOGW(TAG, "lost %s", s_members[i].name);
            ap_sender_destroy(s_members[i].s);
        }
    }
    s_member_count = kept;
    sync_group();
}

std::vector<std::string> split_rooms(const char *list)
{
    std::vector<std::string> out;
    std::string all(list);
    size_t start = 0;
    while (start <= all.size()) {
        size_t end = all.find(',', start);
        if (end == std::string::npos) {
            end = all.size();
        }
        if (end > start) {
            out.push_back(all.substr(start, end - start));
        }
        start = end + 1;
    }
    return out;
}
std::vector<std::string> s_tracks;
std::vector<TrackInfo> s_track_info; // from the library (Plex); may be empty
int s_index;
int s_want_from; // the track cache_want was last given (it queues CACHE_WANT_MAX from there)
audio_file_t *s_file;
uint64_t s_frames_played;
int64_t s_idle_since;
int s_volume = 30;

// The next track is opened in the background while the current one plays:
// an HTTP open can take seconds (cover art in the tags), and the AirPlay
// stream must keep flowing meanwhile. Shared between the player task and a
// one-shot opener task; the opener frees it if the player gave up on it.
struct Prefetch {
    std::string path;
    int index;
    audio_file_t *file = nullptr;
    bool done = false;
    bool abandoned = false;
};
Prefetch *s_prefetch;
// Index of the track to open in the background once the current one is
// near its end (-1: none). Opening it early would hold a 16 KB stack and a
// second decoder in internal RAM for the whole track; the network stack
// then runs out of buffers and audio packets fail.
int s_prefetch_wanted = -1;
constexpr uint64_t PREFETCH_BEFORE_END = 30 * AP_SENDER_SAMPLE_RATE;

// Length of the current track in frames: from the file, or (converted
// streams carry no length) from the library. 0 if unknown.
uint64_t track_length()
{
    uint64_t len = s_file ? audio_file_length_frames(s_file) : 0;
    if (len == 0 && s_index >= 0 && s_index < (int)s_track_info.size()) {
        len = (uint64_t)s_track_info[s_index].duration_ms * AP_SENDER_SAMPLE_RATE / 1000;
    }
    return len;
}

// Opens a track: from the SD cache when there is a card (the only path
// that keeps up on this Wi-Fi), else straight over HTTP, or a local file.
audio_file_t *open_source(const char *path, bool urgent)
{
    if (is_http_url(path)) {
        if (cache_ready()) {
            return cache_open(path, urgent, urgent ? 60000 : 300000);
        }
        return http_audio_open(path);
    }
    return audio_file_open(path);
}

void prefetch_task(void *arg)
{
    auto *p = static_cast<Prefetch *>(arg);
    audio_file_t *f = open_source(p->path.c_str(), false);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool abandoned = p->abandoned;
    p->file = f;
    p->done = true;
    xSemaphoreGive(s_lock);
    if (abandoned) {
        audio_file_close(f);
        delete p;
    }
    vTaskDeleteWithCaps(nullptr);
}

void prefetch_cancel()
{
    if (!s_prefetch) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool done = s_prefetch->done;
    s_prefetch->abandoned = true;
    xSemaphoreGive(s_lock);
    if (done) {
        audio_file_close(s_prefetch->file);
        delete s_prefetch;
    }
    s_prefetch = nullptr;
}

void prefetch_start(int index)
{
    prefetch_cancel();
    if (index < 0 || index >= (int)s_tracks.size()) {
        return;
    }
    auto *p = new Prefetch();
    p->path = s_tracks[index];
    p->index = index;
    // dr_flac/dr_mp3 need a deep stack while parsing headers.
    if (psram_task(prefetch_task, "prefetch", 16 * 1024, p, 4, nullptr, 0) != pdPASS) {
        delete p;
        return;
    }
    s_prefetch = p;
}

// Starts opening the next track when the current one has less than
// PREFETCH_BEFORE_END left (or an unknown length), and, with the cache,
// once the next track's download has a head start.
void maybe_prefetch()
{
    int next = s_prefetch_wanted;
    if (next < 0 || s_prefetch || !s_file) {
        return;
    }
    uint64_t len = track_length();
    if (len > 0 && s_frames_played + PREFETCH_BEFORE_END < len) {
        return;
    }
    if (next < (int)s_tracks.size() && cache_ready() && is_http_url(s_tracks[next].c_str()) &&
        !cache_has_head_start(s_tracks[next].c_str())) {
        return;
    }
    s_prefetch_wanted = -1;
    prefetch_start(next);
}

void set_state(PlayerState st)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = st;
    xSemaphoreGive(s_lock);
    cache_set_streaming(st == PlayerState::Playing);
}

void set_message(const char *msg)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_status.message, sizeof(s_status.message), "%s", msg);
    xSemaphoreGive(s_lock);
}

void set_loading(bool loading)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.loading = loading;
    xSemaphoreGive(s_lock);
}

void update_status()
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_status.receiver, sizeof(s_status.receiver), "%s", s_connected_receiver);
    s_status.artist[0] = 0;
    s_status.album[0] = 0;
    if (s_index >= 0 && s_index < (int)s_tracks.size()) {
        const audio_meta_t *m = s_file ? audio_file_meta(s_file) : nullptr;
        const TrackInfo *lib =
            s_index < (int)s_track_info.size() ? &s_track_info[s_index] : nullptr;
        if (lib && !lib->title.empty()) {
            snprintf(s_status.track, sizeof(s_status.track), "%s", lib->title.c_str());
        } else if (m && m->title[0]) {
            snprintf(s_status.track, sizeof(s_status.track), "%s", m->title);
        } else {
            std::string name = url_display_name(s_tracks[s_index]);
            size_t dot = name.find_last_of('.');
            if (dot != std::string::npos && dot > 0) {
                name.resize(dot);
            }
            snprintf(s_status.track, sizeof(s_status.track), "%s", name.c_str());
        }
        s_status.art[0] = 0;
        if (lib) {
            snprintf(s_status.art, sizeof(s_status.art), "%s", lib->thumb.c_str());
            snprintf(s_status.artist, sizeof(s_status.artist), "%s", lib->artist.c_str());
            snprintf(s_status.album, sizeof(s_status.album), "%s", lib->album.c_str());
        } else if (m) {
            snprintf(s_status.artist, sizeof(s_status.artist), "%s", m->artist);
            snprintf(s_status.album, sizeof(s_status.album), "%s", m->album);
        }
    } else if (!s_track_info.empty()) {
        // Connecting: what is about to play.
        const TrackInfo &first = s_track_info[0];
        s_status.track[0] = 0;
        snprintf(s_status.art, sizeof(s_status.art), "%s", first.thumb.c_str());
        snprintf(s_status.artist, sizeof(s_status.artist), "%s", first.artist.c_str());
        snprintf(s_status.album, sizeof(s_status.album), "%s", first.album.c_str());
    } else {
        s_status.track[0] = 0;
        s_status.art[0] = 0;
    }
    s_status.track_index = s_index;
    s_status.track_count = (int)s_tracks.size();
    s_status.volume = s_volume;
    s_status.position_ms = (uint32_t)(s_frames_played * 1000 / AP_SENDER_SAMPLE_RATE);
    s_status.duration_ms =
        s_file ? (uint32_t)(track_length() * 1000 / AP_SENDER_SAMPLE_RATE) : 0;
    xSemaphoreGive(s_lock);
}

std::vector<std::string> collect_tracks(const char *path, std::vector<TrackInfo> *info)
{
    std::vector<std::string> out;
    info->clear();
    if (is_plex_ref(path)) {
        return plex_album_tracks(path, info);
    }
    if (is_http_url(path)) {
        size_t len = strlen(path);
        const char *ext = strrchr(path, '.');
        bool single = audio_file_is_supported(path) && path[len - 1] != '/';
        bool playlist = ext && (strcasecmp(ext, ".m3u") == 0 || strcasecmp(ext, ".m3u8") == 0);
        if (single && !playlist) {
            out.emplace_back(path);
            return out;
        }
        return http_list_tracks(path);
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        ESP_LOGE(TAG, "%s not found", path);
        return out;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (audio_file_is_supported(path)) {
            out.emplace_back(path);
        }
        return out;
    }
    DIR *d = opendir(path);
    if (!d) {
        return out;
    }
    while (struct dirent *e = readdir(d)) {
        if (e->d_name[0] == '.') {
            continue; // also skips macOS "._" resource files
        }
        std::string full = std::string(path) + "/" + e->d_name;
        if (audio_file_is_supported(full.c_str())) {
            out.push_back(full);
        }
    }
    closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

void close_file()
{
    if (s_file) {
        audio_file_close(s_file);
        s_file = nullptr;
    }
}

void announce_to(ap_sender_t *s);

void remove_member(size_t i)
{
    ESP_LOGI(TAG, "leaving %s", s_members[i].name);
    ap_sender_destroy(s_members[i].s); // TEARDOWN
    memmove(&s_members[i], &s_members[i + 1], (s_member_count - i - 1) * sizeof(Member));
    s_member_count--;
    sync_group();
}

void disconnect()
{
    close_file();
    prefetch_cancel();
    for (auto *p : s_pending) {
        p->cancelled = true; // freed by poll_pending when the connector ends
    }
    while (s_member_count > 0) {
        remove_member(s_member_count - 1);
    }
}

// Our AirPlay device ID: the Wi-Fi MAC, marked locally administered, so
// every board (and the host tool, which uses its own) is a distinct sender
// to the receivers.
const char *device_id()
{
    static char id[18];
    if (!id[0]) {
        uint8_t mac[6] = {};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        mac[0] |= 0x02;
        snprintf(id, sizeof(id), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2],
                 mac[3], mac[4], mac[5]);
    }
    return id;
}

#ifdef CONFIG_VYKNOLL_ALAC
static volatile bool s_alac = true;
#else
static volatile bool s_alac = false;
#endif
static volatile int s_lead_ms = CONFIG_VYKNOLL_LEAD_MS;

// A new session with one room, or nullptr. A remembered address first (no
// mDNS wait); if that fails, browse again: the receiver may have moved.
ap_sender_t *connect_room(const char *room, bool alac, int lead_ms)
{
    ap_sender_config_t cfg = {
        .name = "Vyknoll", .device_id = device_id(), .alac = alac, .lead_ms = lead_ms};
    ap_sender_t *s = ap_sender_create(&cfg);
    if (!s) {
        return nullptr;
    }
    Receiver rx;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!receivers_resolve(room, &rx, attempt > 0, 3000)) {
            continue;
        }
        ESP_LOGI(TAG, "connecting to %s (%s:%u)", room, rx.ip, rx.port);
        if (ap_sender_connect(s, rx.ip, rx.port) == 0) {
            receivers_remember(rx);
            ap_sender_set_volume_pct(s, (float)s_volume);
            return s;
        }
    }
    ESP_LOGE(TAG, "could not connect to %s", room);
    ap_sender_destroy(s);
    return nullptr;
}

// Each connector's stack is internal RAM (it peaked at about 6 KB used of
// 12 KB; two decoders plus three 12 KB stacks left only 17 KB free).
constexpr size_t MAX_CONNECTING = 2;
constexpr uint32_t CONNECTOR_STACK = 9 * 1024;

// A room that failed to connect is not tried again for a minute.
struct Failed {
    std::string room;
    int64_t until_us;
};
std::vector<Failed> s_failed;

bool recently_failed(const std::string &room)
{
    int64_t now = esp_timer_get_time();
    for (auto it = s_failed.begin(); it != s_failed.end();) {
        if (it->until_us <= now) {
            it = s_failed.erase(it);
        } else if (strcasecmp(it->room.c_str(), room.c_str()) == 0) {
            return true;
        } else {
            ++it;
        }
    }
    return false;
}

void connector_task(void *arg)
{
    auto *p = static_cast<Pending *>(arg);
    ap_sender_t *s = connect_room(p->room, p->alac, p->lead_ms);
    ESP_LOGD(TAG, "connector stack left: %u bytes", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    p->s = s;
    p->done = true;
    xSemaphoreGive(s_lock);
    vTaskDelete(nullptr);
}

size_t connecting_count()
{
    size_t n = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (auto *p : s_pending) {
        n += !p->done;
    }
    xSemaphoreGive(s_lock);
    return n;
}

bool is_pending(const std::string &room)
{
    for (auto *p : s_pending) {
        if (!p->cancelled && strcasecmp(p->room, room.c_str()) == 0) {
            return true;
        }
    }
    return false;
}

bool is_wanted(const char *room)
{
    for (const auto &r : s_rooms) {
        if (strcasecmp(r.c_str(), room) == 0) {
            return true;
        }
    }
    return false;
}

bool is_member(const std::string &room)
{
    for (size_t i = 0; i < s_member_count; i++) {
        if (strcasecmp(s_members[i].name, room.c_str()) == 0) {
            return true;
        }
    }
    return false;
}

// Makes the group the rooms in s_rooms: leaves the others and starts
// background connections to the missing ones (see poll_pending).
void update_members()
{
    for (size_t i = s_member_count; i-- > 0;) {
        if (!is_wanted(s_members[i].name)) {
            remove_member(i);
        }
    }
    for (auto *p : s_pending) {
        if (!is_wanted(p->room)) {
            p->cancelled = true;
        }
    }
    size_t running = connecting_count();
    for (const auto &r : s_rooms) {
        if (is_member(r) || is_pending(r) || recently_failed(r) ||
            s_member_count + s_pending.size() >= MAX_ROOMS || running >= MAX_CONNECTING) {
            continue;
        }
        auto *p = new Pending();
        snprintf(p->room, sizeof(p->room), "%s", r.c_str());
        p->alac = s_alac;
        p->lead_ms = s_lead_ms;
        if (xTaskCreatePinnedToCore(connector_task, "connect", CONNECTOR_STACK, p, 5, nullptr, 0) !=
            pdPASS) {
            ESP_LOGE(TAG, "no memory to connect to %s", p->room);
            delete p;
            continue;
        }
        s_pending.push_back(p);
        running++;
    }
}

// Takes in finished connections. While music plays (joining), a new room
// takes the group's timeline and continues from the next packet; otherwise
// the caller flushes the whole group once everyone is in.
void poll_pending(bool joining)
{
    bool any_done = false;
    for (size_t i = 0; i < s_pending.size();) {
        Pending *p = s_pending[i];
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool done = p->done;
        xSemaphoreGive(s_lock);
        if (!done) {
            i++;
            continue;
        }
        any_done = true;
        s_pending.erase(s_pending.begin() + (long)i);
        ap_sender_t *s = p->s;
        if (!s && !p->cancelled) {
            s_failed.push_back({p->room, esp_timer_get_time() + 60LL * 1000 * 1000});
        }
        if (s && (p->cancelled || is_member(p->room) || s_member_count >= MAX_ROOMS)) {
            ap_sender_destroy(s);
            s = nullptr;
        }
        if (s && joining && s_member_count > 0 && ap_group_join(s_group, s_member_count, s) != 0) {
            ESP_LOGW(TAG, "%s could not join", p->room);
            ap_sender_destroy(s);
            s = nullptr;
        }
        if (s) {
            s_members[s_member_count].s = s;
            snprintf(s_members[s_member_count].name, sizeof(s_members[0].name), "%s", p->room);
            s_members[s_member_count].alac = p->alac;
            s_members[s_member_count].lead_ms = p->lead_ms;
            s_member_count++;
            sync_group();
            if (joining) {
                announce_to(s);
            }
            update_status();
        }
        delete p;
    }
    if (any_done) {
        update_members(); // start any connections that waited for a slot
    }
}

// Starts connecting the rooms (in parallel, background tasks).
void connect_start(const char *receivers)
{
    // A session kept open from the last play may have the other format or
    // another lead (console "alac", "lead" since): reconnect it, so the
    // switch applies.
    for (size_t i = s_member_count; i-- > 0;) {
        if (s_members[i].alac != s_alac || s_members[i].lead_ms != s_lead_ms) {
            remove_member(i);
        }
    }
    for (auto *p : s_pending) {
        if (p->alac != s_alac || p->lead_ms != s_lead_ms) {
            p->cancelled = true;
        }
    }
    s_rooms = split_rooms(receivers);
    s_failed.clear(); // an explicit play tries every room again
    update_members();
}

// Waits for the connections connect_start began and starts the rooms ready
// on one timeline. Waits a little for the others so they start together,
// but not for a room that is slow or gone: those join the playing group
// later.
bool connect_finish()
{
    int64_t first_ready = 0;
    while (!s_pending.empty()) {
        if (s_member_count > 0) {
            if (first_ready == 0) {
                first_ready = esp_timer_get_time();
            } else if (esp_timer_get_time() - first_ready > 1500 * 1000) {
                break;
            }
            ap_group_idle(s_group, s_member_count, 20);
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        poll_pending(false);
    }
    if (s_member_count == 0) {
        return false;
    }
    return ap_group_flush(s_group, s_member_count) > 0;
}

// The prefetched decoder for index, waiting for the opener if needed (the
// receiver's sockets are serviced meanwhile). nullptr if there is none.
audio_file_t *take_prefetched(int index)
{
    if (!s_prefetch || s_prefetch->index != index) {
        prefetch_cancel();
        return nullptr;
    }
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool done = s_prefetch->done;
        xSemaphoreGive(s_lock);
        if (done) {
            break;
        }
        if (s_connected) {
            ap_group_idle(s_group, s_member_count, 20);
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    audio_file_t *f = s_prefetch->file;
    delete s_prefetch;
    s_prefetch = nullptr;
    return f;
}

// Now-playing info for the receiver (Control Center, HomePod screens).
// Failures are only logged: not every receiver takes metadata.
void announce_to(ap_sender_t *s)
{
    if (!s_file) {
        return;
    }
    PlayerStatus st = player_status();
    ap_sender_set_metadata(s, st.track, st.artist, st.album);
    uint64_t len = track_length();
    if (len > 0) {
        ap_sender_set_progress(s, s_frames_played, len);
    }
}

void announce_track()
{
    for (size_t i = 0; i < s_member_count; i++) {
        announce_to(s_members[i].s);
    }
}

// Downloads follow the playing track (cache_want), in windows of
// CACHE_WANT_MAX tracks: a 100-track playlist queued at once cost a stat()
// per track on the card (8 s before the speakers were even contacted) and
// an entry per track in RAM. Moved on one track at a time, so each call
// adds one new entry; the window always covers the next HEAD tracks.
void want(int from)
{
    s_want_from = from;
    cache_want(s_tracks, from);
}

void want_ahead(int index)
{
    int n = (int)s_tracks.size();
    if (n > CACHE_WANT_MAX && index > s_want_from && index < n) {
        want(index);
    }
}

bool open_track(int index)
{
    close_file();
    s_frames_played = 0;
    while (index >= 0 && index < (int)s_tracks.size()) {
        const char *p = s_tracks[index].c_str();
        int64_t t0 = esp_timer_get_time();
        set_loading(true); // the screen says "Loading" if this takes a while
        s_file = take_prefetched(index);
        if (!s_file) {
            s_file = open_source(p, true);
        }
        set_loading(false);
        int64_t open_ms = (esp_timer_get_time() - t0) / 1000;
        if (open_ms > 100) {
            ESP_LOGW(TAG, "track open took %lld ms", open_ms);
        }
        if (s_file) {
            s_index = index;
            want_ahead(index);
            ESP_LOGI(TAG, "track %d/%d: %s (%u Hz, %u ch)", index + 1, (int)s_tracks.size(),
                     s_tracks[index].c_str(), (unsigned)audio_file_source_rate(s_file),
                     (unsigned)audio_file_source_channels(s_file));
            update_status();
            announce_track();
            s_prefetch_wanted = index + 1;
            return true;
        }
        ESP_LOGW(TAG, "cannot decode %s, skipping", s_tracks[index].c_str());
        index++;
    }
    return false;
}

void finish_playlist()
{
    close_file();
    prefetch_cancel();
    if (s_connected) {
        ap_group_drain(s_group, s_member_count);
        prune_members();
    }
    s_tracks.clear();
        s_track_info.clear();
    s_index = -1;
    s_idle_since = esp_timer_get_time();
    set_state(PlayerState::Idle);
    update_status();
}

void handle(const Command &c)
{
    switch (c.cmd) {
    case Cmd::Play: {
        prefetch_cancel();
        close_file();
        set_message("");
        // Feedback at once: fetching a Plex track list takes 1-2 s (more for
        // a playlist). The screen shows "Loading" (and the title, when the
        // UI started the play) until the tracks are known.
        s_tracks.clear();
        s_track_info.clear();
        s_index = -1;
        snprintf(s_connected_receiver, sizeof(s_connected_receiver), "%.63s", c.receiver);
        {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            snprintf(s_status.pending_title, sizeof(s_status.pending_title), "%s", c.title);
            s_status.shuffled = plex_is_playlist(c.path);
            s_status.loading = true;
            xSemaphoreGive(s_lock);
        }
        update_status();
        set_state(PlayerState::Connecting);
        s_tracks = collect_tracks(c.path, &s_track_info);
        set_loading(false);
        if (s_tracks.empty()) {
            ESP_LOGE(TAG, "nothing playable in %s", c.path);
            set_message(is_plex_ref(c.path) && !plex_offline() ? "Could not reach Plex"
                                                               : "Nothing to play");
            update_status();
            set_state(PlayerState::Error);
            return;
        }
        // Playlists always play shuffled; albums in order.
        if (plex_is_playlist(c.path)) {
            for (size_t i = s_tracks.size(); i > 1; i--) {
                size_t j = esp_random() % i;
                std::swap(s_tracks[i - 1], s_tracks[j]);
                if (s_track_info.size() == s_tracks.size()) {
                    std::swap(s_track_info[i - 1], s_track_info[j]);
                }
            }
            ESP_LOGI(TAG, "shuffled %u tracks", (unsigned)s_tracks.size());
        }
        update_status();
        // The connectors start first (their stacks are internal RAM, taken
        // before anything else can), then the downloads, while they pair.
        connect_start(c.receiver);
        want(0);
        if (!connect_finish()) {
            disconnect();
            char msg[80];
            snprintf(msg, sizeof(msg), "%.60s did not answer", c.receiver);
            set_message(msg);
            s_tracks.clear();
            s_track_info.clear();
            update_status();
            set_state(PlayerState::Error);
            return;
        }
        if (open_track(0)) {
            set_state(PlayerState::Playing);
        } else {
            ESP_LOGE(TAG, "no track of %s could be opened", c.path);
            set_message("No track could be played");
            finish_playlist();
            set_state(PlayerState::Error); // "Could not play" on screen
        }
        break;
    }
    case Cmd::Stop:
        prefetch_cancel();
        close_file();
        if (s_connected) {
            ap_group_flush(s_group, s_member_count);
        }
        s_tracks.clear();
        s_track_info.clear();
        s_index = -1;
        s_idle_since = esp_timer_get_time();
        set_state(PlayerState::Idle);
        break;
    case Cmd::Pause:
        if (s_status.state == PlayerState::Playing) {
            ap_group_flush(s_group, s_member_count);
            set_state(PlayerState::Paused);
        } else if (s_status.state == PlayerState::Paused) {
            // The flush on pause dropped about a second of buffered audio;
            // resume from where the decoder is, which is close enough.
            set_state(PlayerState::Playing);
        }
        break;
    case Cmd::Next:
    case Cmd::Prev:
        if (s_file || s_status.state == PlayerState::Paused) {
            int target = s_index + (c.cmd == Cmd::Next ? 1 : -1);
            if (target < 0) {
                target = 0;
            }
            ap_group_flush(s_group, s_member_count);
            // Downloads follow from the new track (and the next ones get
            // their head start early, see cache.cpp head_job).
            if (target < (int)s_tracks.size()) {
                want(target);
            }
            if (!open_track(target)) {
                finish_playlist();
            }
        }
        break;
    case Cmd::Volume:
        s_volume = std::clamp(c.value, 0, 100);
        for (size_t i = 0; i < s_member_count; i++) {
            ap_sender_set_volume_pct(s_members[i].s, (float)s_volume);
        }
        break;
    case Cmd::Rooms: {
        s_rooms = split_rooms(c.receiver);
        bool playing = s_file && (s_status.state == PlayerState::Playing ||
                                  s_status.state == PlayerState::Paused);
        if (playing) {
            update_members(); // joins happen in the loop as connections finish
            if (s_member_count == 0 && s_pending.empty()) {
                ESP_LOGW(TAG, "no rooms left: stopping");
                close_file();
                prefetch_cancel();
                s_tracks.clear();
        s_track_info.clear();
                s_index = -1;
                set_state(PlayerState::Idle);
            }
        } else {
            // Not playing: drop sessions with rooms no longer wanted; the
            // others connect at the next play.
            for (auto *p : s_pending) {
                if (!is_wanted(p->room)) {
                    p->cancelled = true;
                }
            }
            for (size_t i = s_member_count; i-- > 0;) {
                if (std::find_if(s_rooms.begin(), s_rooms.end(), [&](const std::string &r) {
                        return strcasecmp(r.c_str(), s_members[i].name) == 0;
                    }) == s_rooms.end()) {
                    remove_member(i);
                }
            }
        }
        break;
    }
    }
    update_status();
}

void player_task(void *)
{
    static int16_t pcm[AP_SENDER_FRAMES_PER_PACKET * 2];
    Command c;
    // Decode timing, logged every 10 s while streaming.
    int64_t stats_since = 0, read_us_total = 0, read_us_max = 0;
    unsigned read_count = 0, reads_slow = 0, skips_seen = ap_sender_clock_skips();

    for (;;) {
        bool streaming = s_file && s_status.state == PlayerState::Playing;

        // Block for commands only when there is no audio to push.
        TickType_t wait = streaming ? 0 : pdMS_TO_TICKS(s_connected ? 50 : 1000);
        while (xQueueReceive(s_queue, &c, wait) == pdTRUE) {
            handle(c);
            wait = 0;
        }
        streaming = s_file && s_status.state == PlayerState::Playing;
        if (!s_pending.empty()) {
            poll_pending(s_file != nullptr);
        }
        if (streaming && s_member_count == 0) {
            // Every room was swapped for ones still connecting: wait for them.
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        if (streaming) {
            int64_t t0 = esp_timer_get_time();
            size_t n = audio_file_read(s_file, pcm, AP_SENDER_FRAMES_PER_PACKET);
            int64_t took = esp_timer_get_time() - t0;
            read_us_total += took;
            read_count++;
            if (took > read_us_max) {
                read_us_max = took;
            }
            if (took > 50000) {
                reads_slow++;
            }
            if (t0 - stats_since > 10000000) {
                int ring_kb, wait_ms;
                cache_take_read_stats(&ring_kb, &wait_ms);
                unsigned skips = ap_sender_clock_skips();
                ESP_LOGI(TAG,
                         "decode: %u reads, avg %lld us, max %lld ms, %u over 50 ms; "
                         "read ring min %d KB, longest wait %d ms; clock skips %u",
                         read_count, read_count ? read_us_total / read_count : 0,
                         read_us_max / 1000, reads_slow, ring_kb, wait_ms, skips - skips_seen);
                skips_seen = skips;
                stats_since = t0;
                read_us_total = read_us_max = 0;
                read_count = reads_slow = 0;
            }
            if (n == 0) {
                if (!open_track(s_index + 1)) {
                    finish_playlist();
                }
                continue;
            }
            int live = ap_group_write(s_group, s_member_count, pcm, n);
            if (live < (int)s_member_count) {
                prune_members();
            }
            if (live == 0) {
                ESP_LOGE(TAG, "stream failed: no rooms left");
                disconnect();
                s_tracks.clear();
        s_track_info.clear();
                set_state(PlayerState::Error);
                update_status();
                continue;
            }
            s_frames_played += n;
            if ((s_frames_played % (AP_SENDER_SAMPLE_RATE / 2)) < n) {
                update_status();
                maybe_prefetch();
            }
        } else if (s_connected) {
            // Keep the session alive (feedback, timing) while idle or paused,
            // and close it after a while without music.
            int live = ap_group_idle(s_group, s_member_count, 20);
            if (live < (int)s_member_count) {
                prune_members();
            }
            if (live == 0) {
                disconnect();
            } else if (s_status.state == PlayerState::Idle &&
                       esp_timer_get_time() - s_idle_since > IDLE_DISCONNECT_US) {
                ESP_LOGI(TAG, "idle, closing session with %s", s_connected_receiver);
                disconnect();
                update_status();
            }
        }
    }
}

void send(const Command &c)
{
    if (s_queue) {
        xQueueSend(s_queue, &c, pdMS_TO_TICKS(100));
    }
}

} // namespace

void player_start()
{
    if (s_queue) {
        return;
    }
    // ~7 KB of commands (long paths): PSRAM, only tasks touch it.
    s_queue = xQueueCreateWithCaps(8, sizeof(Command), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_lock = xSemaphoreCreateMutex();
    s_status = {};
    s_status.state = PlayerState::Idle;
    s_status.volume = s_volume;
    s_index = -1;
    // Decoding plus AirPlay crypto: give it its own core.
    xTaskCreatePinnedToCore(player_task, "player", 24 * 1024, nullptr, 6, nullptr, 1);
}

void player_play(const char *receiver, const char *path, const char *title)
{
    Command c = {};
    c.cmd = Cmd::Play;
    snprintf(c.receiver, sizeof(c.receiver), "%s", receiver);
    snprintf(c.path, sizeof(c.path), "%s", path);
    snprintf(c.title, sizeof(c.title), "%s", title ? title : "");
    send(c);
}

bool player_busy()
{
    if (!s_lock) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = s_status.state == PlayerState::Connecting || s_status.state == PlayerState::Playing;
    xSemaphoreGive(s_lock);
    return busy;
}

void player_set_rooms(const char *receivers)
{
    Command c = {};
    c.cmd = Cmd::Rooms;
    snprintf(c.receiver, sizeof(c.receiver), "%s", receivers);
    send(c);
}

void player_stop() { send({Cmd::Stop, 0, {}, {}, {}}); }
void player_pause() { send({Cmd::Pause, 0, {}, {}, {}}); }
void player_next() { send({Cmd::Next, 0, {}, {}, {}}); }
void player_prev() { send({Cmd::Prev, 0, {}, {}, {}}); }
void player_set_volume(int pct) { send({Cmd::Volume, pct, {}, {}, {}}); }

void player_set_alac(bool on) { s_alac = on; }
bool player_alac() { return s_alac; }
void player_set_lead_ms(int ms) { s_lead_ms = ms < 500 ? 500 : ms > 10000 ? 10000 : ms; }
int player_lead_ms() { return s_lead_ms; }

PlayerStatus player_status()
{
    PlayerStatus st;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    st = s_status;
    xSemaphoreGive(s_lock);
    return st;
}

const char *player_state_name(PlayerState s)
{
    switch (s) {
    case PlayerState::Idle: return "idle";
    case PlayerState::Connecting: return "connecting";
    case PlayerState::Playing: return "playing";
    case PlayerState::Paused: return "paused";
    case PlayerState::Error: return "error";
    }
    return "?";
}
