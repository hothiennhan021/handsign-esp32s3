#pragma once
/*
 * Non-blocking audio player for an I2S amplifier (MAX98357A or any mono 16-bit I2S DAC).
 *
 * A task owns the I2S channel and plays requests from a queue, one after another:
 *   - tone sequences (square-wave beeps and pauses), generated at 16 kHz
 *   - audio files (MP3 or 16-bit WAV, through components/sd_audio), at their own sample rate
 * Every call returns at once, so the caller (inference loop, event handlers) is never slowed.
 *
 *     const audio_player_config_t cfg = AUDIO_PLAYER_DEFAULT_CONFIG(42, 2, 41);
 *     audio_player_init(&cfg);
 *     static const audio_tone_t beep[] = { {2000, 70}, {0, 60} };
 *     audio_player_tones(beep, 2);
 *     audio_player_file("/sdcard/01/001_A.mp3");
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_PLAYER_MAX_TONES 8    /* tones in one sequence */
#define AUDIO_PLAYER_MAX_PATH  64   /* file path length, including the terminating 0 */

typedef struct {
    uint16_t freq_hz;   /* 0 = silence */
    uint16_t ms;
} audio_tone_t;

typedef struct {
    int bclk_pin;
    int ws_pin;             /* LRC on the MAX98357A */
    int dout_pin;           /* DIN on the MAX98357A */
    int volume_pct;         /* file playback volume, 1..100 */
    int tone_amplitude;     /* square-wave amplitude, 1..32767 */
    size_t queue_len;       /* requests waiting to be played */
    int task_core;          /* core of the playback task (0 or 1) */
    int task_priority;      /* keep it above every CPU-heavy task on the same core (inference) */
    uint32_t task_stack;    /* the MP3 decoder runs in this task: >= 6 KB */
    uint32_t dma_desc_num;  /* DMA buffering = dma_desc_num * dma_frame_num samples. It must cover */
    uint32_t dma_frame_num; /* the longest delay of the task, or silence is inserted (stutter) */
} audio_player_config_t;

/* 8 x 480 = 3840 samples of buffering: 160 ms at 24 kHz, 240 ms at 16 kHz */
#define AUDIO_PLAYER_DEFAULT_CONFIG(bclk, ws, dout) {                          \
    .bclk_pin = (bclk), .ws_pin = (ws), .dout_pin = (dout),                    \
    .volume_pct = 50, .tone_amplitude = 4000, .queue_len = 8,                  \
    .task_core = 0, .task_priority = 10, .task_stack = 8192,                   \
    .dma_desc_num = 8, .dma_frame_num = 480,                                   \
}

/*
 * Starts the I2S output and the playback task. Also checks that the I2S clock runs (300 ms of
 * silence must take about 300 ms to send). The amplifier itself gives no feedback, so a wiring
 * fault between the ESP32 and the MAX98357A cannot be detected: listen to the startup beep.
 */
esp_err_t audio_player_init(const audio_player_config_t *cfg);
bool      audio_player_ready(void);

/* Queue a tone sequence (n <= AUDIO_PLAYER_MAX_TONES). ESP_ERR_TIMEOUT if the queue is full. */
esp_err_t audio_player_tones(const audio_tone_t *seq, size_t n);

/* Queue a file (path is copied). The file is decoded when its turn comes. */
esp_err_t audio_player_file(const char *path);

/* Silence appended after every file so that consecutive clips do not run together (default 120). */
void      audio_player_set_file_gap(uint16_t ms);
void      audio_player_set_volume(int pct);

/* Waits until every queued request has been played. ESP_ERR_TIMEOUT if not done in time. */
esp_err_t audio_player_wait_idle(uint32_t timeout_ms);

/* DMA underruns while files were playing, since boot: the task came too late and the DMA sent
 * silence in the middle of a clip (audible stutter). Should stay 0. */
uint32_t  audio_player_underruns(void);

#ifdef __cplusplus
}
#endif
