/*
 * MAX98357A hardware test (ESP32-S3 WROOM N16R8 CAM board).
 *
 * Automatic checks:
 *   1. pin config  - the three I2S pins are distinct and not used by flash, PSRAM, USB or UART0
 *   2. pin short   - BCLK, LRC and DIN are not shorted to each other (solder bridge, wrong jumper)
 *   3. i2s init    - the I2S channel starts on these pins
 *   4. i2s clock   - one second of audio takes one second to send (clock and DMA are running)
 * Listening checks (the result is what you hear):
 *   5. tone 440 Hz at 3 volume levels  -> three beeps, each louder than the previous one
 *   6. sweep 200 Hz -> 4 kHz            -> a smooth rising tone, no crackle or gaps
 *   7. beep pattern 1-2-3               -> the same beeps the main firmware uses
 * Press BOOT afterwards to play the listening part again.
 *
 * Pins: idf.py menuconfig -> "MAX98357A Hardware Test" (default BCLK 42, LRC 2, DIN 41).
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"

static const char *TAG = "hw_test";

#define PIN_BCLK  CONFIG_HWT_I2S_BCLK
#define PIN_WS    CONFIG_HWT_I2S_WS
#define PIN_DOUT  CONFIG_HWT_I2S_DOUT
#define RATE      CONFIG_HWT_SAMPLE_RATE
#define VOL_MAX   (CONFIG_HWT_VOLUME_PCT / 100.0f)
#define BOOT_GPIO GPIO_NUM_0
#define CHUNK     256

typedef enum { R_PASS, R_FAIL, R_WARN, R_LISTEN } result_t;
static const char *const RESULT_STR[] = { "PASS", "FAIL", "WARN", "EAR " };

#define MAX_RESULTS 12
static struct { const char *name; result_t r; char detail[100]; } s_res[MAX_RESULTS];
static int s_nres;
static i2s_chan_handle_t s_tx;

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

/* ---------- 1. pin config ---------- */

static const char *pin_reserved(int p)
{
    if (p >= 26 && p <= 32) return "SPI flash";
    if (p >= 33 && p <= 37) return "octal PSRAM";
    if (p == 19 || p == 20) return "USB D-/D+";
    if (p == 43 || p == 44) return "UART0 (log console)";
    if (p == 38 || p == 39 || p == 40) return "on-board SD card slot";
    if (p == 48) return "on-board WS2812 LED";
    switch (p) {   /* camera of the ESP32-S3 WROOM CAM board (ESP-S3-EYE pinout) */
    case 4: case 5: case 6: case 7: case 8: case 9: case 10: case 11:
    case 12: case 13: case 15: case 16: case 17: case 18: return "camera";
    }
    return NULL;
}

static void test_pin_config(void)
{
    const int pins[3] = { PIN_BCLK, PIN_WS, PIN_DOUT };
    static const char *const names[3] = { "BCLK", "LRC", "DIN" };

    for (int i = 0; i < 3; i++)
        for (int j = i + 1; j < 3; j++)
            if (pins[i] == pins[j]) {
                report("pin config", R_FAIL, "%s and %s are both GPIO%d (DIN is normally GPIO41)",
                       names[i], names[j], pins[i]);
                return;
            }
    for (int i = 0; i < 3; i++) {
        const char *why = pin_reserved(pins[i]);
        if (why) {
            report("pin config", R_FAIL, "%s = GPIO%d is used by %s", names[i], pins[i], why);
            return;
        }
    }
    for (int i = 0; i < 3; i++) {
        if (pins[i] == 0 || pins[i] == 3 || pins[i] == 45 || pins[i] == 46) {
            report("pin config", R_WARN, "%s = GPIO%d is a strapping pin", names[i], pins[i]);
            return;
        }
    }
    if (PIN_WS == 2 || PIN_BCLK == 2 || PIN_DOUT == 2)
        report("pin config", R_PASS, "BCLK=%d LRC=%d DIN=%d (GPIO2 also drives the on-board LED, "
               "it glows while sound plays)", PIN_BCLK, PIN_WS, PIN_DOUT);
    else
        report("pin config", R_PASS, "BCLK=%d LRC=%d DIN=%d", PIN_BCLK, PIN_WS, PIN_DOUT);
}

/* ---------- 2. pin short ---------- */

/* true if 'in' follows 'out' both when driven HIGH (with pull-down) and LOW (with pull-up). */
static bool pins_shorted(int out, int in)
{
    gpio_reset_pin(out);
    gpio_reset_pin(in);
    gpio_set_direction(out, GPIO_MODE_OUTPUT);
    gpio_set_direction(in, GPIO_MODE_INPUT);

    gpio_set_pull_mode(in, GPIO_PULLDOWN_ONLY);
    gpio_set_level(out, 1);
    esp_rom_delay_us(50);
    int high = gpio_get_level(in);

    gpio_set_pull_mode(in, GPIO_PULLUP_ONLY);
    gpio_set_level(out, 0);
    esp_rom_delay_us(50);
    int low = gpio_get_level(in);

    gpio_reset_pin(out);
    gpio_reset_pin(in);
    return high == 1 && low == 0;
}

static void test_pin_short(void)
{
    const int pins[3] = { PIN_BCLK, PIN_WS, PIN_DOUT };
    static const char *const names[3] = { "BCLK", "LRC", "DIN" };
    if (pins[0] == pins[1] || pins[0] == pins[2] || pins[1] == pins[2]) {
        report("pin short", R_FAIL, "skipped: pins are not distinct");
        return;
    }
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            if (i != j && pins_shorted(pins[i], pins[j])) {
                report("pin short", R_FAIL, "%s (GPIO%d) is shorted to %s (GPIO%d)",
                       names[i], pins[i], names[j], pins[j]);
                return;
            }
    report("pin short", R_PASS, "no short between BCLK, LRC and DIN");
}

/* ---------- 3. i2s init ---------- */

static esp_err_t i2s_start(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;                   /* send silence when the buffer runs empty */
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = PIN_BCLK,
            .ws   = PIN_WS,
            .dout = PIN_DOUT,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, NULL);
    if (err != ESP_OK) return err;
    err = i2s_channel_init_std_mode(s_tx, &std_cfg);
    if (err == ESP_OK) err = i2s_channel_enable(s_tx);
    if (err != ESP_OK) {
        i2s_del_channel(s_tx);
        s_tx = NULL;
    }
    return err;
}

/* ---------- audio helpers ---------- */

static esp_err_t write_samples(const int16_t *buf, size_t n)
{
    size_t written = 0;
    return i2s_channel_write(s_tx, buf, n * sizeof(int16_t), &written, pdMS_TO_TICKS(1000));
}

static void play_silence(int ms)
{
    static const int16_t zero[CHUNK] = { 0 };
    int n = RATE * ms / 1000;
    while (n > 0) {
        int k = n < CHUNK ? n : CHUNK;
        write_samples(zero, k);
        n -= k;
    }
}

/* Sine tone from f0 to f1 Hz (f0 == f1 for a fixed tone), 10 ms fade in/out to avoid clicks. */
static void play_tone(float f0, float f1, int ms, float vol)
{
    int16_t buf[CHUNK];
    const int total = RATE * ms / 1000;
    const int fade = RATE / 100;
    float phase = 0;
    for (int i = 0; i < total;) {
        int k = 0;
        for (; k < CHUNK && i < total; k++, i++) {
            float f = f0 + (f1 - f0) * i / total;
            float env = 1.0f;
            if (i < fade) env = (float)i / fade;
            else if (i > total - fade) env = (float)(total - i) / fade;
            buf[k] = (int16_t)(32767.0f * vol * env * sinf(phase));
            phase += 2.0f * (float)M_PI * f / RATE;
            if (phase > 2.0f * (float)M_PI) phase -= 2.0f * (float)M_PI;
        }
        write_samples(buf, k);
    }
}

/* ---------- 4. i2s clock ---------- */

static void test_i2s_clock(void)
{
    play_silence(200);                            /* fill the DMA buffers first */
    int64_t t0 = esp_timer_get_time();
    play_silence(1000);
    int ms = (int)((esp_timer_get_time() - t0) / 1000);
    if (ms >= 900 && ms <= 1100)
        report("i2s clock", R_PASS, "1000 ms of audio sent in %d ms at %d Hz", ms, RATE);
    else
        report("i2s clock", R_FAIL, "1000 ms of audio sent in %d ms (expected ~1000)", ms);
}

/* ---------- 5-7. listening ---------- */

static void listening_tests(bool record)
{
    static const float levels[3] = { 0.25f, 0.5f, 1.0f };

    ESP_LOGI(TAG, ">> LISTEN: 440 Hz at 3 volume levels, each one louder");
    for (int i = 0; i < 3; i++) {
        ESP_LOGI(TAG, "   level %d/3 (%d %% of full scale)", i + 1, (int)(levels[i] * VOL_MAX * 100));
        play_tone(440, 440, 700, levels[i] * VOL_MAX);
        play_silence(400);
    }
    if (record) report("tone 440 Hz", R_LISTEN, "3 beeps, each louder than the previous one");

    ESP_LOGI(TAG, ">> LISTEN: sweep 200 Hz -> 4000 Hz");
    play_tone(200, 4000, 3000, 0.5f * VOL_MAX);
    play_silence(500);
    if (record) report("sweep", R_LISTEN, "smooth rising tone, no crackle, no gap");

    ESP_LOGI(TAG, ">> LISTEN: beep pattern 1, 2, 3");
    for (int n = 1; n <= 3; n++) {
        for (int i = 0; i < n; i++) {
            play_tone(1500, 1500, 80, 0.5f * VOL_MAX);
            play_silence(80);
        }
        play_silence(500);
    }
    if (record) report("beep pattern", R_LISTEN, "1 beep, pause, 2 beeps, pause, 3 beeps");
}

static void print_summary(void)
{
    int fails = 0;
    printf("\n===================== MAX98357A hardware test ====================\n");
    printf("BCLK=GPIO%d  LRC=GPIO%d  DIN=GPIO%d  %d Hz  max volume %d %%\n",
           PIN_BCLK, PIN_WS, PIN_DOUT, RATE, CONFIG_HWT_VOLUME_PCT);
    printf("------------------------------------------------------------------\n");
    for (int i = 0; i < s_nres; i++) {
        printf("%-4s  %-13s %s\n", RESULT_STR[s_res[i].r], s_res[i].name, s_res[i].detail);
        if (s_res[i].r == R_FAIL) fails++;
    }
    printf("------------------------------------------------------------------\n");
    printf("RESULT: %s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    printf("EAR lines: check that you heard exactly what is described.\n");
    printf("No sound at all but every line PASS: check VIN/GND, SD_MODE not tied to GND,\n");
    printf("and that DIN really goes to GPIO%d and BCLK to GPIO%d.\n", PIN_DOUT, PIN_BCLK);
    printf("==================================================================\n\n");
}

void app_main(void)
{
    ESP_LOGI(TAG, "MAX98357A hardware test");

    test_pin_config();
    test_pin_short();

    esp_err_t err = i2s_start();
    report("i2s init", err == ESP_OK ? R_PASS : R_FAIL, "%s", esp_err_to_name(err));
    if (err != ESP_OK) {
        print_summary();
        return;
    }

    test_i2s_clock();
    listening_tests(true);
    print_summary();

    const gpio_config_t g = { .pin_bit_mask = 1ULL << BOOT_GPIO, .mode = GPIO_MODE_INPUT,
                              .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&g);
    ESP_LOGI(TAG, "test done, press BOOT to play the listening part again");
    int last = 1;
    for (;;) {
        int lvl = gpio_get_level(BOOT_GPIO);
        if (last == 1 && lvl == 0) listening_tests(false);
        last = lvl;
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}
