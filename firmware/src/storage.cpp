#include "storage.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "board.h"
#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "psram_task.h"
#include "sdmmc_cmd.h"

static const char *TAG = "storage";
static sdmmc_card_t *s_card;

// ------------------------------------------------------- DMA memory guard
//
// Every SD transfer needs small temporary DMA buffers in internal RAM: the
// SPI master copies any buffer whose length is not a multiple of 4 (a
// sector read is 514 bytes with its CRC), and sdmmc copies sectors that
// FATFS keeps in PSRAM. When internal RAM ran out, the SPI master's error
// path for a failed RX buffer did memcpy(rx, NULL, n) (ESP-IDF 5.5.3,
// spi_master.c setup_priv_desc -> uninstall_priv_desc) and the board
// panicked in the middle of an SD read. That path cannot be patched from
// here, so SD calls wait for, and otherwise refuse to start without, a
// margin of internal DMA memory. A refused sector read or write is an I/O
// error for FATFS (fopen/fread fail), not a crash.
//
// The sector calls are checked before any command goes to the card, so a
// refusal leaves the card idle. The SPI-level check is the backstop for the
// rest (mount, and memory taken between the two checks): failing there
// mid-command can leave the card confused, but that is recoverable
// (storage_mount's recovery) where the panic was not.
//
// Linked with -Wl,--wrap (firmware/src/CMakeLists.txt): calls from other
// components to these functions come here; __real_* is the IDF function.

namespace {

constexpr uint32_t DMA_CAPS = MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL;
constexpr size_t SECTOR_MARGIN = 2048; // a sector read takes about 1.1 KB
constexpr size_t SPI_MARGIN = 256;
constexpr size_t PLENTY = 16 * 1024;
constexpr int WAIT_MS = 1000;

bool dma_room(size_t bytes)
{
    // The free total is cheap; the largest block walks the heap with its
    // lock held, so only when memory is short.
    return heap_caps_get_free_size(DMA_CAPS) >= PLENTY ||
           heap_caps_get_largest_free_block(DMA_CAPS) >= bytes;
}

// Waits up to WAIT_MS for `bytes` of internal DMA memory in one block.
bool wait_dma_room(size_t bytes, const char *what)
{
    if (dma_room(bytes)) {
        return true;
    }
    int64_t deadline = esp_timer_get_time() + WAIT_MS * 1000LL;
    while (esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(10));
        if (dma_room(bytes)) {
            return true;
        }
    }
    static int64_t last_log;
    int64_t now = esp_timer_get_time();
    if (now - last_log > 5000000) {
        last_log = now;
        ESP_LOGE(TAG, "%s refused: largest internal DMA block %u bytes (need %u)", what,
                 (unsigned)heap_caps_get_largest_free_block(DMA_CAPS), (unsigned)bytes);
    }
    return false;
}

// What the SPI master may allocate for t: TX and RX copies, rounded up to
// the DMA alignment and the heap's overhead.
size_t spi_need(const spi_transaction_t *t)
{
    size_t bits = t->rxlength > t->length ? t->rxlength : t->length;
    size_t bytes = (bits + 7) / 8;
    size_t one = (bytes + 63) & ~(size_t)63;
    size_t need = 0;
    if (!(t->flags & SPI_TRANS_USE_TXDATA) && t->tx_buffer) {
        need += one;
    }
    if (!(t->flags & SPI_TRANS_USE_RXDATA) && t->rx_buffer) {
        need += one;
    }
    return need;
}

} // namespace

extern "C" {
esp_err_t __real_spi_device_transmit(spi_device_handle_t handle, spi_transaction_t *t);
esp_err_t __real_spi_device_polling_transmit(spi_device_handle_t handle, spi_transaction_t *t);
esp_err_t __real_sdmmc_read_sectors(sdmmc_card_t *card, void *dst, size_t start, size_t count);
esp_err_t __real_sdmmc_write_sectors(sdmmc_card_t *card, const void *src, size_t start,
                                     size_t count);

esp_err_t __wrap_spi_device_transmit(spi_device_handle_t handle, spi_transaction_t *t)
{
    size_t need = spi_need(t);
    if (need && !wait_dma_room(need + SPI_MARGIN, "SPI transfer")) {
        return ESP_ERR_NO_MEM;
    }
    return __real_spi_device_transmit(handle, t);
}

esp_err_t __wrap_spi_device_polling_transmit(spi_device_handle_t handle, spi_transaction_t *t)
{
    size_t need = spi_need(t);
    if (need && !wait_dma_room(need + SPI_MARGIN, "SPI transfer")) {
        return ESP_ERR_NO_MEM;
    }
    return __real_spi_device_polling_transmit(handle, t);
}

esp_err_t __wrap_sdmmc_read_sectors(sdmmc_card_t *card, void *dst, size_t start, size_t count)
{
    if (!wait_dma_room(SECTOR_MARGIN, "SD read")) {
        return ESP_ERR_NO_MEM;
    }
    return __real_sdmmc_read_sectors(card, dst, start, count);
}

esp_err_t __wrap_sdmmc_write_sectors(sdmmc_card_t *card, const void *src, size_t start,
                                     size_t count)
{
    if (!wait_dma_room(SECTOR_MARGIN, "SD write")) {
        return ESP_ERR_NO_MEM;
    }
    return __real_sdmmc_write_sectors(card, src, start, count);
}
} // extern "C"

// ------------------------------------------------------------ card reset
//
// A panic or reset in the middle of a transfer leaves the card (which stays
// powered) where it was: sending a data block nobody clocked out, or in a
// multi-block write waiting for data. Its answer to the driver's CMD0/CMD8
// is then garbage (send_if_cond returned 0x108 three times after a panic).
// Before each mount attempt, with the SPI bus not set up, the pins are
// driven by hand to bring it back to idle:
//   - CS high, 80 clocks (the power-up sequence);
//   - CS low, ~1100 bytes of 0xFF: clocks out an unfinished read block (512
//     bytes + CRC, twice over) and waits out a busy card;
//   - from the second attempt on: the Stop Tran token (0xFD) ends an
//     unfinished multi-block write, then CMD12 (STOP_TRANSMISSION) ends an
//     unfinished multi-block read; each followed by 0xFF until the card
//     stops holding MISO low (busy). (Only idle bits on the first attempt,
//     the normal boot, where the card is healthy.)
//   - CS high, 80 more clocks.
// A card in the idle state takes all of this as idle bits or an illegal
// command, and the driver's CMD0 follows. The LCD's CS stays high so the
// panel (which shares SCK/MOSI) ignores it.

namespace {

constexpr gpio_num_t PIN_SCK = static_cast<gpio_num_t>(BOARD_SD_SCK);
constexpr gpio_num_t PIN_MOSI = static_cast<gpio_num_t>(BOARD_SD_MOSI);
constexpr gpio_num_t PIN_MISO = static_cast<gpio_num_t>(BOARD_SD_MISO);
constexpr gpio_num_t PIN_CS = static_cast<gpio_num_t>(BOARD_SD_CS);

uint8_t bb_byte(uint8_t out)
{
    // Mode 0, about 200 kHz (below the 400 kHz the card must accept before init).
    uint8_t in = 0;
    for (int i = 7; i >= 0; i--) {
        gpio_set_level(PIN_MOSI, (out >> i) & 1);
        esp_rom_delay_us(2);
        gpio_set_level(PIN_SCK, 1);
        in = (uint8_t)((in << 1) | (gpio_get_level(PIN_MISO) & 1));
        esp_rom_delay_us(2);
        gpio_set_level(PIN_SCK, 0);
    }
    return in;
}

// Clocks 0xFF until the card releases MISO (8 bytes of 0xFF in a row) or
// timeout_ms passes. True if released.
bool bb_wait_idle(int timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + timeout_ms * 1000LL;
    int ff = 0;
    while (esp_timer_get_time() < deadline) {
        ff = bb_byte(0xFF) == 0xFF ? ff + 1 : 0;
        if (ff >= 8) {
            return true;
        }
    }
    return false;
}

void card_reset_pins(bool stop_commands)
{
    gpio_config_t out = {};
    out.pin_bit_mask = (1ULL << PIN_SCK) | (1ULL << PIN_MOSI) | (1ULL << PIN_CS) | (1ULL << BOARD_LCD_CS);
    out.mode = GPIO_MODE_OUTPUT;
    gpio_config(&out);
    gpio_config_t in = {};
    in.pin_bit_mask = 1ULL << PIN_MISO;
    in.mode = GPIO_MODE_INPUT;
    in.pull_up_en = GPIO_PULLUP_ENABLE;
    gpio_config(&in);
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_CS), 1);
    gpio_set_level(PIN_SCK, 0);
    gpio_set_level(PIN_MOSI, 1);

    gpio_set_level(PIN_CS, 1);
    for (int i = 0; i < 10; i++) {
        bb_byte(0xFF);
    }
    gpio_set_level(PIN_CS, 0);
    for (int i = 0; i < 1100; i++) {
        bb_byte(0xFF);
    }
    bool idle = bb_wait_idle(500);
    if (stop_commands) {
        bb_byte(0xFD); // Stop Tran (multi-block write)
        bb_byte(0xFF);
        idle = bb_wait_idle(500);
        static const uint8_t CMD12[] = {0x4C, 0x00, 0x00, 0x00, 0x00, 0x61};
        for (uint8_t b : CMD12) {
            bb_byte(b);
        }
        bb_byte(0xFF); // stuff byte after CMD12
        idle = bb_wait_idle(500) && idle;
    }
    gpio_set_level(PIN_CS, 1);
    for (int i = 0; i < 10; i++) {
        bb_byte(0xFF);
    }
    if (!idle) {
        ESP_LOGW(TAG, "SD card still busy after reset sequence");
    }
}

bool mount_once(int attempt)
{
    card_reset_pins(attempt > 1);
    gpio_set_pull_mode(PIN_MISO, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_CS, GPIO_PULLUP_ONLY);

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST;
    // 20 MHz is the most SD cards negotiate in SPI mode (40 MHz was tried:
    // the card stayed at 20).
    host.max_freq_khz = 20000;

    spi_bus_config_t bus = {};
    bus.mosi_io_num = BOARD_SD_MOSI;
    bus.miso_io_num = BOARD_SD_MISO;
    bus.sclk_io_num = BOARD_SD_SCK;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = 16 * 1024;
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(err));
        return false;
    }

    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = PIN_CS;
    slot.host_id = SPI2_HOST;

    esp_vfs_fat_sdmmc_mount_config_t mount = {};
    mount.format_if_mount_failed = false;
    mount.max_files = 8;
    mount.allocation_unit_size = 64 * 1024;

    sdmmc_card_t *card = nullptr;
    err = esp_vfs_fat_sdspi_mount(STORAGE_ROOT, &host, &slot, &mount, &card);
    if (err == ESP_OK) {
        s_card = card; // published only once usable: other tasks check storage_mounted()
        return true;
    }
    ESP_LOGW(TAG, "SD mount attempt %d failed (%s)", attempt, esp_err_to_name(err));
    // The failed mount removed its device; free the bus so the next attempt
    // can drive the pins by hand again.
    err = spi_bus_free(SPI2_HOST);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SPI bus free failed: %s", esp_err_to_name(err));
    }
    return false;
}

constexpr int BOOT_ATTEMPTS = 3;
constexpr int RETRY_INTERVAL_S = 30;
constexpr int RETRY_ATTEMPTS = 20; // ten minutes

bool (*s_retry_busy)();
void (*s_retry_mounted)();

void retry_task(void *)
{
    for (int i = 0; i < RETRY_ATTEMPTS && !s_card; i++) {
        vTaskDelay(pdMS_TO_TICKS(RETRY_INTERVAL_S * 1000));
        while (s_retry_busy && s_retry_busy()) {
            vTaskDelay(pdMS_TO_TICKS(5000)); // not while audio streams
        }
        if (storage_mount()) {
            ESP_LOGI(TAG, "SD card mounted on retry %d", i + 1);
            if (s_retry_mounted) {
                s_retry_mounted();
            }
            break;
        }
    }
    if (!s_card) {
        ESP_LOGE(TAG, "SD card: giving up; a power cycle may bring it back");
    }
    vTaskDeleteWithCaps(nullptr);
}

} // namespace

bool storage_mount()
{
    if (s_card) {
        return true;
    }
    for (int attempt = 1; attempt <= BOOT_ATTEMPTS; attempt++) {
        if (mount_once(attempt)) {
            ESP_LOGI(TAG, "SD card mounted: %s, %llu MB, %d kHz", s_card->cid.name,
                     (unsigned long long)s_card->csd.capacity * s_card->csd.sector_size /
                         (1024 * 1024),
                     s_card->real_freq_khz);
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(250 * attempt));
    }
    ESP_LOGE(TAG, "SD mount failed after %d attempts", BOOT_ATTEMPTS);
    return false;
}

void storage_retry_in_background(bool (*busy)(), void (*on_mounted)())
{
    if (s_card) {
        return;
    }
    s_retry_busy = busy;
    s_retry_mounted = on_mounted;
    // Only SD and GPIO work (no flash): its stack can be in PSRAM.
    // A mount, cache_init and prefill_start: app_main did those on 16 KB.
    // Core 0: the SPI interrupt goes where the bus is set up, and core 1
    // belongs to the player.
    psram_task(retry_task, "sd_retry", 10 * 1024, nullptr, 2, nullptr, 0);
}

bool storage_mounted()
{
    return s_card != nullptr;
}

bool storage_format()
{
    if (!s_card) {
        return false;
    }
    esp_vfs_fat_mount_config_t cfg = {};
    cfg.format_if_mount_failed = false;
    cfg.max_files = 8;
    cfg.allocation_unit_size = 64 * 1024;
    esp_err_t err = esp_vfs_fat_sdcard_format_cfg(STORAGE_ROOT, s_card, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "format failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

bool storage_info(uint64_t *total, uint64_t *free_bytes)
{
    return s_card && esp_vfs_fat_info(STORAGE_ROOT, total, free_bytes) == ESP_OK;
}
