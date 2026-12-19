idf_component_register(SRCS "main.c" "tb.c" "link.c" "iqs333.c" "oled.c"
                       INCLUDE_DIRS "."
                       REQUIRES driver esp_timer esp_wifi esp_netif esp_event esp_http_server
                                esp_http_client mqtt json nvs_flash lwip)
