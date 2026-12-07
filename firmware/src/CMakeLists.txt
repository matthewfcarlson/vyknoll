idf_component_register(
    SRCS "main.cpp" "receivers.cpp" "storage.cpp" "player.cpp" "console.cpp"
    PRIV_REQUIRES airplay_sender audio_decode esp_wifi esp_netif esp_event esp_timer
                  nvs_flash fatfs sdmmc esp_driver_sdspi esp_driver_spi esp_driver_usb_serial_jtag)
