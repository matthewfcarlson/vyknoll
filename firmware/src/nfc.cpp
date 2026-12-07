#include "nfc.h"

#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "i2c_bus.h"

static const char *TAG = "nfc";

// PN532 user manual (UM0701-02): frames are
// 00 00 FF LEN LCS TFI DATA... DCS 00, TFI D4 host->PN532, D5 PN532->host.
// Over I2C every read starts with a status byte, 0x01 once ready.
namespace {

constexpr uint8_t PN532_ADDR = 0x24;
constexpr uint8_t CMD_GET_FIRMWARE = 0x02;
constexpr uint8_t CMD_SAM_CONFIGURATION = 0x14;
constexpr uint8_t CMD_RF_CONFIGURATION = 0x32;
constexpr uint8_t CMD_IN_LIST_PASSIVE_TARGET = 0x4A;

// A tag counts as removed after this long without seeing it.
constexpr int64_t ABSENT_US = 1500 * 1000;

i2c_master_dev_handle_t s_dev;
bool s_present;
NfcCallback s_cb;

bool write_command(const uint8_t *data, size_t len)
{
    uint8_t frame[64];
    if (len + 9 > sizeof(frame)) {
        return false;
    }
    size_t n = 0;
    uint8_t body_len = (uint8_t)(len + 1);
    frame[n++] = 0x00;
    frame[n++] = 0x00;
    frame[n++] = 0xFF;
    frame[n++] = body_len;
    frame[n++] = (uint8_t)(~body_len + 1);
    frame[n++] = 0xD4;
    uint8_t sum = 0xD4;
    for (size_t i = 0; i < len; i++) {
        frame[n++] = data[i];
        sum += data[i];
    }
    frame[n++] = (uint8_t)(~sum + 1);
    frame[n++] = 0x00;
    return i2c_master_transmit(s_dev, frame, n, 50) == ESP_OK;
}

// Waits for the status byte to say ready, then reads len bytes (after the
// status byte) into out.
bool read_ready(uint8_t *out, size_t len, int timeout_ms)
{
    uint8_t buf[72];
    if (len + 1 > sizeof(buf)) {
        return false;
    }
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (esp_timer_get_time() < deadline) {
        if (i2c_master_receive(s_dev, buf, len + 1, 50) == ESP_OK && (buf[0] & 0x01)) {
            memcpy(out, buf + 1, len);
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return false;
}

// Sends a command and returns the response payload (after D5 and the
// response code) in resp. -1 on error or timeout.
int command(const uint8_t *cmd, size_t len, uint8_t *resp, size_t cap, int timeout_ms)
{
    if (!write_command(cmd, len)) {
        return -1;
    }
    uint8_t ack[6];
    static const uint8_t ACK[6] = {0x00, 0x00, 0xFF, 0x00, 0xFF, 0x00};
    if (!read_ready(ack, sizeof(ack), 50) || memcmp(ack, ACK, 6) != 0) {
        return -1;
    }
    uint8_t frame[64];
    if (!read_ready(frame, sizeof(frame), timeout_ms)) {
        return -1;
    }
    // 00 00 FF LEN LCS D5 CODE ...
    if (frame[0] != 0x00 || frame[1] != 0x00 || frame[2] != 0xFF) {
        return -1;
    }
    uint8_t flen = frame[3];
    if ((uint8_t)(flen + frame[4]) != 0 || flen < 2 || flen + 7 > sizeof(frame)) {
        return -1;
    }
    if (frame[5] != 0xD5 || frame[6] != cmd[0] + 1) {
        return -1;
    }
    uint8_t sum = 0;
    for (int i = 0; i < flen; i++) {
        sum += frame[5 + i];
    }
    if ((uint8_t)(sum + frame[5 + flen]) != 0) {
        return -1;
    }
    size_t payload = flen - 2;
    if (payload > cap) {
        payload = cap;
    }
    memcpy(resp, frame + 7, payload);
    return (int)payload;
}

bool init_reader()
{
    uint8_t resp[16];
    const uint8_t fw[] = {CMD_GET_FIRMWARE};
    // The PN532 may need a wake-up transaction first.
    int n = -1;
    for (int attempt = 0; attempt < 3 && n < 0; attempt++) {
        n = command(fw, sizeof(fw), resp, sizeof(resp), 100);
    }
    if (n < 4) {
        return false;
    }
    ESP_LOGI(TAG, "PN5%02X firmware %d.%d", resp[0], resp[1], resp[2]);

    const uint8_t sam[] = {CMD_SAM_CONFIGURATION, 0x01, 0x14, 0x01}; // normal mode
    if (command(sam, sizeof(sam), resp, sizeof(resp), 100) < 0) {
        return false;
    }
    // Retry passive activation only once per InListPassiveTarget, so polling
    // returns quickly when no tag is present.
    const uint8_t retries[] = {CMD_RF_CONFIGURATION, 0x05, 0xFF, 0x01, 0x01};
    command(retries, sizeof(retries), resp, sizeof(resp), 100);
    return true;
}

bool poll_tag(NfcTag &tag)
{
    const uint8_t cmd[] = {CMD_IN_LIST_PASSIVE_TARGET, 0x01, 0x00}; // 1 target, 106 kbps type A
    uint8_t resp[32];
    int n = command(cmd, sizeof(cmd), resp, sizeof(resp), 150);
    // NbTg, Tg, SENS_RES(2), SEL_RES, NFCIDLength, NFCID...
    if (n < 6 || resp[0] < 1) {
        return false;
    }
    uint8_t len = resp[5];
    if (len == 0 || len > sizeof(tag.uid) || 6 + len > n) {
        return false;
    }
    memcpy(tag.uid, resp + 6, len);
    tag.uid_len = len;
    return true;
}

void nfc_task(void *)
{
    NfcTag last = {};
    int64_t last_seen = 0;
    for (;;) {
        NfcTag tag = {};
        int64_t now = esp_timer_get_time();
        if (poll_tag(tag)) {
            bool same = tag.uid_len == last.uid_len && memcmp(tag.uid, last.uid, tag.uid_len) == 0;
            if (!same || now - last_seen > ABSENT_US) {
                char hex[24];
                nfc_uid_hex(tag, hex, sizeof(hex));
                ESP_LOGI(TAG, "tag placed: %s", hex);
                if (s_cb) {
                    s_cb(tag);
                }
            }
            last = tag;
            last_seen = now;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

} // namespace

void nfc_uid_hex(const NfcTag &tag, char *out, size_t cap)
{
    size_t n = 0;
    for (int i = 0; i < tag.uid_len && n + 3 <= cap; i++) {
        n += snprintf(out + n, cap - n, "%02X", tag.uid[i]);
    }
    if (cap) {
        out[n < cap ? n : cap - 1] = 0;
    }
}

bool nfc_start(NfcCallback on_tag)
{
    s_cb = on_tag;
    i2c_master_bus_handle_t bus = i2c_bus();
    if (!bus) {
        return false;
    }
    if (i2c_master_probe(bus, PN532_ADDR, 50) != ESP_OK) {
        // The PN532 can sleep through the first probe; try the full init anyway.
        ESP_LOGD(TAG, "no ACK from 0x%02X on probe", PN532_ADDR);
    }
    i2c_device_config_t dev = {};
    dev.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev.device_address = PN532_ADDR;
    dev.scl_speed_hz = 100000;
    if (i2c_master_bus_add_device(bus, &dev, &s_dev) != ESP_OK) {
        return false;
    }
    if (!init_reader()) {
        ESP_LOGW(TAG, "no PN532 found on I2C (SDA %d, SCL %d)", 17, 18);
        i2c_master_bus_rm_device(s_dev);
        s_dev = nullptr;
        return false;
    }
    s_present = true;
    xTaskCreate(nfc_task, "nfc", 4096, nullptr, 4, nullptr);
    return true;
}

bool nfc_present()
{
    return s_present;
}
