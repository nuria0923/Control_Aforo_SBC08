idf_component_register(SRCS "main.c" "link.c"
                       INCLUDE_DIRS "."
                       REQUIRES driver esp_timer esp_wifi esp_netif esp_event nvs_flash esp_http_server edge_ai)