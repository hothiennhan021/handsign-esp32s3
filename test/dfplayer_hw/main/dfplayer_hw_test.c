/*
 * DFPlayer Mini hardware test.
 *
 * Checks, in order: UART link (ESP32-S3 <-> DFPlayer), SD card detected, number of files on the
 * card and in folders 01/02, volume read back, BUSY pin, then plays every track so the speaker
 * and each MP3 file can be checked by ear. Each step prints PASS / FAIL / WARN / SKIP and a
 * summary is printed at the end. After the test, pressing BOOT plays "san sang" again.
 *
 * Pins and options: idf.py menuconfig -> "DFPlayer Hardware Test".
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "dfplayer.h"

static const char *TAG = "hw_test";

#define BOOT_GPIO        GPIO_NUM_0
#define BUSY_LOW_WAIT_MS 800     /* BUSY goes LOW ~100-300 ms after the play command */
#define BUSY_MAX_PLAY_MS 4000    /* longest clip is ~1.5 s */
#define QUERY_TIMEOUT_MS 500
#define EXPECTED_FILES   AUDIO_TRACK_COUNT

typedef enum { R_PASS, R_FAIL, R_WARN, R_SKIP } result_t;
static const char *const RESULT_STR[] = { "PASS", "FAIL", "WARN", "SKIP" };

#define MAX_RESULTS 16
static struct { const char *name; result_t r; char detail[96]; } s_res[MAX_RESULTS];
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
    if (r == R_FAIL) ESP_LOGE(TAG, "[%s] %s: %s", RESULT_STR[r], name, s_res[s_nres].detail);
    else if (r == R_WARN) ESP_LOGW(TAG, "[%s] %s: %s", RESULT_STR[r], name, s_res[s_nres].detail);
    else ESP_LOGI(TAG, "[%s] %s: %s", RESULT_STR[r], name, s_res[s_nres].detail);
    s_nres++;
}

static const char *df_error_str(uint16_t code)
{
    switch (code) {
    case 1:  return "module busy (still reading card)";
    case 2:  return "module in sleep mode";
    case 3:  return "serial receive error";
    case 4:  return "checksum error";
    case 5:  return "track out of range";
    case 6:  return "track not found";
    case 7:  return "insertion error";
    case 8:  return "SD card read error";
    case 10: return "entered sleep";
    default: return "unknown error";
    }
}

/* Query with a few retries: the module ignores commands while it is (re)indexing the card. */
static esp_err_t query(uint8_t cmd, uint16_t param, uint16_t *out)
{
    esp_err_t err = ESP_ERR_TIMEOUT;
    for (int i = 0; i < 3; i++) {
        err = dfplayer_query(cmd, param, out, QUERY_TIMEOUT_MS);
        if (err == ESP_OK || err == ESP_ERR_NOT_SUPPORTED) break;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    return err;
}

static bool busy_wired(void) { return CONFIG_HWT_BUSY_PIN >= 0; }
static bool rx_wired(void)   { return CONFIG_HWT_RX_PIN >= 0; }

/* Human-readable name of a track, matching tools/tracks.csv. */
static void track_label(audio_track_t t, char *buf, size_t len)
{
    static const char CHARS[] = "ABCDEFGHIKLMNOPQRSTUVWXY0123456789";
    for (const char *c = CHARS; *c; c++) {
        if (audio_track_from_char(*c) == t) { snprintf(buf, len, "'%c'", *c); return; }
    }
    const char *s;
    switch (t) {
    case AUDIO_CONFIRM:    s = "XAC_NHAN";    break;
    case AUDIO_DELETE:     s = "XOA";         break;
    case AUDIO_SPACE:      s = "KHOANG_TRANG"; break;
    case AUDIO_A_BREVE:    s = "A_BREVE (Ă)"; break;
    case AUDIO_A_CIRC:     s = "A_CIRC (Â)";  break;
    case AUDIO_E_CIRC:     s = "E_CIRC (Ê)";  break;
    case AUDIO_O_CIRC:     s = "O_CIRC (Ô)";  break;
    case AUDIO_O_HORN:     s = "O_HORN (Ơ)";  break;
    case AUDIO_U_HORN:     s = "U_HORN (Ư)";  break;
    case AUDIO_D_STROKE:   s = "D_STROKE (Đ)"; break;
    case AUDIO_TONE_SAC:   s = "DAU_SAC";     break;
    case AUDIO_TONE_HUYEN: s = "DAU_HUYEN";   break;
    case AUDIO_TONE_HOI:   s = "DAU_HOI";     break;
    case AUDIO_TONE_NGA:   s = "DAU_NGA";     break;
    case AUDIO_TONE_NANG:  s = "DAU_NANG";    break;
    case AUDIO_SYS_READY:  s = "SAN_SANG";    break;
    case AUDIO_SYS_ERROR:  s = "KHONG_NHAN_RA"; break;
    default:               s = "?";           break;
    }
    snprintf(buf, len, "%s", s);
}

/*
 * Queue one track and follow the BUSY pin. Returns the play time in ms, 0 if BUSY never went
 * LOW (file missing or not playable), -1 if BUSY stayed LOW too long, or -2 if BUSY is not wired.
 */
static int play_and_wait(audio_track_t t)
{
    while (dfplayer_say(t) == ESP_ERR_TIMEOUT) vTaskDelay(pdMS_TO_TICKS(50));
    if (!busy_wired()) {
        vTaskDelay(pdMS_TO_TICKS(1800));
        return -2;
    }
    TickType_t t0 = xTaskGetTickCount();
    while (!dfplayer_is_busy()) {
        if (xTaskGetTickCount() - t0 > pdMS_TO_TICKS(BUSY_LOW_WAIT_MS)) {
            vTaskDelay(pdMS_TO_TICKS(300));      /* let the driver task finish its own wait */
            return 0;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    TickType_t t1 = xTaskGetTickCount();
    while (dfplayer_is_busy()) {
        if (xTaskGetTickCount() - t1 > pdMS_TO_TICKS(BUSY_MAX_PLAY_MS)) return -1;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    vTaskDelay(pdMS_TO_TICKS(150));              /* gap between clips, also covers driver delay */
    return (int)pdTICKS_TO_MS(xTaskGetTickCount() - t1);
}

static void test_link_and_card(void)
{
    uint16_t v = 0;
    esp_err_t err;

    if (!rx_wired()) {
        report("uart link", R_SKIP, "RX pin not wired (HWT_RX_PIN = -1)");
        return;
    }

    err = query(DFPLAYER_Q_STATUS, 0, &v);
    if (err == ESP_ERR_TIMEOUT) {
        report("uart link", R_FAIL, "no reply: check DFPlayer TX -> GPIO%d, TX/RX swap, 5V, GND",
               CONFIG_HWT_RX_PIN);
        return;                                  /* the other queries cannot work either */
    }
    if (err == ESP_FAIL) report("uart link", R_WARN, "replied with error %u: %s", v, df_error_str(v));
    else                 report("uart link", R_PASS, "status 0x%04X", v);

    err = query(DFPLAYER_Q_STORAGE, 0, &v);
    if (err == ESP_OK)
        report("sd card", (v & 0x02) ? R_PASS : R_FAIL, "online devices 0x%02X%s", v & 0xFF,
               (v & 0x02) ? "" : " (no TF card: insert card, FAT32, <= 32 GB)");
    else if (err == ESP_FAIL)
        report("sd card", R_FAIL, "error %u: %s", v, df_error_str(v));
    else
        report("sd card", R_WARN, "no reply to 0x3F (some clones do not support it)");

    err = query(DFPLAYER_Q_TF_FILES, 0, &v);
    if (err != ESP_OK)
        report("tf file count", R_WARN, "no answer (%s)", err == ESP_FAIL ? df_error_str(v) : "timeout");
    else if (v == 2 * EXPECTED_FILES)
        report("tf file count", R_PASS, "%u files", v);
    else if (v > 2 * EXPECTED_FILES)
        report("tf file count", R_WARN, "%u files, expected %u: extra files on the card", v, 2 * EXPECTED_FILES);
    else
        report("tf file count", R_FAIL, "%u files, expected %u", v, 2 * EXPECTED_FILES);

    static const char *const NAMES[] = { "", "folder 01 (vi)", "folder 02 (en)" };
    for (uint16_t folder = AUDIO_FOLDER_VI; folder <= AUDIO_FOLDER_EN; folder++) {
        err = query(DFPLAYER_Q_FOLDER_FILES, folder, &v);
        if (err == ESP_FAIL)
            report(NAMES[folder], R_FAIL, "error %u: %s (folder missing?)", v, df_error_str(v));
        else if (err != ESP_OK)
            report(NAMES[folder], R_WARN, "no reply to 0x4E");
        else
            report(NAMES[folder], v == EXPECTED_FILES ? R_PASS : R_FAIL, "%u files, expected %u",
                   v, EXPECTED_FILES);
    }

    err = query(DFPLAYER_Q_VOLUME, 0, &v);
    if (err == ESP_OK)
        report("volume", v == CONFIG_HWT_VOLUME ? R_PASS : R_FAIL, "read %u, set %u", v, CONFIG_HWT_VOLUME);
    else
        report("volume", R_WARN, "no reply to 0x43");
}

static void test_busy(void)
{
    if (!busy_wired()) {
        report("busy idle", R_SKIP, "BUSY pin not wired (HWT_BUSY_PIN = -1)");
        report("busy play", R_SKIP, "BUSY pin not wired");
        return;
    }

    vTaskDelay(pdMS_TO_TICKS(200));
    report("busy idle", dfplayer_is_busy() ? R_FAIL : R_PASS, "GPIO%d is %s while idle",
           CONFIG_HWT_BUSY_PIN, dfplayer_is_busy() ? "LOW (stuck or wrong pin)" : "HIGH");

    ESP_LOGI(TAG, "playing SAN_SANG, listen to the speaker...");
    int ms = play_and_wait(AUDIO_SYS_READY);
    if (ms > 0)       report("busy play", R_PASS, "BUSY LOW for %d ms", ms);
    else if (ms == 0) report("busy play", R_FAIL, "BUSY never went LOW: no file 050 in folder 01, or no sound");
    else              report("busy play", R_FAIL, "BUSY LOW for more than %d ms", BUSY_MAX_PLAY_MS);
}

static void test_play_folder(uint8_t folder, const char *name)
{
    char label[24];
    char missing[96] = "";
    int n_missing = 0;

    dfplayer_set_folder(folder);
    ESP_LOGI(TAG, "playing all %d tracks of folder %02u, check each one by ear", AUDIO_TRACK_COUNT, folder);
    for (int t = 1; t <= AUDIO_TRACK_COUNT; t++) {
        track_label((audio_track_t)t, label, sizeof label);
        ESP_LOGI(TAG, "  %02u/%03d  %s", folder, t, label);
        int ms = play_and_wait((audio_track_t)t);
        if (ms == 0 || ms == -1) {
            ESP_LOGW(TAG, "  %02u/%03d  %s", folder, t, ms == 0 ? "NOT PLAYED" : "TOO LONG");
            if (strlen(missing) < sizeof missing - 6) {
                char num[6];
                snprintf(num, sizeof num, " %03d", t);
                strcat(missing, num);
            }
            n_missing++;
        }
    }
    dfplayer_set_folder(AUDIO_FOLDER_VI);

    if (!busy_wired())
        report(name, R_WARN, "BUSY not wired: result must be checked by ear");
    else if (n_missing == 0)
        report(name, R_PASS, "%d/%d tracks played", AUDIO_TRACK_COUNT, AUDIO_TRACK_COUNT);
    else
        report(name, R_FAIL, "%d not played:%s", n_missing, missing);
}

static void print_summary(void)
{
    int fails = 0;
    printf("\n===================== DFPlayer hardware test =====================\n");
    printf("UART%d  TX=GPIO%d  RX=GPIO%d  BUSY=GPIO%d  volume=%d\n", CONFIG_HWT_UART_NUM,
           CONFIG_HWT_TX_PIN, CONFIG_HWT_RX_PIN, CONFIG_HWT_BUSY_PIN, CONFIG_HWT_VOLUME);
    printf("------------------------------------------------------------------\n");
    for (int i = 0; i < s_nres; i++) {
        printf("%-4s  %-16s %s\n", RESULT_STR[s_res[i].r], s_res[i].name, s_res[i].detail);
        if (s_res[i].r == R_FAIL) fails++;
    }
    printf("------------------------------------------------------------------\n");
    printf("RESULT: %s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    printf("==================================================================\n\n");
}

void app_main(void)
{
    ESP_LOGI(TAG, "DFPlayer hardware test, %d tracks per folder", AUDIO_TRACK_COUNT);

    const dfplayer_config_t cfg = {
        .uart_num  = (uart_port_t)CONFIG_HWT_UART_NUM,
        .tx_pin    = (gpio_num_t)CONFIG_HWT_TX_PIN,
        .rx_pin    = (gpio_num_t)CONFIG_HWT_RX_PIN,
        .busy_pin  = (gpio_num_t)CONFIG_HWT_BUSY_PIN,
        .volume    = CONFIG_HWT_VOLUME,
        .folder    = AUDIO_FOLDER_VI,
        .queue_len = 4,
    };
    esp_err_t err = dfplayer_init(&cfg);
    report("driver init", err == ESP_OK ? R_PASS : R_FAIL, "%s", esp_err_to_name(err));
    if (err != ESP_OK) {
        print_summary();
        return;
    }

    test_link_and_card();
    test_busy();
#if CONFIG_HWT_PLAY_ALL_VI
    test_play_folder(AUDIO_FOLDER_VI, "play folder 01");
#endif
#if CONFIG_HWT_PLAY_ALL_EN
    test_play_folder(AUDIO_FOLDER_EN, "play folder 02");
#endif
    print_summary();

    /* Manual check: BOOT replays "san sang" (useful to tune volume or check wiring by hand). */
    const gpio_config_t g = { .pin_bit_mask = 1ULL << BOOT_GPIO, .mode = GPIO_MODE_INPUT,
                              .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&g);
    ESP_LOGI(TAG, "test done, press BOOT to play SAN_SANG again");
    int last = 1;
    for (;;) {
        int lvl = gpio_get_level(BOOT_GPIO);
        if (last == 1 && lvl == 0) dfplayer_say(AUDIO_SYS_READY);
        last = lvl;
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}
