#include "player.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <vector>

#include "airplay_sender.h"
#include "audio_file.h"
#include "esp_timer.h"
#include "http_stream.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "receivers.h"

static const char *TAG = "player";

namespace {

enum class Cmd { Play, Stop, Pause, Next, Prev, Volume };

struct Command {
    Cmd cmd;
    int value;
    char receiver[64];
    char path[512]; // percent-encoded album URLs get long
};

// How long an idle session is kept open after playback ends, so the next
// tag on the same receiver starts quickly.
constexpr int64_t IDLE_DISCONNECT_US = 30LL * 1000 * 1000;

QueueHandle_t s_queue;
SemaphoreHandle_t s_lock;
PlayerStatus s_status;

ap_sender_t *s_sender;
bool s_connected;
char s_connected_receiver[64];
std::vector<std::string> s_tracks;
int s_index;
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

void prefetch_task(void *arg)
{
    auto *p = static_cast<Prefetch *>(arg);
    const char *path = p->path.c_str();
    audio_file_t *f = is_http_url(path) ? http_audio_open(path) : audio_file_open(path);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool abandoned = p->abandoned;
    p->file = f;
    p->done = true;
    xSemaphoreGive(s_lock);
    if (abandoned) {
        audio_file_close(f);
        delete p;
    }
    vTaskDelete(nullptr);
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
    if (xTaskCreatePinnedToCore(prefetch_task, "prefetch", 16 * 1024, p, 4, nullptr, 0) != pdPASS) {
        delete p;
        return;
    }
    s_prefetch = p;
}

void set_state(PlayerState st)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = st;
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
        if (m && m->title[0]) {
            snprintf(s_status.track, sizeof(s_status.track), "%s", m->title);
        } else {
            std::string name = url_display_name(s_tracks[s_index]);
            size_t dot = name.find_last_of('.');
            if (dot != std::string::npos && dot > 0) {
                name.resize(dot);
            }
            snprintf(s_status.track, sizeof(s_status.track), "%s", name.c_str());
        }
        if (m) {
            snprintf(s_status.artist, sizeof(s_status.artist), "%s", m->artist);
            snprintf(s_status.album, sizeof(s_status.album), "%s", m->album);
        }
    } else {
        s_status.track[0] = 0;
    }
    s_status.track_index = s_index;
    s_status.track_count = (int)s_tracks.size();
    s_status.volume = s_volume;
    s_status.position_ms = (uint32_t)(s_frames_played * 1000 / AP_SENDER_SAMPLE_RATE);
    s_status.duration_ms =
        s_file ? (uint32_t)(audio_file_length_frames(s_file) * 1000 / AP_SENDER_SAMPLE_RATE) : 0;
    xSemaphoreGive(s_lock);
}

std::vector<std::string> collect_tracks(const char *path)
{
    std::vector<std::string> out;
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

void disconnect()
{
    close_file();
    prefetch_cancel();
    if (s_connected) {
        ap_sender_disconnect(s_sender);
        s_connected = false;
    }
    s_connected_receiver[0] = 0;
}

bool connect_to(const char *receiver)
{
    if (s_connected && strcmp(s_connected_receiver, receiver) == 0) {
        return ap_sender_flush(s_sender) == 0;
    }
    disconnect();

    // A remembered address first (no mDNS wait); if that fails, browse
    // again: the receiver may have a new address.
    Receiver rx;
    bool ok = false;
    for (int attempt = 0; attempt < 2 && !ok; attempt++) {
        if (!receivers_resolve(receiver, &rx, attempt > 0, 3000)) {
            if (attempt > 0) {
                ESP_LOGE(TAG, "receiver %s not found", receiver);
                return false;
            }
            continue;
        }
        ESP_LOGI(TAG, "connecting to %s (%s:%u)", receiver, rx.ip, rx.port);
        ok = ap_sender_connect(s_sender, rx.ip, rx.port) == 0;
    }
    if (!ok) {
        ESP_LOGE(TAG, "could not connect to %s", receiver);
        return false;
    }
    receivers_remember(rx);
    s_connected = true;
    snprintf(s_connected_receiver, sizeof(s_connected_receiver), "%s", receiver);
    ap_sender_set_volume_pct(s_sender, (float)s_volume);
    return true;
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
            ap_sender_idle(s_sender, 20);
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
void announce_track()
{
    if (!s_connected || !s_file) {
        return;
    }
    PlayerStatus st = player_status();
    ap_sender_set_metadata(s_sender, st.track, st.artist, st.album);
    uint64_t len = audio_file_length_frames(s_file);
    if (len > 0) {
        ap_sender_set_progress(s_sender, s_frames_played, len);
    }
}

bool open_track(int index)
{
    close_file();
    s_frames_played = 0;
    while (index >= 0 && index < (int)s_tracks.size()) {
        const char *p = s_tracks[index].c_str();
        int64_t t0 = esp_timer_get_time();
        s_file = take_prefetched(index);
        if (!s_file) {
            s_file = is_http_url(p) ? http_audio_open(p) : audio_file_open(p);
        }
        int64_t open_ms = (esp_timer_get_time() - t0) / 1000;
        if (open_ms > 100) {
            ESP_LOGW(TAG, "track open took %lld ms", open_ms);
        }
        if (s_file) {
            s_index = index;
            ESP_LOGI(TAG, "track %d/%d: %s (%u Hz, %u ch)", index + 1, (int)s_tracks.size(),
                     s_tracks[index].c_str(), (unsigned)audio_file_source_rate(s_file),
                     (unsigned)audio_file_source_channels(s_file));
            update_status();
            announce_track();
            prefetch_start(index + 1);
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
        ap_sender_drain(s_sender);
    }
    s_tracks.clear();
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
        s_tracks = collect_tracks(c.path);
        if (s_tracks.empty()) {
            ESP_LOGE(TAG, "nothing playable in %s", c.path);
            set_state(PlayerState::Error);
            return;
        }
        set_state(PlayerState::Connecting);
        if (!connect_to(c.receiver)) {
            disconnect();
            set_state(PlayerState::Error);
            return;
        }
        if (open_track(0)) {
            set_state(PlayerState::Playing);
        } else {
            finish_playlist();
        }
        break;
    }
    case Cmd::Stop:
        prefetch_cancel();
        close_file();
        if (s_connected) {
            ap_sender_flush(s_sender);
        }
        s_tracks.clear();
        s_index = -1;
        s_idle_since = esp_timer_get_time();
        set_state(PlayerState::Idle);
        break;
    case Cmd::Pause:
        if (s_status.state == PlayerState::Playing) {
            ap_sender_flush(s_sender);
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
            ap_sender_flush(s_sender);
            if (!open_track(target)) {
                finish_playlist();
            }
        }
        break;
    case Cmd::Volume:
        s_volume = std::clamp(c.value, 0, 100);
        if (s_connected) {
            ap_sender_set_volume_pct(s_sender, (float)s_volume);
        }
        break;
    }
    update_status();
}

void player_task(void *)
{
    static int16_t pcm[AP_SENDER_FRAMES_PER_PACKET * 2];
    Command c;

    for (;;) {
        bool streaming = s_file && s_status.state == PlayerState::Playing;

        // Block for commands only when there is no audio to push.
        TickType_t wait = streaming ? 0 : pdMS_TO_TICKS(s_connected ? 50 : 1000);
        while (xQueueReceive(s_queue, &c, wait) == pdTRUE) {
            handle(c);
            wait = 0;
        }
        streaming = s_file && s_status.state == PlayerState::Playing;

        if (streaming) {
            size_t n = audio_file_read(s_file, pcm, AP_SENDER_FRAMES_PER_PACKET);
            if (n == 0) {
                if (!open_track(s_index + 1)) {
                    finish_playlist();
                }
                continue;
            }
            if (ap_sender_write(s_sender, pcm, n) != 0) {
                ESP_LOGE(TAG, "stream to %s failed", s_connected_receiver);
                s_connected = false;
                disconnect();
                s_tracks.clear();
                set_state(PlayerState::Error);
                update_status();
                continue;
            }
            s_frames_played += n;
            if ((s_frames_played % (AP_SENDER_SAMPLE_RATE / 2)) < n) {
                update_status();
            }
        } else if (s_connected) {
            // Keep the session alive (feedback, timing) while idle or paused,
            // and close it after a while without music.
            if (ap_sender_idle(s_sender, 20) != 0) {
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
    s_queue = xQueueCreate(8, sizeof(Command));
    s_lock = xSemaphoreCreateMutex();
    s_status = {};
    s_status.state = PlayerState::Idle;
    s_status.volume = s_volume;
    s_index = -1;
    ap_sender_config_t cfg = {.name = "Vyknoll", .device_id = "02:56:59:4B:4E:4C"};
    s_sender = ap_sender_create(&cfg);
    // Decoding plus AirPlay crypto: give it its own core.
    xTaskCreatePinnedToCore(player_task, "player", 24 * 1024, nullptr, 6, nullptr, 1);
}

void player_play(const char *receiver, const char *path)
{
    Command c = {};
    c.cmd = Cmd::Play;
    snprintf(c.receiver, sizeof(c.receiver), "%s", receiver);
    snprintf(c.path, sizeof(c.path), "%s", path);
    send(c);
}

void player_stop() { send({Cmd::Stop, 0, {}, {}}); }
void player_pause() { send({Cmd::Pause, 0, {}, {}}); }
void player_next() { send({Cmd::Next, 0, {}, {}}); }
void player_prev() { send({Cmd::Prev, 0, {}, {}}); }
void player_set_volume(int pct) { send({Cmd::Volume, pct, {}, {}}); }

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
