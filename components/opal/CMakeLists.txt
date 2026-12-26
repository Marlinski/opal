# ESP-IDF component. The host test build lists the portable sources itself (tests/host).
idf_component_register(
    SRCS src/opal_core.c src/opal_selftest.c src/opal_crypto_psa.c port/esp/opal_esp.c port/esp/opal_esp_range.c
    INCLUDE_DIRS include port/esp
    PRIV_INCLUDE_DIRS src
    REQUIRES esp_wifi
    PRIV_REQUIRES nvs_flash mbedtls esp_timer esp_netif esp_event)
