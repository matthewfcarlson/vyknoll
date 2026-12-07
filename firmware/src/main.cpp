// Vyknoll: NFC-triggered AirPlay player.
// Joins Wi-Fi, mounts the SD card, starts the player, the NFC reader (a placed
// tag plays its album in the current room) and a development console on the
// native USB port (see console.cpp).
// Wi-Fi credentials are set with `pio run -t menuconfig` -> Vyknoll.

#include <cstring>

#include "app.h"
#include "console.h"
#include "display.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "player.h"
#include "prefill.h"
#include "receivers.h"
#include "settings.h"
#include "cache.h"
#include "storage.h"
#include "ui.h"

static const char *TAG = "vyknoll";

static EventGroupHandle_t s_wifi_events;
static constexpr EventBits_t WIFI_CONNECTED = BIT0;

static void on_wifi_event(void *, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED);
        ESP_LOGW(TAG, "Wi-Fi disconnected, retrying");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto *event = static_cast<ip_event_got_ip_t *>(data);
        ESP_LOGI(TAG, "got IP " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED);
    }
}

static void wifi_start()
{
    s_wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, nullptr));

    wifi_config_t cfg = {};
    strncpy(reinterpret_cast<char *>(cfg.sta.ssid), CONFIG_VYKNOLL_WIFI_SSID, sizeof(cfg.sta.ssid));
    strncpy(reinterpret_cast<char *>(cfg.sta.password), CONFIG_VYKNOLL_WIFI_PASSWORD,
            sizeof(cfg.sta.password));
    // Scan every channel and join the strongest access point with this
    // SSID. The default (fast scan) takes the first one found, which in a
    // house with several access points can be a distant one: -77 dBm and
    // pings of up to 1.8 s were seen that way.
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    // No 802.11k/v: its off-channel scans stalled audio sends every ~20 s.
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    // Power save adds latency spikes that hurt realtime audio.
    esp_wifi_set_ps(WIFI_PS_NONE);

    // Wall-clock time: the SD cache evicts by file modification time, which
    // FAT takes from the clock (without this, 1980 plus uptime).
    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&sntp);
}

extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "Vyknoll starting, PSRAM free: %u bytes",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    settings_init();
    // The display's init bus shares pins with the SD card: display first.
    bool has_display = display_start();
    storage_mount();
    cache_init();
    wifi_start();
    receivers_init();
    player_start();
    // The UI comes up before Wi-Fi has an address, so the screen is never
    // left on the blank startup screen.
    if (has_display) {
        ui_start();
    }
    xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED, pdFALSE, pdTRUE, portMAX_DELAY);
    app_start();
    prefill_start();
    console_start();
}
