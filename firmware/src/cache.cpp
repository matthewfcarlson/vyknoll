#include "cache.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

#include "psram_task.h"
#include "audio_file.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "plex.h"
#include "storage.h"

static const char *TAG = "cache";

namespace {

constexpr const char *DIR_PATH = STORAGE_ROOT "/vyknoll";
constexpr const char *CACHE_DIR = STORAGE_ROOT "/vyknoll/cache";

constexpr int64_t START_BYTES = 1024 * 1024;      // about 10 s of FLAC, 30 s of MP3
constexpr int64_t SYNC_BYTES = 256 * 1024;        // fsync and publish this often
constexpr int64_t LEAD_BYTES = 3 * 1024 * 1024;   // ahead of the reader: no hurry
constexpr int64_t SLOW_BPS = 150 * 1024;          // while streaming (FLAC plays at ~110 KB/s)
uint64_t RESERVE_BYTES = 512ULL << 20;            // keep this much of the card free
constexpr size_t WRITE_CHUNK = 16 * 1024;         // DMA-capable, internal RAM
constexpr size_t READ_CHUNK = 8 * 1024;
constexpr size_t RING_BYTES = 256 * 1024;         // PSRAM, per open track
constexpr int MAX_FAILS = 3;
// Not constexpr: the console can lower them to test eviction (cache water).
int HIGH_WATER_PCT = 90; // idle eviction starts above this much of the card in use
int LOW_WATER_PCT = 80;  // and stops here; prefill also stops here
volatile bool s_housekeep_now;

struct Entry {
    std::string url;
    std::string key;
    int64_t have = 0;   // bytes on the card that a reader may use (synced)
    int64_t total = -1; // from Content-Length; -1 unknown (transcodes)
    bool complete = false;
    int fails = 0;
    int64_t reader_pos = -1; // the playing track's read position, or -1
    int readers = 0;         // open Readers (they hold the pointer)
    int waiting = 0;         // players waiting for a head start (download at full speed)
    bool prefill = false;    // queued by cache_prefill (waits while streaming)
};

SemaphoreHandle_t s_lock;
std::vector<Entry *> s_entries; // tracks in use; idle ones are pruned
std::deque<Entry *> s_queue;    // download order
// Every track of the album last given to cache_want, cached or not: its
// cached tracks are not queued, but eviction must keep them too (it once
// deleted the rest of the album to make room for its first track).
std::vector<std::string> s_album_keys;
Entry *s_downloading;
volatile bool s_preempt;
constexpr int HEAD_TRACKS = 2; // while playing, the next tracks get a head start early
volatile bool s_streaming;
TaskHandle_t s_task;
bool s_ready;

struct Lock {
    Lock() { xSemaphoreTake(s_lock, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(s_lock); }
};

std::string final_path(const Entry *e) { return std::string(CACHE_DIR) + "/" + e->key; }
std::string part_path(const Entry *e) { return final_path(e) + ".part"; }

bool is_transcode(const std::string &url) { return url.find("/transcode/") != std::string::npos; }

uint64_t fnv64(const char *s)
{
    uint64_t h = 1469598103934665603ULL;
    for (; *s; s++) {
        h = (h ^ (uint8_t)*s) * 1099511628211ULL;
    }
    return h;
}

// Under s_lock.
Entry *entry_for(const char *url)
{
    for (Entry *e : s_entries) {
        if (e->url == url) {
            return e;
        }
    }
    auto *e = new Entry();
    e->url = url;
    e->key = cache_key(url);
    struct stat st;
    if (stat(final_path(e).c_str(), &st) == 0) {
        e->have = e->total = st.st_size;
        e->complete = true;
    } else if (!is_transcode(e->url) && stat(part_path(e).c_str(), &st) == 0) {
        e->have = st.st_size; // resumed with a Range request
    }
    s_entries.push_back(e);
    return e;
}

// ------------------------------------------------------------ eviction

bool card_space(uint64_t *total, uint64_t *free_bytes)
{
    *total = *free_bytes = 0;
    return esp_vfs_fat_info(STORAGE_ROOT, total, free_bytes) == ESP_OK && *total > 0;
}

void evict_until_free(uint64_t want);

// Deletes a complete track file unless it belongs to the album being
// played, is queued for download or is open for reading. Returns whether
// it was deleted.
bool remove_unless_busy(const std::string &name)
{
    Lock lock;
    bool busy = std::find(s_album_keys.begin(), s_album_keys.end(), name) != s_album_keys.end() ||
                std::any_of(s_queue.begin(), s_queue.end(),
                            [&](const Entry *e) { return e->key == name; }) ||
                std::any_of(s_entries.begin(), s_entries.end(),
                            [&](const Entry *e) { return e->key == name && e->readers > 0; });
    if (busy) {
        return false;
    }
    if (unlink((std::string(CACHE_DIR) + "/" + name).c_str()) != 0) {
        return false;
    }
    for (Entry *e : s_entries) {
        if (e->key == name) {
            e->complete = false;
            e->have = 0;
        }
    }
    return true;
}

// Frees space until RESERVE_BYTES + need are free (on demand, before a
// download).
void make_room(int64_t need)
{
    evict_until_free(RESERVE_BYTES + (need > 0 ? (uint64_t)need : 0));
}

// Deletes the least recently used complete tracks that are not in use (see
// remove_unless_busy) until `want` bytes are free.
void evict_until_free(uint64_t want)
{
    uint64_t total = 0, free_bytes = 0;
    if (!card_space(&total, &free_bytes) || free_bytes >= want) {
        return;
    }
    struct Victim {
        std::string name;
        time_t mtime;
        off_t size;
    };
    std::vector<Victim> files;
    DIR *d = opendir(CACHE_DIR);
    if (!d) {
        return;
    }
    while (struct dirent *de = readdir(d)) {
        std::string name = de->d_name;
        if (name.size() > 5 && name.compare(name.size() - 5, 5, ".part") == 0) {
            continue;
        }
        struct stat st;
        if (stat((std::string(CACHE_DIR) + "/" + name).c_str(), &st) == 0) {
            files.push_back({name, st.st_mtime, st.st_size});
        }
    }
    closedir(d);
    std::sort(files.begin(), files.end(),
              [](const Victim &a, const Victim &b) { return a.mtime < b.mtime; });
    for (const Victim &v : files) {
        if (free_bytes >= want) {
            break;
        }
        if (!remove_unless_busy(v.name)) {
            continue;
        }
        ESP_LOGI(TAG, "evicted %s (%ld KB, last used %ld)", v.name.c_str(), (long)(v.size / 1024),
                 (long)v.mtime);
        free_bytes += (uint64_t)v.size;
    }
}

// ------------------------------------------------------------ download

// A transcode URL carries a session id; each attempt needs a fresh one.
std::string fresh_url(const std::string &url)
{
    if (!is_transcode(url)) {
        return url;
    }
    size_t p = url.find("session=");
    if (p == std::string::npos) {
        return url;
    }
    size_t end = url.find('&', p);
    char id[32];
    snprintf(id, sizeof(id), "session=vyknoll-%08lx", (unsigned long)esp_random());
    return url.substr(0, p) + id + (end == std::string::npos ? "" : url.substr(end));
}

void publish(Entry *e, int64_t have)
{
    Lock lock;
    e->have = have;
}

// Under s_lock. Faster skips: while audio streams and the playing track
// (the front of the queue) is LEAD_BYTES ahead of its reader, the next
// HEAD_TRACKS tracks get their first START_BYTES before the rest of the
// current one, so skipping to them starts at once. Only resumable
// downloads (not transcodes): a head is continued later with a Range.
Entry *head_job()
{
    if (!s_streaming || s_queue.empty()) {
        return nullptr;
    }
    Entry *front = s_queue.front();
    bool ahead = front->complete ||
                 (front->reader_pos >= 0 && front->have - front->reader_pos >= LEAD_BYTES);
    if (!ahead) {
        return nullptr;
    }
    for (size_t i = 1; i < s_queue.size() && i <= HEAD_TRACKS; i++) {
        Entry *e = s_queue[i];
        if (!e->prefill && !e->complete && !is_transcode(e->url) && e->have < START_BYTES &&
            e->fails < MAX_FAILS) {
            return e;
        }
    }
    return nullptr;
}

// Downloads (or resumes) one track. True when it is complete on the card.
// limit > 0 (a head start): stop once that many bytes are on the card, or
// early if the playing track's download falls behind. *stopped: it ended
// on purpose (that, or a yield so head_job() can run), not a failure.
bool fetch(Entry *e, uint8_t *wbuf, int64_t limit = 0, bool *stopped = nullptr)
{
    bool transcode = is_transcode(e->url);
    int64_t from = 0;
    {
        Lock lock;
        from = transcode ? 0 : e->have;
        e->have = from;
    }
    if (e->total > 0) {
        make_room(e->total - from);
    } else {
        make_room(64LL << 20);
    }

    std::string url = fresh_url(e->url);
    plex_before_open(url.c_str());
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 10000;
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 2048;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return false;
    }
    if (plex_owns_url(url.c_str())) {
        plex_add_headers(client, url.c_str());
    }
    if (from > 0) {
        char range[48];
        snprintf(range, sizeof(range), "bytes=%lld-", (long long)from);
        esp_http_client_set_header(client, "Range", range);
    }
    bool ok = false;
    int fd = -1;
    bool offline = plex_offline() && plex_owns_url(url.c_str()); // console test hook
    if (!offline && esp_http_client_open(client, 0) == ESP_OK) {
        int64_t len = esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        if (status == 200 && from > 0) {
            from = 0; // the server ignored Range: start over
        }
        if (status == 200 || status == 206) {
            {
                Lock lock;
                e->have = from;
                if (len > 0) {
                    e->total = from + len;
                }
            }
            // Cut the file back to what we resume from: an earlier attempt
            // may have written past the bytes it published.
            fd = open(part_path(e).c_str(), O_WRONLY | O_CREAT | (from ? 0 : O_TRUNC), 0644);
            if (fd >= 0 && from > 0 &&
                (ftruncate(fd, from) != 0 || lseek(fd, from, SEEK_SET) != from)) {
                ESP_LOGE(TAG, "%s: cannot resume at %lld (errno %d)", e->key.c_str(),
                         (long long)from, errno);
                close(fd);
                fd = -1;
            }
            if (fd < 0) {
                ESP_LOGE(TAG, "%s: cannot write (errno %d)", part_path(e).c_str(), errno);
            }
            ok = fd >= 0;
        } else {
            ESP_LOGE(TAG, "%s: HTTP %d", e->key.c_str(), status);
        }
    } else {
        ESP_LOGE(TAG, "%s: cannot connect", e->key.c_str());
    }

    int64_t have = from, synced = from;
    size_t fill = 0;
    int64_t t0 = esp_timer_get_time(), t0_bytes = have;
    while (ok) {
        if (s_preempt) {
            ESP_LOGI(TAG, "%s: paused at %lld KB for another track", e->key.c_str(),
                     (long long)(have / 1024));
            ok = false;
            break;
        }
        int n = esp_http_client_read(client, reinterpret_cast<char *>(wbuf + fill),
                                     WRITE_CHUNK - fill);
        if (n < 0) {
            ESP_LOGW(TAG, "%s: connection dropped at %lld KB", e->key.c_str(),
                     (long long)((have + fill) / 1024));
            ok = false;
            break;
        }
        fill += (size_t)n;
        bool eof = n == 0;
        if (fill == WRITE_CHUNK || (eof && fill)) {
            if (write(fd, wbuf, fill) != (ssize_t)fill) {
                ESP_LOGE(TAG, "%s: write failed (errno %d)", e->key.c_str(), errno);
                ok = false;
                break;
            }
            have += (int64_t)fill;
            fill = 0;
        }
        if (have - synced >= SYNC_BYTES || eof) {
            fsync(fd);
            synced = have;
            publish(e, have);
        }
        if (eof) {
            break;
        }
        if (limit > 0) {
            bool behind;
            {
                Lock lock;
                Entry *front = s_queue.empty() ? nullptr : s_queue.front();
                behind = front && front != e && !front->complete && front->reader_pos >= 0 &&
                         front->have - front->reader_pos < LEAD_BYTES / 2;
            }
            if (have >= limit || behind) {
                if (stopped) {
                    *stopped = true;
                }
                ok = false; // the rest comes later
                break;
            }
        }
        // Slow down while audio is streaming, unless the player is close
        // behind this download.
        if (s_streaming) {
            int64_t reader;
            bool waited_for;
            {
                Lock lock;
                reader = e->reader_pos;
                waited_for = e->waiting > 0;
            }
            bool needed = waited_for || (reader >= 0 && have - reader < LEAD_BYTES);
            if (!needed && limit == 0 && stopped && !transcode) {
                bool heads;
                {
                    Lock lock;
                    heads = head_job() != nullptr;
                }
                if (heads) {
                    *stopped = true;
                    ok = false;
                    break;
                }
            }
            if (!needed) {
                int64_t due = t0 + (have + (int64_t)fill - t0_bytes) * 1000000 / SLOW_BPS;
                int64_t wait = due - esp_timer_get_time();
                if (wait > 0) {
                    vTaskDelay(pdMS_TO_TICKS(std::min<int64_t>(wait / 1000, 200)) + 1);
                }
            } else {
                t0 = esp_timer_get_time();
                t0_bytes = have;
            }
        } else {
            t0 = esp_timer_get_time();
            t0_bytes = have;
        }
    }
    bool complete = false;
    if (fd >= 0) {
        fsync(fd);
        close(fd);
        synced = have; // everything written is on the card now
        publish(e, synced);
    }
    if (ok) {
        complete = e->total > 0 ? synced == e->total
                                : esp_http_client_is_complete_data_received(client);
        if (!complete) {
            ESP_LOGW(TAG, "%s: ended short (%lld of %lld bytes)", e->key.c_str(),
                     (long long)synced, (long long)e->total);
        }
    }
    esp_http_client_cleanup(client);

    if (complete) {
        std::string part = part_path(e), fin = final_path(e);
        unlink(fin.c_str());
        if (rename(part.c_str(), fin.c_str()) == 0) {
            Lock lock;
            e->complete = true;
            e->total = e->have = synced;
            ESP_LOGI(TAG, "%s: cached (%lld KB)", e->key.c_str(), (long long)(synced / 1024));
            return true;
        }
        ESP_LOGE(TAG, "%s: rename failed (errno %d)", e->key.c_str(), errno);
    } else if (transcode && fd >= 0) {
        unlink(part_path(e).c_str()); // cannot resume a transcode
        publish(e, 0);
    }
    return false;
}

// Under s_lock. Forgets tracks nobody is using (a new Entry is a stat).
void prune()
{
    auto idle = [](Entry *e) { return e->readers == 0 && e != s_downloading; };
    for (Entry *&e : s_entries) {
        if (idle(e)) {
            delete e;
            e = nullptr;
        }
    }
    s_entries.erase(std::remove_if(s_entries.begin(), s_entries.end(),
                                   [](Entry *e) { return e == nullptr; }),
                    s_entries.end());
}

// Scheduled eviction while idle: above HIGH_WATER of the card in use,
// delete least recently used tracks down to LOW_WATER.
// File times are what eviction orders by. Until SNTP has set the clock
// they read 1980, so a file played now would look like the oldest.
bool clock_valid()
{
    return time(nullptr) > 1735689600; // 2025-01-01
}

void housekeeping()
{
    static int64_t last;
    int64_t now = esp_timer_get_time();
    if (last && now - last < 10 * 60 * 1000000LL && !s_housekeep_now) {
        return;
    }
    if (!clock_valid()) {
        return; // scheduled eviction waits for real file times
    }
    s_housekeep_now = false;
    last = now;
    uint64_t total, free_bytes;
    if (card_space(&total, &free_bytes)) {
        ESP_LOGI(TAG, "housekeeping: %llu of %llu MB in use (evict above %d%%, down to %d%%)",
                 (unsigned long long)((total - free_bytes) >> 20),
                 (unsigned long long)(total >> 20), HIGH_WATER_PCT, LOW_WATER_PCT);
    }
    if (card_space(&total, &free_bytes) && free_bytes < total / 100 * (100 - HIGH_WATER_PCT)) {
        ESP_LOGI(TAG, "card over %d%% full: evicting down to %d%%", HIGH_WATER_PCT, LOW_WATER_PCT);
        evict_until_free(total / 100 * (100 - LOW_WATER_PCT));
    }
}

uint8_t *s_wbuf; // WRITE_CHUNK, allocated by cache_init

void download_task(void *)
{
    uint8_t *wbuf = s_wbuf;
    for (;;) {
        Entry *e = nullptr;
        {
            Lock lock;
            s_preempt = false;
            while (!s_queue.empty() && (s_queue.front()->complete || s_queue.front()->fails >= MAX_FAILS)) {
                s_queue.front()->prefill = false;
                s_queue.pop_front();
            }
            // Prefill only uses the air while nothing is streaming.
            if (!s_queue.empty() && !(s_streaming && s_queue.front()->prefill)) {
                e = s_queue.front();
            }
            s_downloading = e;
            if (s_queue.empty()) {
                prune();
            }
        }
        if (!e || !wbuf) {
            if (!s_streaming) {
                housekeeping();
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }
        Entry *head;
        {
            Lock lock;
            head = head_job();
            if (head) {
                s_downloading = head;
            }
        }
        if (head) {
            ESP_LOGI(TAG, "%s: head start for a quick skip", head->key.c_str());
            bool stopped = false;
            bool done = fetch(head, wbuf, START_BYTES, &stopped);
            bool failed = !done && !stopped && !s_preempt;
            {
                Lock lock;
                s_downloading = nullptr;
                if (failed) {
                    head->fails++;
                }
            }
            if (failed) {
                vTaskDelay(pdMS_TO_TICKS(500 * head->fails));
            }
            continue;
        }
        bool yielded = false;
        if (!fetch(e, wbuf, 0, &yielded)) {
            if (s_preempt || yielded) {
                continue;
            }
            Lock lock;
            e->fails++;
            if (e->fails >= MAX_FAILS) {
                ESP_LOGE(TAG, "%s: giving up after %d attempts", e->key.c_str(), e->fails);
            }
        }
        if (!e->complete && !s_preempt) {
            vTaskDelay(pdMS_TO_TICKS(500 * e->fails));
        }
    }
}

// ------------------------------------------------------------ reading

constexpr EventBits_t EV_DONE = BIT0, EV_STOP = BIT1, EV_EXITED = BIT2;

struct Reader {
    Entry *e;
    bool playing; // updates e->reader_pos
    StreamBufferHandle_t ring;
    StaticStreamBuffer_t ring_struct;
    uint8_t *storage;
    EventGroupHandle_t events;
    int64_t pos = 0; // decoder position
    bool error = false;
};

void reader_task(void *arg)
{
    auto *r = static_cast<Reader *>(arg);
    // PSRAM: internal RAM is scarce, and a track needs only ~0.1 MB/s.
    uint8_t *buf = static_cast<uint8_t *>(heap_caps_malloc(READ_CHUNK, MALLOC_CAP_SPIRAM));
    int fd = -1;
    bool fd_final = false;
    int64_t fpos = 0;
    while (buf && !(xEventGroupGetBits(r->events) & EV_STOP)) {
        int64_t avail;
        bool complete;
        {
            Lock lock;
            complete = r->e->complete;
            avail = r->e->have;
        }
        if (fpos >= avail) {
            if (complete) {
                break; // end of track
            }
            if (fd >= 0) {
                close(fd); // FatFs fixes the size at open: reopen to see more
                fd = -1;
            }
            {
                Lock lock;
                if (!r->e->complete && r->e->fails >= MAX_FAILS && s_downloading != r->e) {
                    r->error = true;
                }
            }
            if (r->error) {
                ESP_LOGE(TAG, "%s: download failed at %lld KB", r->e->key.c_str(),
                         (long long)(fpos / 1024));
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (fd < 0 || (complete && !fd_final)) {
            if (fd >= 0) {
                close(fd);
            }
            fd_final = complete;
            fd = open((complete ? final_path(r->e) : part_path(r->e)).c_str(), O_RDONLY);
            if (fd < 0 || lseek(fd, fpos, SEEK_SET) != fpos) {
                // Renamed between the check and the open: try again.
                if (fd >= 0) {
                    close(fd);
                }
                fd = -1;
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
        }
        size_t want = (size_t)std::min<int64_t>(READ_CHUNK, avail - fpos);
        ssize_t n = read(fd, buf, want);
        if (n <= 0) {
            close(fd);
            fd = -1;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        fpos += n;
        size_t off = 0;
        while (off < (size_t)n && !(xEventGroupGetBits(r->events) & EV_STOP)) {
            off += xStreamBufferSend(r->ring, buf + off, n - off, pdMS_TO_TICKS(100));
        }
    }
    if (fd >= 0) {
        close(fd);
    }
    heap_caps_free(buf);
    xEventGroupSetBits(r->events, EV_DONE | EV_EXITED);
    vTaskDeleteWithCaps(nullptr);
}

// Playback read stats (cache_take_read_stats): lowest ring fill seen before
// a read, and the longest a read waited for data.
size_t s_ring_min = SIZE_MAX;
int64_t s_wait_max_us;

size_t io_read(void *ctx, void *out, size_t len)
{
    auto *r = static_cast<Reader *>(ctx);
    size_t got = 0;
    if (r->playing) {
        size_t fill = xStreamBufferBytesAvailable(r->ring);
        if (fill < s_ring_min && !(xEventGroupGetBits(r->events) & EV_DONE)) {
            s_ring_min = fill;
        }
    }
    int64_t t0 = esp_timer_get_time();
    while (got < len) {
        bool done = xEventGroupGetBits(r->events) & EV_DONE;
        size_t n = xStreamBufferReceive(r->ring, static_cast<uint8_t *>(out) + got, len - got,
                                        done ? 0 : pdMS_TO_TICKS(100));
        got += n;
        if (n == 0 && done) {
            break;
        }
    }
    r->pos += (int64_t)got;
    int64_t waited = esp_timer_get_time() - t0;
    if (r->playing && waited > s_wait_max_us) {
        s_wait_max_us = waited;
    }
    if (r->playing) {
        Lock lock;
        r->e->reader_pos = r->pos;
    }
    return got;
}

int io_seek(void *ctx, int64_t offset, int origin)
{
    auto *r = static_cast<Reader *>(ctx);
    int64_t target = origin == 0 ? offset : origin == 1 ? r->pos + offset : -1;
    if (target < r->pos) {
        return -1; // forward only, as with HTTP
    }
    uint8_t tmp[512];
    while (r->pos < target) {
        size_t want = (size_t)std::min<int64_t>(sizeof(tmp), target - r->pos);
        if (io_read(ctx, tmp, want) != want) {
            return -1;
        }
    }
    return 0;
}

int io_tell(void *ctx, int64_t *pos)
{
    *pos = static_cast<Reader *>(ctx)->pos;
    return 0;
}

void io_close(void *ctx)
{
    auto *r = static_cast<Reader *>(ctx);
    xEventGroupSetBits(r->events, EV_STOP);
    while (!(xEventGroupWaitBits(r->events, EV_EXITED, pdFALSE, pdTRUE, pdMS_TO_TICKS(50)) &
             EV_EXITED)) {
        xStreamBufferReset(r->ring);
    }
    {
        Lock lock;
        if (r->playing) {
            r->e->reader_pos = -1;
        }
        r->e->readers--;
    }
    vStreamBufferDelete(r->ring);
    vEventGroupDelete(r->events);
    heap_caps_free(r->storage);
    delete r;
}

const audio_io_t READER_IO = {io_read, io_seek, io_tell, io_close};

void kick()
{
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

} // namespace

void cache_set_water(int high_pct, int low_pct, int reserve_mb)
{
    HIGH_WATER_PCT = high_pct;
    LOW_WATER_PCT = low_pct;
    RESERVE_BYTES = (uint64_t)reserve_mb << 20;
}

int cache_remove(const char *name)
{
    if (strchr(name, '/') || name[0] == '.' || name[0] == 0) {
        return -1;
    }
    struct stat st;
    if (stat((std::string(CACHE_DIR) + "/" + name).c_str(), &st) != 0) {
        return -1;
    }
    return remove_unless_busy(name) ? 0 : 1;
}

void cache_housekeep_now()
{
    s_housekeep_now = true;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

void cache_print_water(void (*print)(const char *fmt, ...))
{
    uint64_t total, free_bytes;
    card_space(&total, &free_bytes);
    print("evict above %d%%, down to %d%%; keep %llu MB free; in use %llu of %llu MB (%d%%)\n",
          HIGH_WATER_PCT, LOW_WATER_PCT, (unsigned long long)(RESERVE_BYTES >> 20),
          (unsigned long long)((total - free_bytes) >> 20), (unsigned long long)(total >> 20),
          total ? (int)((total - free_bytes) * 100 / total) : 0);
}

void cache_take_read_stats(int *ring_min_kb, int *wait_max_ms)
{
    *ring_min_kb = s_ring_min == SIZE_MAX ? -1 : (int)(s_ring_min / 1024);
    *wait_max_ms = (int)(s_wait_max_us / 1000);
    s_ring_min = SIZE_MAX;
    s_wait_max_us = 0;
}

std::string cache_key(const char *url)
{
    std::string u = url;
    std::string ext = "bin";
    std::string path = u.substr(0, u.find('?'));
    size_t dot = path.find_last_of('.');
    if (dot != std::string::npos && path.size() - dot <= 5) {
        ext = path.substr(dot + 1);
    }
    char key[48];
    size_t p;
    if ((p = u.find("/library/parts/")) != std::string::npos) {
        snprintf(key, sizeof(key), "p%lu.%s", strtoul(u.c_str() + p + 15, nullptr, 10), ext.c_str());
    } else if (is_transcode(u) && (p = u.find("metadata%2F")) != std::string::npos) {
        snprintf(key, sizeof(key), "t%lu.%s", strtoul(u.c_str() + p + 11, nullptr, 10), ext.c_str());
    } else {
        snprintf(key, sizeof(key), "h%016llx.%s", (unsigned long long)fnv64(url), ext.c_str());
    }
    return key;
}

bool cache_init()
{
    if (s_ready) {
        return true;
    }
    if (!storage_mounted()) {
        ESP_LOGW(TAG, "no SD card: tracks stream over HTTP without caching");
        return false;
    }
    mkdir(DIR_PATH, 0755);
    mkdir(CACHE_DIR, 0755);
    struct stat st;
    if (stat(CACHE_DIR, &st) != 0) {
        ESP_LOGE(TAG, "cannot create %s", CACHE_DIR);
        return false;
    }
    // cache_init can run late (the card mounted on a background retry), when
    // internal RAM is short: without this buffer there is no cache.
    if (!s_wbuf) {
        s_wbuf = static_cast<uint8_t *>(heap_caps_malloc(WRITE_CHUNK, MALLOC_CAP_DMA));
    }
    if (!s_wbuf) {
        ESP_LOGE(TAG, "no internal RAM for the write buffer: no cache");
        return false;
    }
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    if (psram_task(download_task, "cache_dl", 6 * 1024, nullptr, 4, &s_task, 0) !=
        pdPASS) {
        return false;
    }
    s_ready = true;
    uint64_t total = 0, free_bytes = 0;
    esp_vfs_fat_info(STORAGE_ROOT, &total, &free_bytes);
    ESP_LOGI(TAG, "track cache ready: %llu MB free of %llu MB", (unsigned long long)(free_bytes >> 20),
             (unsigned long long)(total >> 20));
    return true;
}

bool cache_ready()
{
    return s_ready;
}

void cache_want(const std::vector<std::string> &urls, int from)
{
    if (!s_ready) {
        return;
    }
    Lock lock;
    for (Entry *q : s_queue) {
        q->prefill = false;
    }
    s_queue.clear(); // the album being played replaces any prefill
    s_album_keys.clear();
    size_t n = urls.size();
    size_t count = n < (size_t)CACHE_WANT_MAX ? n : (size_t)CACHE_WANT_MAX;
    for (size_t i = 0; i < count; i++) {
        Entry *e = entry_for(urls[((size_t)from + i) % n].c_str());
        s_album_keys.push_back(e->key);
        e->fails = 0;
        e->prefill = false;
        if (!e->complete) {
            s_queue.push_back(e);
        }
    }
    if (s_downloading && (s_queue.empty() || s_queue.front() != s_downloading)) {
        s_preempt = true;
    }
    kick();
}

audio_file *cache_open(const char *url, bool urgent, int timeout_ms)
{
    if (!s_ready) {
        return nullptr;
    }
    Entry *e;
    {
        Lock lock;
        e = entry_for(url);
        e->readers++; // keeps prune() away until io_close
        if (!e->complete) {
            auto it = std::find(s_queue.begin(), s_queue.end(), e);
            e->prefill = false;
            if (urgent) {
                if (it != s_queue.end()) {
                    s_queue.erase(it);
                }
                s_queue.push_front(e);
                e->fails = 0;
                if (s_downloading && s_downloading != e) {
                    s_preempt = true;
                }
            } else if (it == s_queue.end()) {
                s_queue.push_back(e);
            }
        }
    }
    kick();

    // Wait for a head start.
    {
        Lock lock;
        if (urgent) {
            e->waiting++;
        }
    }
    struct Unwait {
        Entry *e;
        bool on;
        ~Unwait()
        {
            if (on) {
                Lock lock;
                e->waiting--;
            }
        }
    } unwait{e, urgent};
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;) {
        bool ready, failed;
        {
            Lock lock;
            ready = e->complete || e->have >= START_BYTES || (e->total > 0 && e->have >= e->total);
            failed = !e->complete && e->fails >= MAX_FAILS;
        }
        if (ready) {
            break;
        }
        if (failed || esp_timer_get_time() > deadline) {
            ESP_LOGE(TAG, "%s: %s", e->key.c_str(), failed ? "download failed" : "timed out");
            Lock lock;
            e->readers--;
            return nullptr;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (e->complete) {
        if (clock_valid()) {
            utime(final_path(e).c_str(), nullptr); // last used, for eviction
        }
    }

    auto *r = new Reader();
    r->e = e;
    r->playing = urgent;
    r->storage = static_cast<uint8_t *>(
        heap_caps_malloc(RING_BYTES + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    r->events = xEventGroupCreate();
    if (!r->storage || !r->events) {
        heap_caps_free(r->storage);
        if (r->events) {
            vEventGroupDelete(r->events);
        }
        delete r;
        Lock lock;
        e->readers--;
        return nullptr;
    }
    r->ring = xStreamBufferCreateStatic(RING_BYTES, 1, r->storage, &r->ring_struct);
    if (psram_task(reader_task, "cache_rd", 4 * 1024, r, 5, nullptr, 0) != pdPASS) {
        xEventGroupSetBits(r->events, EV_EXITED);
        io_close(r);
        return nullptr;
    }
    return audio_file_open_io(&READER_IO, r, e->key.c_str());
}

bool cache_has_head_start(const char *url)
{
    if (!s_ready) {
        return true;
    }
    Lock lock;
    Entry *e = entry_for(url);
    return e->complete || e->have >= START_BYTES || (e->total > 0 && e->have >= e->total);
}

bool cache_streaming()
{
    return s_streaming;
}

void cache_set_streaming(bool streaming)
{
    s_streaming = streaming;
    if (!streaming) {
        kick(); // prefill may go on
    }
}

int cache_prefill(const std::vector<std::string> &urls)
{
    if (!s_ready) {
        return 0;
    }
    int queued = 0;
    {
        Lock lock;
        for (const auto &u : urls) {
            Entry *e = entry_for(u.c_str());
            if (e->complete || std::find(s_queue.begin(), s_queue.end(), e) != s_queue.end()) {
                continue;
            }
            e->prefill = true;
            e->fails = 0;
            s_queue.push_back(e);
            queued++;
        }
    }
    kick();
    return queued;
}

bool cache_idle()
{
    if (!s_ready) {
        return true;
    }
    Lock lock;
    bool pending = std::any_of(s_queue.begin(), s_queue.end(), [](const Entry *e) {
        return !e->complete && e->fails < MAX_FAILS;
    });
    return !pending && !s_downloading;
}

bool cache_room_for_prefill()
{
    uint64_t total, free_bytes;
    return s_ready && card_space(&total, &free_bytes) &&
           free_bytes > total / 100 * (100 - LOW_WATER_PCT);
}

void cache_print(void (*print)(const char *fmt, ...))
{
    if (!s_ready) {
        print("no cache (no SD card)\n");
        return;
    }
    Lock lock;
    for (const Entry *e : s_entries) {
        print("  %-16s %7lld / %7lld KB %s%s\n", e->key.c_str(), (long long)(e->have / 1024),
              (long long)(e->total / 1024), e->complete ? "cached" : "partial",
              e == s_downloading ? " (downloading)" : "");
    }
    uint64_t total = 0, free_bytes = 0;
    esp_vfs_fat_info(STORAGE_ROOT, &total, &free_bytes);
    print("card: %llu MB free of %llu MB\n", (unsigned long long)(free_bytes >> 20),
          (unsigned long long)(total >> 20));
}
