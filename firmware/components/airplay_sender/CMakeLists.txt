idf_component_register(
    SRCS "src/airplay_sender.c" "src/ap_conn.c" "src/ap_crypto.c" "src/bplist.c"
         "src/srp_client.c" "src/tlv8.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    PRIV_REQUIRES alac_enc mbedtls esp_hw_support lwip log)
