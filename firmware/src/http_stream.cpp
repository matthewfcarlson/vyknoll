#include "http_stream.h"
#include "psram_task.h"
#include "plex.h"

#include <algorithm>
#include <cstring>
#include <strings.h>

#include "audio_file.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

static const char *TAG = "http";

bool is_http_url(const char *path)
{
    return strncasecmp(path, "http://", 7) == 0 || strncasecmp(path, "https://", 8) == 0;
}

namespace {

// About 15 s of 128 kbps MP3, 1.5 s of CD-quality FLAC.
constexpr size_t PREFETCH_BYTES = 256 * 1024;

constexpr EventBits_t EV_DONE = BIT0;   // download finished (EOF or error)
constexpr EventBits_t EV_STOP = BIT1;   // reader closed: stop downloading
constexpr EventBits_t EV_EXITED = BIT2; // download task gone

struct Stream {
    std::string url;
    StreamBufferHandle_t buf;
    StaticStreamBuffer_t buf_struct;
    uint8_t *storage;
    EventGroupHandle_t events;
    int64_t pos;
    bool error;
};

// Opens url from byte `from` (a Range request when from > 0). Returns the
// client, or nullptr. *total is set from the first response's length.
esp_http_client_handle_t open_at(const Stream *s, int64_t from, int64_t *total)
{
    esp_http_client_config_t cfg = {};
    cfg.url = s->url.c_str();
    cfg.timeout_ms = 10000;
    cfg.buffer_size_tx = 2048; // long Plex URLs and headers
    cfg.buffer_size = 4096;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return nullptr;
    }
    if (plex_owns_url(s->url.c_str())) {
        plex_add_headers(client, s->url.c_str());
    }
    if (from > 0) {
        char range[48];
        snprintf(range, sizeof(range), "bytes=%lld-", (long long)from);
        esp_http_client_set_header(client, "Range", range);
    }
    if (esp_http_client_open(client, 0) != ESP_OK) {
        ESP_LOGE(TAG, "%s: connect failed", s->url.c_str());
        esp_http_client_cleanup(client);
        return nullptr;
    }
    int64_t len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != (from > 0 ? 206 : 200)) {
        ESP_LOGE(TAG, "%s: HTTP %d%s", s->url.c_str(), status,
                 from > 0 ? " to a Range request (server cannot resume)" : "");
        esp_http_client_cleanup(client);
        return nullptr;
    }
    if (from == 0) {
        *total = len > 0 ? len : -1;
    }
    return client;
}

void download_task(void *arg)
{
    Stream *s = static_cast<Stream *>(arg);
    static constexpr size_t CHUNK = 4096;
    static constexpr int MAX_RESUMES = 5;
    uint8_t *chunk = static_cast<uint8_t *>(malloc(CHUNK));
    int64_t total = -1;
    int64_t received = 0;
    int resumes = 0;
    if (chunk) {
        plex_before_open(s->url.c_str());
    }
    esp_http_client_handle_t client = chunk ? open_at(s, 0, &total) : nullptr;
    bool ok = client != nullptr;
    while (ok && !(xEventGroupGetBits(s->events) & EV_STOP)) {
        int n = esp_http_client_read(client, reinterpret_cast<char *>(chunk), CHUNK);
        if (n > 0) {
            received += n;
            size_t off = 0;
            while (off < (size_t)n && !(xEventGroupGetBits(s->events) & EV_STOP)) {
                off += xStreamBufferSend(s->buf, chunk + off, n - off, pdMS_TO_TICKS(100));
            }
            continue;
        }
        if (n == 0 && (total < 0 || received >= total)) {
            break; // complete
        }
        // The server dropped the connection mid-file (Plex does, now and
        // then, while the buffer is full and we read at playback speed):
        // continue where it stopped.
        esp_http_client_cleanup(client);
        client = nullptr;
        if (total < 0 || ++resumes > MAX_RESUMES) {
            ESP_LOGE(TAG, "%s: read error at %lld bytes", s->url.c_str(), (long long)received);
            ok = false;
            break;
        }
        ESP_LOGW(TAG, "connection dropped at %lld of %lld bytes, resuming", (long long)received,
                 (long long)total);
        vTaskDelay(pdMS_TO_TICKS(200 * resumes));
        client = open_at(s, received, &total);
        ok = client != nullptr;
    }
    free(chunk);
    if (!ok) {
        s->error = true;
    }
    if (client) {
        esp_http_client_cleanup(client);
    }
    xEventGroupSetBits(s->events, EV_DONE | EV_EXITED);
    vTaskDeleteWithCaps(nullptr);
}

size_t io_read(void *ctx, void *out, size_t len)
{
    Stream *s = static_cast<Stream *>(ctx);
    size_t got = 0;
    while (got < len) {
        // Once the download has finished, never wait: decoders keep asking
        // for more near the end, and each wait would stall playback.
        bool done = xEventGroupGetBits(s->events) & EV_DONE;
        size_t n = xStreamBufferReceive(s->buf, static_cast<uint8_t *>(out) + got, len - got,
                                        done ? 0 : pdMS_TO_TICKS(100));
        got += n;
        if (n == 0 && done) {
            break;
        }
    }
    s->pos += (int64_t)got;
    return got;
}

int io_seek(void *ctx, int64_t offset, int origin)
{
    Stream *s = static_cast<Stream *>(ctx);
    int64_t target = origin == 0 ? offset : origin == 1 ? s->pos + offset : -1;
    if (target < s->pos) {
        return -1; // forward only
    }
    uint8_t tmp[512];
    while (s->pos < target) {
        size_t want = std::min<int64_t>(sizeof(tmp), target - s->pos);
        if (io_read(ctx, tmp, want) != want) {
            return -1;
        }
    }
    return 0;
}

int io_tell(void *ctx, int64_t *pos)
{
    *pos = static_cast<Stream *>(ctx)->pos;
    return 0;
}

void io_close(void *ctx)
{
    Stream *s = static_cast<Stream *>(ctx);
    xEventGroupSetBits(s->events, EV_STOP);
    // Unblock a sender waiting for space, then wait for the task to exit.
    while (!(xEventGroupWaitBits(s->events, EV_EXITED, pdFALSE, pdTRUE, pdMS_TO_TICKS(50)) &
             EV_EXITED)) {
        xStreamBufferReset(s->buf);
    }
    vStreamBufferDelete(s->buf);
    vEventGroupDelete(s->events);
    heap_caps_free(s->storage);
    delete s;
}

const audio_io_t HTTP_IO = {io_read, io_seek, io_tell, io_close};

// Fetches a whole (small) resource as text.
bool http_get_text(const char *url, std::string &out)
{
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.timeout_ms = 10000;
    cfg.buffer_size_tx = 2048; // long Plex URLs and headers
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client && plex_owns_url(url)) {
        plex_add_headers(client, url);
    }
    if (!client || esp_http_client_open(client, 0) != ESP_OK) {
        if (client) {
            esp_http_client_cleanup(client);
        }
        return false;
    }
    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    char buf[1024];
    int n;
    while (status == 200 && (n = esp_http_client_read(client, buf, sizeof(buf))) > 0 &&
           out.size() < 256 * 1024) {
        out.append(buf, n);
    }
    esp_http_client_cleanup(client);
    if (status != 200) {
        ESP_LOGE(TAG, "%s: HTTP %d", url, status);
    }
    return status == 200;
}

std::string resolve(const std::string &base, const std::string &ref)
{
    if (is_http_url(ref.c_str())) {
        return ref;
    }
    size_t scheme = base.find("://");
    size_t host_end = base.find('/', scheme == std::string::npos ? 0 : scheme + 3);
    if (!ref.empty() && ref[0] == '/') {
        return base.substr(0, host_end) + ref;
    }
    size_t slash = base.find_last_of('/');
    return base.substr(0, slash + 1) + ref;
}

// Percent-encodes characters that are not safe in a URL path (for
// playlist entries, which are usually plain file names).
std::string encode_path(const std::string &s)
{
    static const char *HEX = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || strchr("-._~/!$&'()*+,;=:@%", c)) {
            out += (char)c;
        } else {
            out += '%';
            out += HEX[c >> 4];
            out += HEX[c & 15];
        }
    }
    return out;
}

} // namespace

audio_file *http_audio_open(const char *url)
{
    auto *s = new Stream();
    s->url = url;
    s->storage = static_cast<uint8_t *>(
        heap_caps_malloc(PREFETCH_BYTES + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s->events = xEventGroupCreate();
    if (!s->storage || !s->events) {
        heap_caps_free(s->storage);
        if (s->events) {
            vEventGroupDelete(s->events);
        }
        delete s;
        return nullptr;
    }
    s->buf = xStreamBufferCreateStatic(PREFETCH_BYTES, 1, s->storage, &s->buf_struct);
    if (psram_task(download_task, "http_dl", 6 * 1024, s, 5, nullptr, 0) != pdPASS) {
        xEventGroupSetBits(s->events, EV_EXITED);
        io_close(s);
        return nullptr;
    }
    // Strip any query string for the extension check.
    std::string name = url;
    size_t q = name.find('?');
    if (q != std::string::npos) {
        name.resize(q);
    }
    return audio_file_open_io(&HTTP_IO, s, name.c_str());
}

std::vector<std::string> http_list_tracks(const char *url)
{
    std::vector<std::string> tracks;
    std::string body;
    if (!http_get_text(url, body)) {
        return tracks;
    }
    std::string base = url;
    const char *ext = strrchr(url, '.');
    bool playlist = ext && (strcasecmp(ext, ".m3u") == 0 || strcasecmp(ext, ".m3u8") == 0);
    if (playlist) {
        size_t pos = 0;
        while (pos < body.size()) {
            size_t eol = body.find_first_of("\r\n", pos);
            if (eol == std::string::npos) {
                eol = body.size();
            }
            std::string line = body.substr(pos, eol - pos);
            pos = eol + 1;
            if (line.empty() || line[0] == '#') {
                continue;
            }
            std::string u = resolve(base, is_http_url(line.c_str()) ? line : encode_path(line));
            if (audio_file_is_supported(u.c_str())) {
                tracks.push_back(u);
            }
        }
        return tracks;
    }
    // Directory listing: collect href="..." targets with audio extensions.
    if (base.back() != '/') {
        base += '/';
    }
    size_t pos = 0;
    while ((pos = body.find("href=\"", pos)) != std::string::npos) {
        pos += 6;
        size_t end = body.find('"', pos);
        if (end == std::string::npos) {
            break;
        }
        std::string href = body.substr(pos, end - pos);
        pos = end;
        if (href.empty() || href[0] == '?' || href[0] == '#' || href.rfind("._", 0) == 0) {
            continue;
        }
        std::string u = resolve(base, href);
        if (audio_file_is_supported(u.c_str()) &&
            std::find(tracks.begin(), tracks.end(), u) == tracks.end()) {
            tracks.push_back(u);
        }
    }
    std::sort(tracks.begin(), tracks.end());
    return tracks;
}

std::string url_display_name(const std::string &url)
{
    size_t slash = url.find_last_of('/');
    std::string seg = url.substr(slash == std::string::npos ? 0 : slash + 1);
    std::string out;
    for (size_t i = 0; i < seg.size(); i++) {
        if (seg[i] == '%' && i + 2 < seg.size() && isxdigit((unsigned char)seg[i + 1]) &&
            isxdigit((unsigned char)seg[i + 2])) {
            out += (char)strtol(seg.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else {
            out += seg[i];
        }
    }
    return out;
}
