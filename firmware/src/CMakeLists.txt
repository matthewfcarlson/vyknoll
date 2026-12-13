idf_component_register(
    SRCS "main.cpp" "app.cpp" "console.cpp" "display.cpp" "http_stream.cpp" "i2c_bus.cpp" "nfc.cpp"
         "art.cpp" "cache.cpp" "player.cpp" "plex.cpp" "prefill.cpp" "receivers.cpp" "sd_test.cpp" "settings.cpp" "storage.cpp" "ui.cpp"
         "lv_mem_psram.c" "device_icons.c"
         "fonts/vk_font_14.c" "fonts/vk_font_20.c" "fonts/vk_font_28.c"
    PRIV_REQUIRES airplay_sender alac_enc audio_decode esp_wifi esp_netif esp_event esp_timer
                  nvs_flash fatfs sdmmc esp_driver_sdspi esp_driver_spi esp_driver_i2c
                  esp_driver_gpio esp_driver_usb_serial_jtag esp_lcd esp_http_client json lvgl__lvgl)

# SD transfers check for internal DMA memory first (storage.cpp): ESP-IDF's
# SPI master crashes when its temporary RX buffer cannot be allocated.
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=spi_device_transmit"
    "-Wl,--wrap=spi_device_polling_transmit"
    "-Wl,--wrap=sdmmc_read_sectors"
    "-Wl,--wrap=sdmmc_write_sectors")
