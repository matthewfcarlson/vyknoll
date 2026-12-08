#include "art.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "psram_task.h"
#include "esp32s3/rom/tjpgd.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "plex.h"
#include "sdkconfig.h"
#include "storage.h"
#include "ui.h"

static const char *TAG = "art";

namespace {

constexpr const char *ART_DIR = STORAGE_ROOT "/vyknoll/art";

SemaphoreHandle_t s_lock;
std::string s_wanted;  // thumb the UI should show
bool s_task_running;

// Largest file accepted: a 192 px JPEG is about 20 KB, a 56 px one 3 KB.
size_t max_jpeg(int size)
{
    return size > 64 ? 256 * 1024 : 64 * 1024;
}

// Cache file name, with the pixel size and "j" (fetched with format=jpeg:
// files from before that may be PNGs, which TJpgDec cannot read).
// "/library/metadata/82189/thumb/1794182727" -> "a82189_1794182727_192j.jpg"
// "/playlists/1234/composite/1700000000"     -> "p1234_1700000000_56j.jpg"
std::string file_name(const std::string &thumb, int size)
{
    unsigned long key = 0, ver = 0;
    char kind = 'a';
    if (sscanf(thumb.c_str(), "/library/metadata/%lu/thumb/%lu", &key, &ver) != 2) {
        kind = 'p';
        if (sscanf(thumb.c_str(), "/playlists/%lu/composite/%lu", &key, &ver) != 2) {
            kind = 'h'; // anything else: a hash of the path
            uint32_t h = 2166136261u;
            for (unsigned char c : thumb) {
                h = (h ^ c) * 16777619u;
            }
            key = h;
            ver = 0;
        }
    }
    char name[64];
    snprintf(name, sizeof(name), "%c%lu_%lu_%dj.jpg", kind, key, ver, size);
    return name;
}

// Reads a whole file into a PSRAM buffer.
uint8_t *load_file(const std::string &path, size_t max, size_t *len)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        return nullptr;
    }
    uint8_t *buf = static_cast<uint8_t *>(heap_caps_malloc(max, MALLOC_CAP_SPIRAM));
    size_t n = buf ? fread(buf, 1, max, f) : 0;
    fclose(f);
    if (n == 0 || n == max) {
        heap_caps_free(buf);
        return nullptr;
    }
    *len = n;
    return buf;
}

// format=jpeg: without it the transcoder answers a PNG cover with a PNG
// (still labelled image/jpeg). With it, every album and playlist cover
// tried came back as baseline JPEG, 8 bit, YCbCr 4:4:4.
uint8_t *fetch(const std::string &thumb, int size, size_t *len)
{
    if (!plex_configured() || plex_offline()) {
        return nullptr;
    }
    std::string enc;
    for (char c : thumb) {
        if (c == '/') {
            enc += "%2F";
        } else {
            enc += c;
        }
    }
    char q[112];
    snprintf(q, sizeof(q),
             "/photo/:/transcode?width=%d&height=%d&minSize=1&upscale=1&format=jpeg&url=", size,
             size);
    std::string url = std::string(CONFIG_VYKNOLL_PLEX_URL) + q + enc;
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 8000;
    cfg.buffer_size_tx = 1024;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return nullptr;
    }
    plex_add_headers(client, url.c_str());
    size_t max = max_jpeg(size);
    uint8_t *buf = static_cast<uint8_t *>(heap_caps_malloc(max, MALLOC_CAP_SPIRAM));
    size_t n = 0;
    if (buf && esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) == 200) {
            int r;
            while (n < max &&
                   (r = esp_http_client_read(client, reinterpret_cast<char *>(buf + n),
                                             max - n)) > 0) {
                n += (size_t)r;
            }
        } else {
            ESP_LOGW(TAG, "HTTP %d for %s", esp_http_client_get_status_code(client), thumb.c_str());
        }
    }
    esp_http_client_cleanup(client);
    if (n == 0 || n == max) {
        heap_caps_free(buf);
        return nullptr;
    }
    *len = n;
    return buf;
}

struct Decode {
    const uint8_t *in;
    size_t len, pos;
    uint16_t *out;
    int size;   // output is size x size
    int ox, oy; // top left of the output in the image (centred crop)
};

UINT jd_in(JDEC *jd, BYTE *buf, UINT n)
{
    auto *d = static_cast<Decode *>(jd->device);
    size_t left = d->len - d->pos;
    if (n > left) {
        n = (UINT)left;
    }
    if (buf) {
        memcpy(buf, d->in + d->pos, n);
    }
    d->pos += n;
    return n;
}

UINT jd_out(JDEC *jd, void *bitmap, JRECT *r)
{
    auto *d = static_cast<Decode *>(jd->device);
    const uint8_t *px = static_cast<const uint8_t *>(bitmap); // RGB888
    for (int y = r->top; y <= r->bottom; y++) {
        for (int x = r->left; x <= r->right; x++, px += 3) {
            int ox = x - d->ox, oy = y - d->oy;
            if (ox >= 0 && oy >= 0 && ox < d->size && oy < d->size) {
                d->out[oy * d->size + ox] =
                    (uint16_t)(((px[0] & 0xF8) << 8) | ((px[1] & 0xFC) << 3) | (px[2] >> 3));
            }
        }
    }
    return 1;
}

// JPEG -> RGB565, size x size in PSRAM (the middle of a non-square image:
// minSize=1 fills the square, so one side may be longer). nullptr on failure.
uint16_t *decode(const uint8_t *jpeg, size_t len, int size)
{
    constexpr size_t WORK = 3100;
    void *work = heap_caps_malloc(WORK, MALLOC_CAP_SPIRAM);
    JDEC jd;
    Decode d = {jpeg, len, 0, nullptr, size, 0, 0};
    uint16_t *out = nullptr;
    JRESULT rc = work ? jd_prepare(&jd, jd_in, work, WORK, &d) : JDR_MEM1;
    if (rc == JDR_OK) {
        d.ox = jd.width > size ? (jd.width - size) / 2 : 0;
        d.oy = jd.height > size ? (jd.height - size) / 2 : 0;
        out = static_cast<uint16_t *>(heap_caps_calloc((size_t)size * size, 2, MALLOC_CAP_SPIRAM));
        d.out = out;
        rc = out ? jd_decomp(&jd, jd_out, 0) : JDR_MEM1;
    }
    heap_caps_free(work);
    if (rc != JDR_OK) {
        ESP_LOGW(TAG, "JPEG decode failed (%d)", (int)rc);
        heap_caps_free(out);
        return nullptr;
    }
    return out;
}

void art_task(void *)
{
    for (;;) {
        std::string thumb;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        thumb = s_wanted;
        xSemaphoreGive(s_lock);

        uint16_t *pixels = thumb.empty() ? nullptr : art_load(thumb.c_str(), ART_SIZE);

        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool current = thumb == s_wanted;
        if (current) {
            s_task_running = false;
        }
        xSemaphoreGive(s_lock);
        if (current) {
            ui_set_art(pixels, ART_SIZE, ART_SIZE); // takes ownership; nullptr clears
            break;
        }
        heap_caps_free(pixels); // superseded while we worked: go again
    }
    vTaskDeleteWithCaps(nullptr);
}

} // namespace

uint16_t *art_load(const char *thumb, int size)
{
    std::string path = std::string(ART_DIR) + "/" + file_name(thumb, size);
    size_t len = 0;
    uint8_t *jpeg = storage_mounted() ? load_file(path, max_jpeg(size), &len) : nullptr;
    if (jpeg) {
        uint16_t *pixels = decode(jpeg, len, size);
        heap_caps_free(jpeg);
        if (pixels) {
            return pixels;
        }
        unlink(path.c_str()); // damaged: fetch it again
    }
    jpeg = fetch(thumb, size, &len);
    if (!jpeg) {
        return nullptr;
    }
    uint16_t *pixels = decode(jpeg, len, size);
    if (pixels && storage_mounted()) { // only a file that decodes is kept
        mkdir(STORAGE_ROOT "/vyknoll", 0755);
        mkdir(ART_DIR, 0755);
        std::string tmp = path + ".part";
        FILE *f = fopen(tmp.c_str(), "wb");
        bool ok = f && fwrite(jpeg, 1, len, f) == len;
        if (f) {
            fclose(f);
        }
        if (ok && rename(tmp.c_str(), path.c_str()) == 0) {
            ESP_LOGI(TAG, "cached %s (%u bytes)", file_name(thumb, size).c_str(), (unsigned)len);
        } else {
            unlink(tmp.c_str());
        }
    }
    heap_caps_free(jpeg);
    return pixels;
}

void art_request(const char *thumb)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_wanted == thumb) {
        xSemaphoreGive(s_lock);
        return;
    }
    s_wanted = thumb;
    bool start = !s_task_running;
    s_task_running = true;
    xSemaphoreGive(s_lock);
    if (start && psram_task(art_task, "art", 6 * 1024, nullptr, 2, nullptr, 0) != pdPASS) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_task_running = false;
        xSemaphoreGive(s_lock);
    }
}
