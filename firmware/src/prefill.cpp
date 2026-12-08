#include "prefill.h"

#include <atomic>
#include <cstring>
#include <string>
#include <vector>

#include "psram_task.h"
#include "cache.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "player.h"
#include "plex.h"
#include "sdkconfig.h"
#include "settings.h"

static const char *TAG = "prefill";

namespace {

constexpr int BOOT_DELAY_S = 60;      // let Wi-Fi, the UI and a first tap settle
constexpr int PASS_INTERVAL_S = 3600; // look for newly added albums this often
constexpr int RETRY_INTERVAL_S = 300; // after a pass where the server did not answer

volatile const char *s_state = "starting";
std::string s_album; // being prefilled (for the console)
int s_done, s_total;
TaskHandle_t s_task;

// Nothing (not even a track list request) while audio streams: the air
// and internal RAM belong to the stream.
// Also while a play starts: the track list fetch, the connections and the
// first download need the RAM (prefill running then was part of the crash
// on 2026-12-08).
bool busy()
{
    return cache_streaming() || player_busy();
}

void wait_while_streaming()
{
    if (!busy()) {
        return;
    }
    const char *was = (const char *)s_state;
    s_state = "waiting while audio plays";
    while (busy()) {
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    s_state = was;
}

void wait_until_idle()
{
    while (!cache_idle()) {
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

std::vector<std::string> candidates()
{
    std::vector<std::string> refs;
    for (const auto &t : settings_tags()) {
        if (is_plex_ref(t.path.c_str())) {
            refs.push_back(t.path);
        }
    }
    for (const auto &a : plex_recent_albums(CONFIG_VYKNOLL_PREFILL_RECENT)) {
        std::string ref = plex_ref(a.key);
        bool dup = false;
        for (const auto &r : refs) {
            dup = dup || r == ref;
        }
        if (!dup) {
            refs.push_back(ref);
        }
    }
    return refs;
}

void prefill_task(void *)
{
    vTaskDelay(pdMS_TO_TICKS(BOOT_DELAY_S * 1000));
    for (;;) {
        wait_while_streaming();
        s_state = "listing albums";
        std::vector<std::string> refs = candidates();
        s_total = (int)refs.size();
        s_done = 0;
        int queued_albums = 0, failed = refs.empty() ? 1 : 0;
        for (const auto &ref : refs) {
            if (!cache_room_for_prefill()) {
                s_state = "card full enough (80%)";
                break;
            }
            s_album = ref;
            wait_while_streaming();
            s_state = "fetching track list";
            std::vector<std::string> urls = plex_album_tracks(ref.c_str());
            if (urls.empty()) {
                failed++;
            }
            // Again after each wait: playing an album drops the prefill queue.
            // At most a few rounds: a track that keeps failing is left for the next pass.
            for (int round = 0; round < 4; round++) {
                int n = cache_prefill(urls);
                if (n == 0) {
                    break;
                }
                if (round == 0) {
                    ESP_LOGI(TAG, "%s: %d of %u tracks to download", ref.c_str(), n,
                             (unsigned)urls.size());
                    queued_albums++;
                }
                s_state = "downloading";
                wait_until_idle();
            }
            s_done++;
        }
        s_album.clear();
        if (strcmp((const char *)s_state, "card full enough (80%)") != 0) {
            s_state = "up to date";
        }
        ESP_LOGI(TAG, "pass done: %d of %d albums needed downloads, %d track lists failed",
                 queued_albums, s_total, failed);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS((failed ? RETRY_INTERVAL_S : PASS_INTERVAL_S) * 1000));
    }
}

} // namespace

void prefill_start()
{
    // Also called when the SD card mounts late (storage_retry_in_background):
    // only the first call starts the task.
    static std::atomic<bool> started;
    if (CONFIG_VYKNOLL_PREFILL_RECENT < 0 || !cache_ready() || !plex_configured()) {
        s_state = "off";
        return;
    }
    if (started.exchange(true)) {
        return;
    }
    psram_task(prefill_task, "prefill", 6 * 1024, nullptr, 1, &s_task, 0);
}

void prefill_print(void (*print)(const char *fmt, ...))
{
    print("prefill: %s; album %d of %d %s\n", (const char *)s_state, s_done + (s_album.empty() ? 0 : 1),
          s_total, s_album.c_str());
}

void prefill_now()
{
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}
