// Vyknoll spike: join Wi-Fi, list AirPlay receivers found over mDNS, and
// optionally play a short test tone to one (CONFIG_VYKNOLL_TEST_RECEIVER).
// Set Wi-Fi and receiver with `pio run -t menuconfig` -> Vyknoll.

#include <cmath>
#include <cstring>

#include "airplay_sender.h"
#include "receivers.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs_flash.h"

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
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    // Power save adds latency spikes that hurt realtime audio.
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);
}

static void tone_task(void *)
{
    xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED, pdFALSE, pdTRUE, portMAX_DELAY);

    receivers_init();
    static Receiver found[24];
    size_t count = receivers_scan(found, 24, 3000);
    ESP_LOGI(TAG, "found %u AirPlay receivers", (unsigned)count);
    for (size_t i = 0; i < count; i++) {
        ESP_LOGI(TAG, "  %-24s %-15s :%u %-20s %s", found[i].name, found[i].ip, found[i].port,
                 found[i].model, found[i].playable ? "" : "(pairing required)");
    }

    const char *wanted = CONFIG_VYKNOLL_TEST_RECEIVER;
    if (wanted[0] == '\0') {
        ESP_LOGI(TAG, "no test receiver configured; staying silent");
        vTaskDelete(nullptr);
        return;
    }
    const Receiver *rx = receivers_find(found, count, wanted);
    const char *ip = rx ? rx->ip : wanted;
    uint16_t port = rx ? rx->port : 7000;

    ap_sender_config_t cfg = {.name = "Vyknoll", .device_id = "02:56:59:4B:4E:4C"};
    ap_sender_t *sender = ap_sender_create(&cfg);
    if (!sender || ap_sender_connect(sender, ip, port) != 0) {
        ESP_LOGE(TAG, "AirPlay connect to %s failed", ip);
        ap_sender_destroy(sender);
        vTaskDelete(nullptr);
        return;
    }
    ap_sender_set_volume_pct(sender, 30);

    static int16_t buf[AP_SENDER_FRAMES_PER_PACKET * 2];
    double phase = 0;
    const int packets = 3 * AP_SENDER_SAMPLE_RATE / AP_SENDER_FRAMES_PER_PACKET;
    for (int p = 0; p < packets; p++) {
        for (int i = 0; i < AP_SENDER_FRAMES_PER_PACKET; i++) {
            auto v = static_cast<int16_t>(4000 * std::sin(phase));
            phase += 2 * M_PI * 440 / AP_SENDER_SAMPLE_RATE;
            buf[2 * i] = buf[2 * i + 1] = v;
        }
        if (ap_sender_write(sender, buf, AP_SENDER_FRAMES_PER_PACKET) != 0) {
            ESP_LOGE(TAG, "stream failed");
            break;
        }
    }
    ap_sender_drain(sender);
    ap_sender_destroy(sender);
    ESP_LOGI(TAG, "tone done");
    vTaskDelete(nullptr);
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

    wifi_start();
    xTaskCreatePinnedToCore(tone_task, "tone", 16384, nullptr, 5, nullptr, 1);
}
