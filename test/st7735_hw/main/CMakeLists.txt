idf_component_register(SRCS "st7735_hw_test.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES st7735 esp_driver_gpio esp_driver_uart esp_timer)
