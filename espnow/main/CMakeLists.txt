idf_component_register(
    SRCS "gateway_main.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_wifi          # WiFi + ESP-NOW (esp_now.h)
        esp_netif
        esp_event
        nvs_flash
        driver            # UART
)
