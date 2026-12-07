#include "plex.h"

#include <algorithm>
#include <cstring>
#include <strings.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "sdkconfig.h"

static const char *TAG = "plex";

namespace {

constexpr const char *REF_PREFIX = "plex:";

// cJSON allocates a small block per value: a library listing would take
// tens of KB of internal RAM. Keep it in PSRAM.
void *json_malloc(size_t n)
{
    return heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
}

void json_hooks()
{
    static bool done;
    if (!done) {
        cJSON_Hooks hooks = {json_malloc, heap_caps_free};
        cJSON_InitHooks(&hooks);
        done = true;
    }
}

// GET a Plex API path as JSON. Returns the parsed document or nullptr.
cJSON *get_json(const std::string &path)
{
    if (!plex_configured()) {
        return nullptr;
    }
    json_hooks();
    std::string url = std::string(CONFIG_VYKNOLL_PLEX_URL) + path;
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 8000;
    cfg.buffer_size_tx = 2048; // long Plex URLs and headers
    cfg.buffer_size = 4096;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return nullptr;
    }
    plex_add_headers(client, url.c_str());
    esp_http_client_set_header(client, "Accept", "application/json");
    std::string body;
    cJSON *doc = nullptr;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        if (status == 200) {
            char buf[1024];
            int n;
            while ((n = esp_http_client_read(client, buf, sizeof(buf))) > 0) {
                body.append(buf, (size_t)n);
            }
            doc = cJSON_ParseWithLength(body.data(), body.size());
            if (!doc) {
                ESP_LOGE(TAG, "%s: bad JSON (%u bytes)", path.c_str(), (unsigned)body.size());
            }
        } else {
            ESP_LOGE(TAG, "%s: HTTP %d%s", path.c_str(), status,
                     status == 401 ? " (token rejected)" : "");
        }
    } else {
        ESP_LOGE(TAG, "%s: cannot connect to the Plex server", path.c_str());
    }
    esp_http_client_cleanup(client);
    return doc;
}

const char *str(const cJSON *obj, const char *name)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, name);
    return cJSON_IsString(v) ? v->valuestring : "";
}

int num(const cJSON *obj, const char *name)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, name);
    return cJSON_IsNumber(v) ? v->valueint : 0;
}

const cJSON *items(const cJSON *doc, const char *name)
{
    const cJSON *mc = cJSON_GetObjectItemCaseSensitive(doc, "MediaContainer");
    return mc ? cJSON_GetObjectItemCaseSensitive(mc, name) : nullptr;
}

// The music library: the "artist" section titled "Music", else the first.
std::string music_section()
{
    static std::string cached;
    if (!cached.empty()) {
        return cached;
    }
    cJSON *doc = get_json("/library/sections");
    if (!doc) {
        return "";
    }
    const cJSON *d;
    std::string first;
    cJSON_ArrayForEach(d, items(doc, "Directory"))
    {
        if (strcmp(str(d, "type"), "artist") != 0) {
            continue;
        }
        if (first.empty()) {
            first = str(d, "key");
        }
        if (strcasecmp(str(d, "title"), "Music") == 0) {
            cached = str(d, "key");
        }
    }
    if (cached.empty()) {
        cached = first;
    }
    cJSON_Delete(doc);
    return cached;
}

} // namespace

bool plex_configured()
{
    return CONFIG_VYKNOLL_PLEX_URL[0] && CONFIG_VYKNOLL_PLEX_TOKEN[0];
}

bool is_plex_ref(const char *ref)
{
    return strncmp(ref, REF_PREFIX, strlen(REF_PREFIX)) == 0;
}

std::string plex_ref(const std::string &key)
{
    return REF_PREFIX + key;
}

bool plex_owns_url(const char *url)
{
    size_t n = strlen(CONFIG_VYKNOLL_PLEX_URL);
    return n > 0 && strncmp(url, CONFIG_VYKNOLL_PLEX_URL, n) == 0;
}

const char *plex_token()
{
    return CONFIG_VYKNOLL_PLEX_TOKEN;
}

void plex_add_headers(esp_http_client_handle_t client, const char *url)
{
    esp_http_client_set_header(client, "X-Plex-Token", CONFIG_VYKNOLL_PLEX_TOKEN);
    // The transcoder answers 400 without a client identity and an MP3
    // transcode target, but file downloads answer 503 *with* them: send
    // them on transcoder requests only.
    if (!strstr(url, "/transcode/")) {
        return;
    }
    esp_http_client_set_header(client, "X-Plex-Client-Identifier", "vyknoll");
    esp_http_client_set_header(client, "X-Plex-Product", "Vyknoll");
    esp_http_client_set_header(client, "X-Plex-Platform", "Generic");
    esp_http_client_set_header(client, "X-Plex-Version", "1.0");
    esp_http_client_set_header(
        client, "X-Plex-Client-Profile-Extra",
        "add-transcode-target(type=musicProfile&context=streaming&protocol=http"
        "&container=mp3&audioCodec=mp3)");
}

void plex_before_open(const char *url)
{
    // A transcode is only reliably accepted after a decision request with
    // the same parameters and session (what Plex's own clients do).
    static const char START[] = "/music/:/transcode/universal/start.mp3?";
    const char *p = plex_owns_url(url) ? strstr(url, START) : nullptr;
    if (!p) {
        return;
    }
    std::string dec = std::string(url, p - url) + "/music/:/transcode/universal/decision?" +
                      (p + sizeof(START) - 1);
    esp_http_client_config_t cfg = {};
    cfg.url = dec.c_str();
    cfg.timeout_ms = 8000;
    cfg.buffer_size_tx = 2048; // long Plex URLs and headers
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return;
    }
    plex_add_headers(client, dec.c_str());
    if (esp_http_client_perform(client) != ESP_OK || esp_http_client_get_status_code(client) != 200) {
        ESP_LOGW(TAG, "transcode decision: HTTP %d", esp_http_client_get_status_code(client));
    }
    esp_http_client_cleanup(client);
}

std::vector<PlexAlbum> plex_recent_albums(int count)
{
    std::vector<PlexAlbum> out;
    std::string section = music_section();
    if (section.empty()) {
        return out;
    }
    char path[160];
    snprintf(path, sizeof(path),
             "/library/sections/%s/all?type=9&sort=addedAt:desc"
             "&X-Plex-Container-Start=0&X-Plex-Container-Size=%d",
             section.c_str(), count);
    cJSON *doc = get_json(path);
    if (!doc) {
        return out;
    }
    const cJSON *m;
    cJSON_ArrayForEach(m, items(doc, "Metadata"))
    {
        out.push_back({str(m, "ratingKey"), str(m, "title"), str(m, "parentTitle")});
    }
    cJSON_Delete(doc);
    return out;
}

std::vector<std::string> plex_album_tracks(const char *ref_or_key, std::vector<TrackInfo> *info)
{
    std::vector<std::string> out;
    const char *key = is_plex_ref(ref_or_key) ? ref_or_key + strlen(REF_PREFIX) : ref_or_key;
    cJSON *doc = get_json(std::string("/library/metadata/") + key + "/children");
    if (!doc) {
        return out;
    }
    struct Track {
        int disc, index;
        std::string url;
        TrackInfo info;
    };
    std::vector<Track> tracks;
    const cJSON *t;
    cJSON_ArrayForEach(t, items(doc, "Metadata"))
    {
        const cJSON *media = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(t, "Media"), 0);
        const cJSON *part =
            media ? cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(media, "Part"), 0) : nullptr;
        const char *pkey = part ? str(part, "key") : "";
        if (!pkey[0]) {
            continue;
        }
        // MP3, FLAC and WAV are fetched as they are. Anything else (AAC,
        // ALAC, Opus, WMA: about 4% of the library) is converted to MP3 by
        // Plex's transcoder, which streams it at once (no Range support).
        const char *container = str(media, "container");
        std::string url = std::string(CONFIG_VYKNOLL_PLEX_URL);
        if (strcmp(container, "mp3") == 0 || strcmp(container, "flac") == 0 ||
            strcmp(container, "wav") == 0) {
            url += pkey;
        } else {
            char q[220];
            snprintf(q, sizeof(q),
                     "/music/:/transcode/universal/start.mp3?path=%%2Flibrary%%2Fmetadata%%2F%s"
                     "&mediaIndex=0&partIndex=0&protocol=http&directPlay=0&directStream=0"
                     "&musicBitrate=320&session=vyknoll-%08lx",
                     str(t, "ratingKey"), (unsigned long)esp_random());
            url += q;
            ESP_LOGI(TAG, "track %s is %s: converting to MP3", str(t, "ratingKey"), container);
        }
        const char *artist = str(t, "originalTitle"); // track artist, if not the album's
        tracks.push_back({num(t, "parentIndex"), num(t, "index"), url,
                          {str(t, "title"), artist[0] ? artist : str(t, "grandparentTitle"),
                           str(t, "parentTitle"), str(t, "parentThumb")}});
    }
    cJSON_Delete(doc);
    std::stable_sort(tracks.begin(), tracks.end(), [](const Track &a, const Track &b) {
        return a.disc != b.disc ? a.disc < b.disc : a.index < b.index;
    });
    for (auto &tr : tracks) {
        out.push_back(std::move(tr.url));
        if (info) {
            info->push_back(std::move(tr.info));
        }
    }
    ESP_LOGI(TAG, "album %s: %u tracks", key, (unsigned)out.size());
    return out;
}
