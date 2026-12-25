idf_component_register(SRCS "max98357a_hw_test.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES esp_driver_i2s esp_driver_gpio esp_timer)
