idf_component_register(SRCS "ssd1677_compat.c" "ssd1677_sticky.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_gpio esp_driver_spi esp_timer seeed_epaper debug_logging)
