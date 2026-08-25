idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES bt nvs_flash json mbedtls esp_timer led_strip esp_driver_uart
)
