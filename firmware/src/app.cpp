#include "app.h"

#include <cstring>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nfc.h"
#include "player.h"
#include "settings.h"
#include "ui.h"

static const char *TAG = "app";

static SemaphoreHandle_t s_lock;
static std::string s_last_tag;

static void on_nfc_tag(const NfcTag &tag)
{
    char hex[24];
    nfc_uid_hex(tag, hex, sizeof(hex));
    app_tag_placed(hex);
}

void app_tag_placed(const char *uid_hex)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_last_tag = uid_hex;
    xSemaphoreGive(s_lock);
    ui_wake(); // even an unknown tag lights the screen (to learn it)

    std::string path = settings_tag_lookup(uid_hex);
    if (path.empty()) {
        ESP_LOGW(TAG, "tag %s has no album; assign one with: learn <path>", uid_hex);
        return;
    }
    ESP_LOGI(TAG, "tag %s -> %s", uid_hex, path.c_str());
    app_play_album(path.c_str());
}

bool app_play_album(const char *ref, const char *title)
{
    std::string room = settings_rooms_joined();
    if (room.empty()) {
        ESP_LOGW(TAG, "no room selected; pick one on screen or with: room <name>[,<name>...]");
        return false;
    }
    ESP_LOGI(TAG, "playing %s on %s", ref, room.c_str());
    player_play(room.c_str(), ref, title);
    return true;
}

std::string app_last_tag()
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    std::string t = s_last_tag;
    xSemaphoreGive(s_lock);
    return t;
}

void app_start()
{
    s_lock = xSemaphoreCreateMutex();
    player_set_volume(settings_volume());
    if (!nfc_start(on_nfc_tag)) {
        ESP_LOGW(TAG, "NFC reader not available; use the console 'tap <uid>' to simulate tags");
    }
}
