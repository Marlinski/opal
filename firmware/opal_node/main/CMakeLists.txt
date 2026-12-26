idf_component_register(SRCS main.c hci.c settings.c
                       PRIV_REQUIRES opal console nvs_flash esp_hw_support esp_timer esp_app_format esp_driver_usb_serial_jtag esp_hal_usb app_update esp_partition mbedtls log)
