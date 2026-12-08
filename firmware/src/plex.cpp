#include "plex.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "sdkconfig.h"
#include "storage.h"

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

// Plex answers saved on the SD card, so albums whose tracks are cached
// still play (and the album list still shows) while the server is off.
constexpr const char *SAVE_DIR = STORAGE_ROOT "/vyknoll/plex";

void save_answer(const char *name, const std::string &body)
{
    if (!name || !storage_mounted()) {
        return;
    }
    mkdir(STORAGE_ROOT "/vyknoll", 0755);
    mkdir(SAVE_DIR, 0755);
    std::string path = std::string(SAVE_DIR) + "/" + name;
    std::string tmp = path + ".part";
    FILE *f = fopen(tmp.c_str(), "wb");
    bool ok = f && fwrite(body.data(), 1, body.size(), f) == body.size();
    if (f && fclose(f) != 0) {
        ok = false;
    }
    unlink(path.c_str()); // FAT's rename does not replace
    if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
    }
}

cJSON *load_answer(const char *name)
{
    if (!name || !storage_mounted()) {
        return nullptr;
    }
    std::string path = std::string(SAVE_DIR) + "/" + name;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        return nullptr;
    }
    std::string body;
    char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        body.append(buf, n);
    }
    fclose(f);
    cJSON *doc = cJSON_ParseWithLength(body.data(), body.size());
    if (doc) {
        ESP_LOGW(TAG, "server unavailable: using the saved %s", name);
    }
    return doc;
}

cJSON *get_json_live(const std::string &path, const char *save_as);

// GET a Plex API path as JSON. Returns the parsed document or nullptr.
// save_as: also keep the answer on the card under that name, and fall back
// to the saved copy when the server cannot be reached.
cJSON *get_json(const std::string &path, const char *save_as = nullptr)
{
    if (!plex_configured()) {
        return nullptr;
    }
    json_hooks();
    cJSON *doc = get_json_live(path, save_as);
    return doc ? doc : load_answer(save_as);
}

cJSON *get_json_live(const std::string &path, const char *save_as)
{
    if (plex_offline()) {
        ESP_LOGE(TAG, "%s: cannot connect to the Plex server (offline test)", path.c_str());
        return nullptr;
    }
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
            } else {
                save_answer(save_as, body);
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
    cJSON *doc = get_json("/library/sections", "sections.json");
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

static bool s_offline;

void plex_set_offline(bool offline)
{
    s_offline = offline;
}

bool plex_offline()
{
    return s_offline;
}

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
    // The target must match the start.<container> of the URL. Plex honours
    // the sample rate limit (24-bit stays 24-bit: bitDepth is ignored).
    esp_http_client_set_header(
        client, "X-Plex-Client-Profile-Extra",
        strstr(url, "/start.flac?") || strstr(url, "/decision?container=flac")
            ? "add-transcode-target(type=musicProfile&context=streaming&protocol=http"
              "&container=flac&audioCodec=flac)+add-limitation(scope=musicCodec&scopeName=flac"
              "&type=upperBound&name=audio.samplingRate&value=44100)"
            : "add-transcode-target(type=musicProfile&context=streaming&protocol=http"
              "&container=mp3&audioCodec=mp3)");
}

void plex_before_open(const char *url)
{
    // A transcode is only reliably accepted after a decision request with
    // the same parameters and session (what Plex's own clients do).
    static const char START[] = "/music/:/transcode/universal/start.";
    const char *p = plex_owns_url(url) && !plex_offline() ? strstr(url, START) : nullptr;
    const char *q = p ? strchr(p, '?') : nullptr;
    if (!q) {
        return;
    }
    // decision?container=<c>&... (the container also picks the headers).
    std::string container(p + sizeof(START) - 1, q);
    std::string dec = std::string(url, p - url) +
                      "/music/:/transcode/universal/decision?container=" + container + "&" + (q + 1);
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
    cJSON *doc = get_json(path, "recent.json");
    if (!doc) {
        return out;
    }
    const cJSON *m;
    cJSON_ArrayForEach(m, items(doc, "Metadata"))
    {
        out.push_back({str(m, "ratingKey"), str(m, "title"), str(m, "parentTitle"), str(m, "thumb")});
    }
    cJSON_Delete(doc);
    return out;
}

namespace {

struct Track {
    int disc, index;
    std::string url;
    TrackInfo info;
};

// The tracks of an album's children or a playlist's items.
void parse_tracks(const cJSON *doc, std::vector<Track> &tracks)
{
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
        // What goes on the card (CONFIG_VYKNOLL_CACHE_*): the file as it is,
        // or a conversion by Plex's transcoder, which streams it at once (no
        // Range support). AAC, ALAC, Opus and WMA (about 4% of the library)
        // are always converted to MP3: the board cannot decode them.
        const char *container = str(media, "container");
        bool decodable = strcmp(container, "mp3") == 0 || strcmp(container, "flac") == 0 ||
                         strcmp(container, "wav") == 0;
        // FLAC above CD rate: 16/44.1 FLAC cannot exceed PCM's 1411 kbps.
        bool hires = strcmp(container, "flac") == 0 && num(media, "bitrate") > 1411;
        const char *convert = nullptr; // "mp3" or "flac"
        if (!decodable) {
            convert = "mp3";
        }
#if CONFIG_VYKNOLL_CACHE_MP3
        if (strcmp(container, "mp3") != 0) {
            convert = "mp3";
        }
#elif CONFIG_VYKNOLL_CACHE_HIRES_TO_44K
        if (hires) {
            convert = "flac";
        }
#endif
        (void)hires;
        std::string url = std::string(CONFIG_VYKNOLL_PLEX_URL);
        if (!convert) {
            url += pkey;
        } else {
            char q[240];
            snprintf(q, sizeof(q),
                     "/music/:/transcode/universal/start.%s?path=%%2Flibrary%%2Fmetadata%%2F%s"
                     "&mediaIndex=0&partIndex=0&protocol=http&directPlay=0&directStream=0"
                     "%s&session=vyknoll-%08lx",
                     convert, str(t, "ratingKey"),
                     strcmp(convert, "mp3") == 0 ? "&musicBitrate=320" : "",
                     (unsigned long)esp_random());
            url += q;
            ESP_LOGI(TAG, "track %s is %s (%d kbps): converting to %s", str(t, "ratingKey"),
                     container, num(media, "bitrate"), convert);
        }
        const char *artist = str(t, "originalTitle"); // track artist, if not the album's
        tracks.push_back({num(t, "parentIndex"), num(t, "index"), url,
                          {str(t, "title"), artist[0] ? artist : str(t, "grandparentTitle"),
                           str(t, "parentTitle"), str(t, "parentThumb"),
                           (uint32_t)std::max(0, num(t, "duration"))}});
    }
}

void split(std::vector<Track> &tracks, std::vector<std::string> &out, std::vector<TrackInfo> *info)
{
    for (auto &tr : tracks) {
        out.push_back(std::move(tr.url));
        if (info) {
            info->push_back(std::move(tr.info));
        }
    }
}

constexpr const char *PLAYLIST = "playlist:";
constexpr int PLAYLIST_MAX = 100; // tracks taken from a playlist per play
constexpr int PLAYLIST_WINDOW = 20;

// A playlist's tracks: all of a small one; from a large one (up to 17k),
// PLAYLIST_MAX tracks in windows at random offsets (Plex ignores
// sort=random on playlist items). The caller shuffles.
bool playlist_tracks(const char *key, std::vector<Track> &tracks)
{
    char path[128];
    char save_as[40];
    bool numeric = key[0] && strspn(key, "0123456789") == strlen(key);
    snprintf(save_as, sizeof(save_as), "playlist_%.24s.json", key);
    snprintf(path, sizeof(path), "/playlists/%s/items?X-Plex-Container-Start=0&X-Plex-Container-Size=%d",
             key, PLAYLIST_MAX);
    cJSON *doc = get_json(path, numeric ? save_as : nullptr);
    if (!doc) {
        return false;
    }
    const cJSON *mc = cJSON_GetObjectItemCaseSensitive(doc, "MediaContainer");
    int total = num(mc, "totalSize");
    if (total <= PLAYLIST_MAX) {
        parse_tracks(doc, tracks);
        cJSON_Delete(doc);
        return true;
    }
    cJSON_Delete(doc);
    int windows = PLAYLIST_MAX / PLAYLIST_WINDOW;
    int span = total / windows; // one window per span, at a random place in it
    for (int w = 0; w < windows; w++) {
        int start = w * span + (int)(esp_random() % (uint32_t)std::max(1, span - PLAYLIST_WINDOW));
        snprintf(path, sizeof(path),
                 "/playlists/%s/items?X-Plex-Container-Start=%d&X-Plex-Container-Size=%d", key,
                 start, PLAYLIST_WINDOW);
        if ((doc = get_json(path))) {
            parse_tracks(doc, tracks);
            cJSON_Delete(doc);
        }
    }
    ESP_LOGI(TAG, "playlist %s: %u of %d tracks at random", key, (unsigned)tracks.size(), total);
    return !tracks.empty();
}

} // namespace

bool plex_is_playlist(const char *ref)
{
    const char *key = is_plex_ref(ref) ? ref + strlen(REF_PREFIX) : ref;
    return strncmp(key, PLAYLIST, strlen(PLAYLIST)) == 0;
}

std::vector<PlexAlbum> plex_playlists()
{
    std::vector<PlexAlbum> out;
    cJSON *doc = get_json("/playlists?playlistType=audio", "playlists.json");
    if (!doc) {
        return out;
    }
    const cJSON *m;
    cJSON_ArrayForEach(m, items(doc, "Metadata"))
    {
        int n = num(m, "leafCount");
        if (n <= 0) {
            continue;
        }
        char count[32];
        snprintf(count, sizeof(count), "%d track%s", n, n == 1 ? "" : "s");
        out.push_back({std::string(PLAYLIST) + str(m, "ratingKey"), str(m, "title"), count,
                       str(m, "composite")});
    }
    cJSON_Delete(doc);
    return out;
}

std::vector<std::string> plex_album_tracks(const char *ref_or_key, std::vector<TrackInfo> *info)
{
    std::vector<std::string> out;
    const char *key = is_plex_ref(ref_or_key) ? ref_or_key + strlen(REF_PREFIX) : ref_or_key;
    std::vector<Track> tracks;
    if (strncmp(key, PLAYLIST, strlen(PLAYLIST)) == 0) {
        playlist_tracks(key + strlen(PLAYLIST), tracks);
        split(tracks, out, info);
        return out;
    }
    char save_as[40];
    bool numeric = key[0] && strspn(key, "0123456789") == strlen(key);
    snprintf(save_as, sizeof(save_as), "album_%.24s.json", key);
    cJSON *doc = get_json(std::string("/library/metadata/") + key + "/children",
                         numeric ? save_as : nullptr);
    if (!doc) {
        return out;
    }
    parse_tracks(doc, tracks);
    cJSON_Delete(doc);
    std::stable_sort(tracks.begin(), tracks.end(), [](const Track &a, const Track &b) {
        return a.disc != b.disc ? a.disc < b.disc : a.index < b.index;
    });
    split(tracks, out, info);
    ESP_LOGI(TAG, "album %s: %u tracks", key, (unsigned)out.size());
    return out;
}
