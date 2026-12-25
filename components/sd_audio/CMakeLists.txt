idf_component_register(SRCS "sd_audio.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_common
                       PRIV_REQUIRES fatfs sdmmc esp_driver_sdmmc vfs chmorgan__esp-libhelix-mp3)
