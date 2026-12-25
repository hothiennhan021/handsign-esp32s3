idf_component_register(SRCS "lcd_view.c"
                       INCLUDE_DIRS "include"
                       REQUIRES st7735
                       PRIV_REQUIRES esp_timer espressif__esp_jpeg)
