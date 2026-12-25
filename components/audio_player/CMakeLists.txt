# Non-blocking I2S player: tone sequences and MP3/WAV files (through sd_audio).
idf_component_register(SRCS "audio_player.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_common
                       PRIV_REQUIRES esp_driver_i2s esp_timer sd_audio)
