idf_component_register(SRCS "main.cpp" "receivers.cpp"
                       PRIV_REQUIRES airplay_sender esp_wifi esp_netif esp_event nvs_flash)
