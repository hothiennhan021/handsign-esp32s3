/*
 * SD card + MAX98357A hardware test (ESP32-S3 WROOM N16R8 CAM board).
 *
 * Reads the character clips from the on-board microSD slot and plays them on the speaker:
 *   1. sd mount      - the card answers and has a FAT32 file system
 *   2. folder 01/02  - the folders exist and hold AUDIO_TRACK_COUNT clips
 *   3. track files   - every track 001..051 has a file NNN_*.mp3 (or .wav) in folder 01
 *   4. i2s init      - the MAX98357A output starts
 *   5. play 01 (02)  - every clip decodes and plays; listen and compare with the log
 * Press BOOT afterwards to play folder 01 again.
 *
 * Pins: idf.py menuconfig -> "SD Audio Hardware Test".
 */
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "audio_tracks.h"
#include "sd_audio.h"

static const char *TAG = "hw_test";

#define BOOT_GPIO GPIO_NUM_0
#define VOLUME    (CONFIG_HWT_VOLUME_PCT / 100.0f)

typedef enum { R_PASS, R_FAIL, R_WARN, R_SKIP } result_t;
static const char *const RESULT_STR[] = { "PASS", "FAIL", "WARN", "SKIP" };

#define MAX_RESULTS 12
static struct { const char *name; result_t r; char detail[110]; } s_res[MAX_RESULTS];
static int s_nres;

static void report(const char *name, result_t r, const char *fmt, ...)
{
    if (s_nres >= MAX_RESULTS) return;
    s_res[s_nres].name = name;
    s_res[s_nres].r = r;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_res[s_nres].detail, sizeof s_res[s_nres].detail, fmt, ap);
    va_end(ap);
    if (r == R_FAIL)      ESP_LOGE(TAG, "[%s] %s: %s", RESULT_STR[r], name, s_res[s_nres].detail);
    else if (r == R_WARN) ESP_LOGW(TAG, "[%s] %s: %s", RESULT_STR[r], name, s_res[s_nres].detail);
    else                  ESP_LOGI(TAG, "[%s] %s: %s", RESULT_STR[r], name, s_res[s_nres].detail);
    s_nres++;
}

/* Append " 012" to a list while it fits. */
static void list_add(char *list, size_t len, int track)
{
    size_t used = strlen(list);
    if (used + 5 < len) snprintf(list + used, len - used, " %03d", track);
}

/* ===================== I2S sink ===================== */

static i2s_chan_handle_t s_tx;
static int s_rate;

static esp_err_t i2s_start(int rate)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = CONFIG_HWT_I2S_BCLK,
            .ws   = CONFIG_HWT_I2S_WS,
            .dout = CONFIG_HWT_I2S_DOUT,
            .din  = I2S_GPIO_UNUSED,
        },
    };
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, NULL);
    if (err == ESP_OK) err = i2s_channel_init_std_mode(s_tx, &std_cfg);
    if (err == ESP_OK) err = i2s_channel_enable(s_tx);
    if (err == ESP_OK) s_rate = rate;
    return err;
}

static esp_err_t i2s_set_rate(int rate)
{
    if (rate == s_rate) return ESP_OK;
    i2s_channel_disable(s_tx);
    i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    esp_err_t err = i2s_channel_reconfig_std_clock(s_tx, &clk);
    i2s_channel_enable(s_tx);
    if (err == ESP_OK) s_rate = rate;
    return err;
}

static esp_err_t i2s_sink(const int16_t *pcm, size_t samples, int rate, void *ctx)
{
    static int16_t buf[1152];
    int64_t *played = ctx;
    esp_err_t err = i2s_set_rate(rate);
    if (err != ESP_OK) return err;
    while (samples > 0) {
        size_t k = samples < 1152 ? samples : 1152;
        for (size_t i = 0; i < k; i++) buf[i] = (int16_t)(pcm[i] * VOLUME);
        size_t written;
        err = i2s_channel_write(s_tx, buf, k * sizeof(int16_t), &written, pdMS_TO_TICKS(1000));
        if (err != ESP_OK) return err;
        if (played) *played += k;
        pcm += k;
        samples -= k;
    }
    return ESP_OK;
}

static void play_silence_ms(int ms)
{
    static const int16_t zero[256] = { 0 };
    int n = s_rate * ms / 1000;
    while (n > 0) {
        int k = n < 256 ? n : 256;
        size_t w;
        i2s_channel_write(s_tx, zero, k * sizeof(int16_t), &w, pdMS_TO_TICKS(1000));
        n -= k;
    }
}

/* ===================== tests ===================== */

static void list_dir(const char *path, int max)
{
    DIR *d = opendir(path);
    if (!d) { ESP_LOGW(TAG, "  %s: cannot open", path); return; }
    ESP_LOGI(TAG, "  %s:", path);
    struct dirent *e;
    int n = 0;
    while ((e = readdir(d)) != NULL) {
        if (n++ < max) ESP_LOGI(TAG, "    %s%s", e->d_name, e->d_type == DT_DIR ? "/" : "");
    }
    if (n > max) ESP_LOGI(TAG, "    ... %d entries in total", n);
    closedir(d);
}

static void test_folders(void)
{
    ESP_LOGI(TAG, "card content:");
    list_dir(SD_AUDIO_MOUNT_POINT, 20);
    list_dir(SD_AUDIO_MOUNT_POINT "/01", 6);

    static const char *const NAMES[] = { "", "folder 01 (vi)", "folder 02 (en)" };
    for (uint8_t folder = AUDIO_FOLDER_VI; folder <= AUDIO_FOLDER_EN; folder++) {
        int n = sd_audio_count(folder);
        result_t missing = folder == AUDIO_FOLDER_VI ? R_FAIL : R_WARN;
        if (n < 0)
            report(NAMES[folder], missing, "folder /%02u not found on the card", folder);
        else if (n == AUDIO_TRACK_COUNT)
            report(NAMES[folder], R_PASS, "%d clips", n);
        else if (n > AUDIO_TRACK_COUNT)
            report(NAMES[folder], R_WARN, "%d clips, expected %d (extra files)", n, AUDIO_TRACK_COUNT);
        else
            report(NAMES[folder], missing, "%d clips, expected %d", n, AUDIO_TRACK_COUNT);
    }
}

static void test_track_files(void)
{
    char path[300], missing[100] = "";
    int n_missing = 0;
    for (int t = 1; t <= AUDIO_TRACK_COUNT; t++) {
        if (sd_audio_find(AUDIO_FOLDER_VI, t, path, sizeof path) != ESP_OK) {
            list_add(missing, sizeof missing, t);
            n_missing++;
        }
    }
    if (n_missing == 0)
        report("track files", R_PASS, "001..%03d all present in /01", AUDIO_TRACK_COUNT);
    else
        report("track files", R_FAIL, "%d missing in /01:%s", n_missing, missing);
}

static void play_folder(uint8_t folder, const char *name, bool record)
{
    char path[300], failed[100] = "";
    int n_failed = 0;

    ESP_LOGI(TAG, ">> LISTEN: folder %02u, compare each clip with the log", folder);
    for (int t = 1; t <= AUDIO_TRACK_COUNT; t++) {
        if (sd_audio_find(folder, t, path, sizeof path) != ESP_OK) {
            ESP_LOGW(TAG, "  %03d  (no file)", t);
            list_add(failed, sizeof failed, t);
            n_failed++;
            continue;
        }
        int64_t samples = 0;
        int64_t t0 = esp_timer_get_time();
        esp_err_t err = sd_audio_play_file(path, i2s_sink, &samples);
        int load_ms = (int)((esp_timer_get_time() - t0) / 1000);
        int clip_ms = s_rate ? (int)(samples * 1000 / s_rate) : 0;
        if (err != ESP_OK || samples == 0) {
            ESP_LOGW(TAG, "  %03d  %s  FAILED: %s", t, path + strlen(SD_AUDIO_MOUNT_POINT),
                     esp_err_to_name(err));
            list_add(failed, sizeof failed, t);
            n_failed++;
        } else {
            ESP_LOGI(TAG, "  %03d  %-34s %5d ms @ %d Hz (took %d ms)", t,
                     path + strlen(SD_AUDIO_MOUNT_POINT), clip_ms, s_rate, load_ms);
        }
        play_silence_ms(250);
    }
    if (!record) return;
    if (n_failed == 0)
        report(name, R_PASS, "%d/%d clips decoded and played", AUDIO_TRACK_COUNT, AUDIO_TRACK_COUNT);
    else
        report(name, R_FAIL, "%d failed:%s", n_failed, failed);
}

static void print_summary(void)
{
    int fails = 0;
    printf("\n================== SD card + MAX98357A test ==================\n");
    printf("SD  CLK=%d CMD=%d D0=%d   I2S  BCLK=%d LRC=%d DIN=%d   volume %d %%\n",
           CONFIG_HWT_SD_CLK, CONFIG_HWT_SD_CMD, CONFIG_HWT_SD_D0,
           CONFIG_HWT_I2S_BCLK, CONFIG_HWT_I2S_WS, CONFIG_HWT_I2S_DOUT, CONFIG_HWT_VOLUME_PCT);
    printf("--------------------------------------------------------------\n");
    for (int i = 0; i < s_nres; i++) {
        printf("%-4s  %-15s %s\n", RESULT_STR[s_res[i].r], s_res[i].name, s_res[i].detail);
        if (s_res[i].r == R_FAIL) fails++;
    }
    printf("--------------------------------------------------------------\n");
    printf("RESULT: %s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    printf("==============================================================\n\n");
}

void app_main(void)
{
    ESP_LOGI(TAG, "SD card + MAX98357A hardware test, %d tracks per folder", AUDIO_TRACK_COUNT);

    const sd_audio_config_t sd = {
        .clk_pin = CONFIG_HWT_SD_CLK, .cmd_pin = CONFIG_HWT_SD_CMD, .d0_pin = CONFIG_HWT_SD_D0,
    };
    esp_err_t err = sd_audio_mount(&sd);
    if (err != ESP_OK) {
        report("sd mount", R_FAIL, "%s: %s", esp_err_to_name(err),
               err == ESP_FAIL ? "not FAT32, format the card" : "no card, or card not seated");
        print_summary();
        return;
    }
    sd_audio_print_card_info();
    report("sd mount", R_PASS, "mounted at " SD_AUDIO_MOUNT_POINT);

    test_folders();
    test_track_files();

    err = i2s_start(44100);
    report("i2s init", err == ESP_OK ? R_PASS : R_FAIL, "%s", esp_err_to_name(err));
    if (err != ESP_OK) {
        print_summary();
        return;
    }

    play_folder(AUDIO_FOLDER_VI, "play 01 (vi)", true);
#if CONFIG_HWT_PLAY_FOLDER_EN
    play_folder(AUDIO_FOLDER_EN, "play 02 (en)", true);
#endif
    print_summary();

    const gpio_config_t g = { .pin_bit_mask = 1ULL << BOOT_GPIO, .mode = GPIO_MODE_INPUT,
                              .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&g);
    ESP_LOGI(TAG, "test done, press BOOT to play folder 01 again");
    int last = 1;
    for (;;) {
        int lvl = gpio_get_level(BOOT_GPIO);
        if (last == 1 && lvl == 0) play_folder(AUDIO_FOLDER_VI, "", false);
        last = lvl;
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}
