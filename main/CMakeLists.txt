idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_lcd
        esp_eth
        esp_netif
        esp_event
        driver
        lwip
        freertos
        log
        esp_adc
        esp_timer
)
