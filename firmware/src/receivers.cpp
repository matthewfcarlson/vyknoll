#include "receivers.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "nvs.h"
#include "mdns.h"
#include "settings.h"

static const char *TAG = "receivers";

// Status flags in the "flags" (AirPlay 2) or "sf" TXT record that mean a PIN
// or legacy pairing is required (see pyatv get_pairing_requirement).
static constexpr uint64_t PIN_REQUIRED = 0x8;
static constexpr uint64_t LEGACY_PAIRING = 0x200;

// Receivers seen by any scan, so a tag tap does not wait for mDNS.
static Receiver s_cache[24];
static size_t s_cache_count;
static SemaphoreHandle_t s_cache_lock;

// The known list (room picker): receivers and how many scans in a row
// missed each. Saved to NVS when its membership or contents change.
struct Known {
    Receiver rx;
    uint8_t misses;
};
static Known s_known[24];
static size_t s_known_count;
static constexpr uint8_t MAX_MISSES = 3;

static void cache_put(const Receiver &r)
{
    xSemaphoreTake(s_cache_lock, portMAX_DELAY);
    size_t i = 0;
    while (i < s_cache_count && strcasecmp(s_cache[i].name, r.name) != 0) {
        i++;
    }
    if (i == s_cache_count) {
        if (s_cache_count < sizeof(s_cache) / sizeof(s_cache[0])) {
            s_cache_count++;
        } else {
            i = s_cache_count - 1; // full: replace the last entry
        }
    }
    s_cache[i] = r;
    xSemaphoreGive(s_cache_lock);
}

static bool cache_get(const char *name, Receiver *out)
{
    xSemaphoreTake(s_cache_lock, portMAX_DELAY);
    bool found = false;
    for (size_t i = 0; i < s_cache_count; i++) {
        if (strcasecmp(s_cache[i].name, name) == 0) {
            *out = s_cache[i];
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_cache_lock);
    return found;
}

// The last address used is kept in NVS, so the first tap after boot can
// connect straight away. Key: "rx:<name>" truncated to NVS's 15 chars is
// ambiguous, so a single entry for the most recent receiver is stored.
static void nvs_remember(const Receiver &r)
{
    nvs_handle_t h;
    if (nvs_open("receivers", NVS_READWRITE, &h) == ESP_OK) {
        Receiver old;
        size_t len = sizeof(old);
        if (nvs_get_blob(h, "last", &old, &len) != ESP_OK || len != sizeof(old) ||
            memcmp(&old, &r, sizeof(r)) != 0) {
            nvs_set_blob(h, "last", &r, sizeof(r));
            nvs_commit(h);
        }
        nvs_close(h);
    }
}

static void nvs_recall()
{
    nvs_handle_t h;
    if (nvs_open("receivers", NVS_READONLY, &h) == ESP_OK) {
        Receiver r;
        size_t len = sizeof(r);
        if (nvs_get_blob(h, "last", &r, &len) == ESP_OK && len == sizeof(r)) {
            r.name[sizeof(r.name) - 1] = 0;
            r.ip[sizeof(r.ip) - 1] = 0;
            cache_put(r);
        }
        nvs_close(h);
    }
}

ReceiverKind receiver_kind(const char *model)
{
    auto starts = [&](const char *p) { return strncmp(model, p, strlen(p)) == 0; };
    // 5,x is the HomePod mini, 11,x the second mini; 1,x and 6,x are the
    // full-size HomePods. Unknown numbers get the full-size icon.
    if (starts("AudioAccessory5,") || starts("AudioAccessory11,")) {
        return ReceiverKind::HomePodMini;
    }
    if (starts("AudioAccessory")) {
        return ReceiverKind::HomePod;
    }
    if (starts("HomeAccessory")) {
        return ReceiverKind::Hub;
    }
    if (starts("AppleTV")) {
        return ReceiverKind::AppleTV;
    }
    if (starts("Mac") || starts("iMac") || starts("MacBook")) {
        return ReceiverKind::Computer;
    }
    return ReceiverKind::Speaker;
}

static void known_save()
{
    nvs_handle_t h;
    if (nvs_open("receivers", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    static Receiver list[24]; // 2.8 KB: not on the refresh task's stack
    for (size_t i = 0; i < s_known_count; i++) {
        list[i] = s_known[i].rx;
    }
    nvs_set_blob(h, "known", list, s_known_count * sizeof(Receiver));
    nvs_commit(h);
    nvs_close(h);
}

static void known_load()
{
    nvs_handle_t h;
    if (nvs_open("receivers", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    static Receiver list[24];
    size_t len = sizeof(list);
    if (nvs_get_blob(h, "known", list, &len) == ESP_OK && len % sizeof(Receiver) == 0) {
        s_known_count = len / sizeof(Receiver);
        for (size_t i = 0; i < s_known_count; i++) {
            list[i].name[sizeof(list[i].name) - 1] = 0;
            list[i].ip[sizeof(list[i].ip) - 1] = 0;
            list[i].model[sizeof(list[i].model) - 1] = 0;
            s_known[i] = {list[i], 0};
            cache_put(list[i]);
        }
    }
    nvs_close(h);
}

size_t receivers_known(Receiver *out, size_t max)
{
    xSemaphoreTake(s_cache_lock, portMAX_DELAY);
    size_t n = s_known_count < max ? s_known_count : max;
    for (size_t i = 0; i < n; i++) {
        out[i] = s_known[i].rx;
    }
    xSemaphoreGive(s_cache_lock);
    return n;
}

bool receivers_refresh(uint32_t timeout_ms)
{
    static Receiver found[24];
    static SemaphoreHandle_t scan_lock = xSemaphoreCreateMutex();
    xSemaphoreTake(scan_lock, portMAX_DELAY);
    size_t n = receivers_scan(found, 24, timeout_ms);
    // A selected room is never aged out: while music streams, mDNS answers
    // get lost now and then (the Wi-Fi queue is busy), and the picker must
    // keep showing the rooms that are on, or they could not be turned off.
    std::vector<std::string> selected = settings_rooms();
    auto is_selected = [&](const char *name) {
        for (const auto &r : selected) {
            if (strcasecmp(r.c_str(), name) == 0) {
                return true;
            }
        }
        return false;
    };
    bool changed = false;
    xSemaphoreTake(s_cache_lock, portMAX_DELAY);
    if (n > 0) { // an empty scan (no network) says nothing about the speakers
        for (size_t i = 0; i < s_known_count;) {
            const Receiver *f = receivers_find(found, n, s_known[i].rx.name);
            if (f) {
                if (memcmp(f, &s_known[i].rx, sizeof(Receiver)) != 0) {
                    s_known[i].rx = *f;
                    changed = true;
                }
                s_known[i].misses = 0;
            } else if (++s_known[i].misses >= MAX_MISSES && !is_selected(s_known[i].rx.name)) {
                ESP_LOGI(TAG, "%s is gone", s_known[i].rx.name);
                memmove(&s_known[i], &s_known[i + 1], (s_known_count - i - 1) * sizeof(Known));
                s_known_count--;
                changed = true;
                continue;
            }
            i++;
        }
        for (size_t j = 0; j < n; j++) {
            bool have = false;
            for (size_t i = 0; i < s_known_count && !have; i++) {
                have = strcasecmp(s_known[i].rx.name, found[j].name) == 0;
            }
            if (!have && s_known_count < sizeof(s_known) / sizeof(s_known[0])) {
                s_known[s_known_count++] = {found[j], 0};
                changed = true;
            }
        }
        std::sort(s_known, s_known + s_known_count, [](const Known &a, const Known &b) {
            return strcasecmp(a.rx.name, b.rx.name) < 0;
        });
        if (changed) {
            known_save();
        }
    }
    xSemaphoreGive(s_cache_lock);
    xSemaphoreGive(scan_lock);
    return changed;
}

static void refresh_task(void *)
{
    // First pass soon after boot (once Wi-Fi is up), then every minute.
    vTaskDelay(pdMS_TO_TICKS(5000));
    for (;;) {
        receivers_refresh(3000);
        vTaskDelay(pdMS_TO_TICKS(60 * 1000));
    }
}

bool receivers_init()
{
    s_cache_lock = xSemaphoreCreateMutex();
    nvs_recall();
    known_load();
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_init failed: %s", esp_err_to_name(err));
        return false;
    }
    xTaskCreate(refresh_task, "rx_refresh", 4096, nullptr, 2, nullptr);
    return true;
}

static const char *txt_value(const mdns_result_t *r, const char *key)
{
    for (size_t i = 0; i < r->txt_count; i++) {
        if (r->txt[i].key && strcmp(r->txt[i].key, key) == 0) {
            return r->txt[i].value ? r->txt[i].value : "";
        }
    }
    return nullptr;
}

size_t receivers_scan(Receiver *out, size_t max, uint32_t timeout_ms)
{
    mdns_result_t *results = nullptr;
    esp_err_t err = mdns_query_ptr("_airplay", "_tcp", timeout_ms, 32, &results);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns query failed: %s", esp_err_to_name(err));
        return 0;
    }

    size_t n = 0;
    for (mdns_result_t *r = results; r && n < max; r = r->next) {
        if (!r->instance_name) {
            continue;
        }
        const mdns_ip_addr_t *a = r->addr;
        while (a && a->addr.type != ESP_IPADDR_TYPE_V4) {
            a = a->next;
        }
        if (!a) {
            continue;
        }
        // The same receiver can show up once per interface or protocol.
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&a->addr.u_addr.ip4));
        bool dup = false;
        for (size_t i = 0; i < n; i++) {
            if (strcmp(out[i].ip, ip) == 0 && out[i].port == r->port) {
                dup = true;
            }
        }
        if (dup) {
            continue;
        }

        Receiver &rx = out[n++];
        memset(&rx, 0, sizeof(rx));
        snprintf(rx.name, sizeof(rx.name), "%s", r->instance_name);
        snprintf(rx.ip, sizeof(rx.ip), "%s", ip);
        rx.port = r->port;
        const char *model = txt_value(r, "model");
        snprintf(rx.model, sizeof(rx.model), "%s", model ? model : "");

        const char *flags = txt_value(r, "flags");
        if (!flags) {
            flags = txt_value(r, "sf");
        }
        uint64_t f = flags ? strtoull(flags, nullptr, 0) : 0;
        const char *act = txt_value(r, "act");
        rx.playable = !(f & (PIN_REQUIRED | LEGACY_PAIRING)) && !(act && strcmp(act, "2") == 0);
    }
    mdns_query_results_free(results);
    for (size_t i = 0; i < n; i++) {
        cache_put(out[i]);
    }

    std::sort(out, out + n, [](const Receiver &a, const Receiver &b) {
        return strcasecmp(a.name, b.name) < 0;
    });
    return n;
}

const Receiver *receivers_find(const Receiver *list, size_t count, const char *name_or_ip)
{
    for (size_t i = 0; i < count; i++) {
        if (strcasecmp(list[i].name, name_or_ip) == 0 || strcmp(list[i].ip, name_or_ip) == 0) {
            return &list[i];
        }
    }
    return nullptr;
}

bool receivers_resolve(const char *name_or_ip, Receiver *out, bool fresh, uint32_t timeout_ms)
{
    in_addr addr;
    if (inet_aton(name_or_ip, &addr)) {
        memset(out, 0, sizeof(*out));
        snprintf(out->name, sizeof(out->name), "%s", name_or_ip);
        snprintf(out->ip, sizeof(out->ip), "%s", name_or_ip);
        out->port = 7000;
        out->playable = true;
        return true;
    }
    if (!fresh && cache_get(name_or_ip, out)) {
        return true;
    }
    // Several connector tasks can get here at once: one scan buffer, locked.
    static SemaphoreHandle_t lock = xSemaphoreCreateMutex();
    static Receiver found[24];
    xSemaphoreTake(lock, portMAX_DELAY);
    size_t n = receivers_scan(found, 24, timeout_ms);
    const Receiver *r = receivers_find(found, n, name_or_ip);
    if (r) {
        *out = *r;
    }
    xSemaphoreGive(lock);
    return r != nullptr;
}

void receivers_remember(const Receiver &r)
{
    cache_put(r);
    nvs_remember(r);
}
