#include "settings.h"

#include <algorithm>
#include <cstring>
#include <strings.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "settings";
static const char *NS = "vyknoll";

static SemaphoreHandle_t s_lock;
static std::vector<TagEntry> s_tags;

static std::string get_str(const char *key)
{
    nvs_handle_t h;
    std::string out;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return out;
    }
    size_t len = 0;
    if (nvs_get_str(h, key, nullptr, &len) == ESP_OK && len > 0) {
        out.resize(len);
        nvs_get_str(h, key, out.data(), &len);
        out.resize(len - 1);
    }
    nvs_close(h);
    return out;
}

static void set_str(const char *key, const std::string &value)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_str(h, key, value.c_str());
    nvs_commit(h);
    nvs_close(h);
}

// The tag table is stored as "UID\tpath\n" lines in one string.
static void save_tags()
{
    std::string blob;
    for (const auto &t : s_tags) {
        blob += t.uid + "\t" + t.path + "\n";
    }
    set_str("tags", blob);
}

void settings_init()
{
    s_lock = xSemaphoreCreateMutex();
    std::string blob = get_str("tags");
    size_t pos = 0;
    while (pos < blob.size()) {
        size_t eol = blob.find('\n', pos);
        if (eol == std::string::npos) {
            eol = blob.size();
        }
        std::string line = blob.substr(pos, eol - pos);
        size_t tab = line.find('\t');
        if (tab != std::string::npos) {
            s_tags.push_back({line.substr(0, tab), line.substr(tab + 1)});
        }
        pos = eol + 1;
    }
    ESP_LOGI(TAG, "room \"%s\", volume %d, ALAC %s, %u tags", settings_room().c_str(),
             settings_volume(), settings_alac() ? "on" : "off", (unsigned)s_tags.size());
}

// Stored under "room" as names separated by newlines (one name is the old
// single-room format).
std::vector<std::string> settings_rooms()
{
    std::vector<std::string> rooms;
    std::string all = get_str("room");
    size_t start = 0;
    while (start < all.size()) {
        size_t end = all.find('\n', start);
        if (end == std::string::npos) {
            end = all.size();
        }
        if (end > start) {
            rooms.push_back(all.substr(start, end - start));
        }
        start = end + 1;
    }
    return rooms;
}

void settings_set_rooms(const std::vector<std::string> &rooms)
{
    std::string all;
    for (const auto &r : rooms) {
        if (!all.empty()) {
            all += '\n';
        }
        all += r;
    }
    set_str("room", all.c_str());
}

std::string settings_room()
{
    auto rooms = settings_rooms();
    return rooms.empty() ? std::string() : rooms[0];
}

void settings_set_room(const char *room) { set_str("room", room); }

std::string settings_rooms_joined()
{
    std::string all;
    for (const auto &r : settings_rooms()) {
        if (!all.empty()) {
            all += ',';
        }
        all += r;
    }
    return all;
}

int settings_volume()
{
    nvs_handle_t h;
    int32_t v = 30;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_i32(h, "volume", &v);
        nvs_close(h);
    }
    return (int)v;
}

void settings_set_volume(int pct)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "volume", pct);
        nvs_commit(h);
        nvs_close(h);
    }
}

bool settings_alac()
{
    nvs_handle_t h;
#ifdef CONFIG_VYKNOLL_ALAC
    uint8_t v = 1;
#else
    uint8_t v = 0;
#endif
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "alac", &v);
        nvs_close(h);
    }
    return v != 0;
}

void settings_set_alac(bool on)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "alac", on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

int settings_quiet_seconds()
{
    nvs_handle_t h;
    int32_t v = 60;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_i32(h, "quiet", &v);
        nvs_close(h);
    }
    return (int)v;
}

void settings_set_quiet_seconds(int seconds)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "quiet", seconds);
        nvs_commit(h);
        nvs_close(h);
    }
}

std::string settings_tag_lookup(const char *uid)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    std::string out;
    for (const auto &t : s_tags) {
        if (strcasecmp(t.uid.c_str(), uid) == 0) {
            out = t.path;
        }
    }
    xSemaphoreGive(s_lock);
    return out;
}

void settings_tag_set(const char *uid, const char *path)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool found = false;
    for (auto &t : s_tags) {
        if (strcasecmp(t.uid.c_str(), uid) == 0) {
            t.path = path;
            found = true;
        }
    }
    if (!found) {
        s_tags.push_back({uid, path});
    }
    save_tags();
    xSemaphoreGive(s_lock);
}

bool settings_tag_remove(const char *uid)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t before = s_tags.size();
    s_tags.erase(std::remove_if(s_tags.begin(), s_tags.end(),
                                [&](const TagEntry &t) {
                                    return strcasecmp(t.uid.c_str(), uid) == 0;
                                }),
                 s_tags.end());
    bool removed = s_tags.size() != before;
    if (removed) {
        save_tags();
    }
    xSemaphoreGive(s_lock);
    return removed;
}

std::vector<TagEntry> settings_tags()
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    auto copy = s_tags;
    xSemaphoreGive(s_lock);
    return copy;
}
