idf_component_register(SRCS "ubweb.c" "ub_dns.c" "ub_pwhash.c"
                       INCLUDE_DIRS "include"
                       EMBED_TXTFILES "page.html"
                       REQUIRES ubnode
                       PRIV_REQUIRES ubpair ubproto mbedtls esp_http_server esp_https_server esp_wifi esp_netif esp_timer
                                     app_update esp_app_format nvs_flash json lwip pthread)
