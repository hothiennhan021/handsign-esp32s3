idf_component_register(SRCS "st7735.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_driver_spi
                       PRIV_REQUIRES esp_lcd esp_driver_gpio)
