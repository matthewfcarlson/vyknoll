#include "storage.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "board.h"
#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"

static const char *TAG = "storage";
static sdmmc_card_t *s_card;

bool storage_mount()
{
    if (s_card) {
        return true;
    }
    // The ST7701's 3-wire init bus shares SCK/MOSI: keep its CS deselected so
    // it ignores SD traffic. SD lines want pull-ups.
    gpio_config_t lcd_cs = {};
    lcd_cs.pin_bit_mask = 1ULL << BOARD_LCD_CS;
    lcd_cs.mode = GPIO_MODE_OUTPUT;
    gpio_config(&lcd_cs);
    gpio_set_level(static_cast<gpio_num_t>(BOARD_LCD_CS), 1);
    gpio_set_pull_mode(static_cast<gpio_num_t>(BOARD_SD_MISO), GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(static_cast<gpio_num_t>(BOARD_SD_CS), GPIO_PULLUP_ONLY);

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
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(err));
        return false;
    }

    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = static_cast<gpio_num_t>(BOARD_SD_CS);
    slot.host_id = SPI2_HOST;

    esp_vfs_fat_sdmmc_mount_config_t mount = {};
    mount.format_if_mount_failed = false;
    mount.max_files = 8;
    mount.allocation_unit_size = 64 * 1024;

    // A reset in the middle of a write (flashing while the cache downloads)
    // can leave the card busy; the first attempt then fails. Try again.
    for (int attempt = 1;; attempt++) {
        err = esp_vfs_fat_sdspi_mount(STORAGE_ROOT, &host, &slot, &mount, &s_card);
        if (err == ESP_OK) {
            break;
        }
        s_card = nullptr;
        if (attempt == 3) {
            ESP_LOGE(TAG, "SD mount failed: %s", esp_err_to_name(err));
            return false;
        }
        ESP_LOGW(TAG, "SD mount attempt %d failed (%s), retrying", attempt, esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    ESP_LOGI(TAG, "SD card mounted: %s, %llu MB, %d kHz", s_card->cid.name,
             (unsigned long long)s_card->csd.capacity * s_card->csd.sector_size / (1024 * 1024),
             s_card->real_freq_khz);
    return true;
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
