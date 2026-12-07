#include "receivers.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/inet.h"
#include "nvs.h"
#include "mdns.h"

static const char *TAG = "receivers";

// Status flags in the "flags" (AirPlay 2) or "sf" TXT record that mean a PIN
// or legacy pairing is required (see pyatv get_pairing_requirement).
static constexpr uint64_t PIN_REQUIRED = 0x8;
static constexpr uint64_t LEGACY_PAIRING = 0x200;

// Receivers seen by any scan, so a tag tap does not wait for mDNS.
static Receiver s_cache[24];
static size_t s_cache_count;
static SemaphoreHandle_t s_cache_lock;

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

bool receivers_init()
{
    s_cache_lock = xSemaphoreCreateMutex();
    nvs_recall();
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_init failed: %s", esp_err_to_name(err));
        return false;
    }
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
    static Receiver found[24];
    size_t n = receivers_scan(found, 24, timeout_ms);
    if (const Receiver *r = receivers_find(found, n, name_or_ip)) {
        *out = *r;
        return true;
    }
    return false;
}

void receivers_remember(const Receiver &r)
{
    cache_put(r);
    nvs_remember(r);
}
