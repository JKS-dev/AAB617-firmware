idf_component_register(
    SRCS 
        "main.c"
        "wifi_manager.c"
                    
    INCLUDE_DIRS "."

    EMBED_TXTFILES "index.html"

    PRIV_REQUIRES esp_wifi esp_event esp_netif nvs_flash esp_http_server esp_driver_gpio esp_timer
    REQUIRES
        esp_wifi
        esp_event
        esp_netif
        esp_http_server
        nvs_flash
        driver
        protocol_examples_common
    
)