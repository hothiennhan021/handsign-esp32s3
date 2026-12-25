#pragma once
/*
 * Plays the character clips straight from the microSD card through any PCM sink (I2S / MAX98357A).
 *
 * Card layout is the same as for the DFPlayer (see README):
 *     /01/NNN_*.mp3   Vietnamese      /02/NNN_*.mp3   English
 * A file is found by the first three digits of its name, so 001_A.mp3, 001.mp3 or the FAT short
 * name 001_A~1.MP3 all match track 1. MP3 (any rate, mono or stereo) and 16-bit PCM WAV work.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SD_AUDIO_MOUNT_POINT "/sdcard"

typedef struct {
    int clk_pin;    /* on-board slot of the ESP32-S3 WROOM CAM board: 39 */
    int cmd_pin;    /* 38 */
    int d0_pin;     /* 40 (1-bit SD mode) */
} sd_audio_config_t;

/*
 * Receives decoded audio: mono 16-bit samples at sample_rate Hz.
 * Return an error to stop playback.
 */
typedef esp_err_t (*sd_audio_sink_t)(const int16_t *pcm, size_t samples, int sample_rate, void *ctx);

esp_err_t sd_audio_mount(const sd_audio_config_t *cfg);
void      sd_audio_unmount(void);
bool      sd_audio_mounted(void);

/* Prints card name, type, speed and size to the log. */
void      sd_audio_print_card_info(void);

/* Number of .mp3/.wav files in folder (1..99), or -1 if the folder does not exist. */
int       sd_audio_count(uint8_t folder);

/* Full path of a track: ESP_ERR_NOT_FOUND if no file starts with its three digits. */
esp_err_t sd_audio_find(uint8_t folder, uint16_t track, char *path, size_t len);

/* Decode a whole file into the sink (blocks until the end of the clip). */
esp_err_t sd_audio_play_file(const char *path, sd_audio_sink_t sink, void *ctx);
esp_err_t sd_audio_play(uint8_t folder, uint16_t track, sd_audio_sink_t sink, void *ctx);

#ifdef __cplusplus
}
#endif
