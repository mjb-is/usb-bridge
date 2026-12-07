idf_component_register(SRCS "main.c" "wifi_mgr.c" "eth_mgr.c" "ha_mqtt.c" "indicator.c" "coproc.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES ubnode ubproto ubpair ubfake ubusbhost ubtusb ubweb
                                     nvs_flash esp_wifi esp_netif esp_event esp_timer vfs log
                                     app_update esp_app_format esp_driver_rmt esp_driver_gpio esp_driver_spi
                                     esp_eth mdns lwip mqtt json esp-tls mbedtls)
