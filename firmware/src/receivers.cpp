#include "receivers.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

#include "esp_log.h"
#include "mdns.h"

static const char *TAG = "receivers";

// Status flags in the "flags" (AirPlay 2) or "sf" TXT record that mean a PIN
// or legacy pairing is required (see pyatv get_pairing_requirement).
static constexpr uint64_t PIN_REQUIRED = 0x8;
static constexpr uint64_t LEGACY_PAIRING = 0x200;

bool receivers_init()
{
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
