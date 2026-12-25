idf_component_register(SRCS "sd_audio_hw_test.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES sd_audio audio_tracks esp_driver_i2s esp_driver_gpio esp_timer)
