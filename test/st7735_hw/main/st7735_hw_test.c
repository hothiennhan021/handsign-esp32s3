/*
 * ST7735S 1.8" 128x160 SPI TFT hardware test (ESP32-S3 WROOM CAM board).
 *
 * The module has no MISO: nothing can be read back, so the picture checks are done by eye.
 * The log says what each step should look like and which setting fixes what you see.
 *   1. init        - SPI bus and panel IO start, the init sequence is accepted by the SPI driver
 *   2. fill R/G/B/W - solid colors: checks wiring, RGB/BGR order and inversion
 *   3. frame       - 1-px border, colored corners, arrow: checks rotation and RAM offset
 *   4. bars        - color bars and ramps: checks byte order (ramps must be smooth)
 *   5. speed       - full frames sent in 16-row strips through 2 DMA buffers, as the camera
 *                    preview will do; frames per second against the SPI wire limit
 * Afterwards: BOOT shows the next pattern; the monitor takes tuning commands (type "help").
 *
 * Wiring and defaults: idf.py menuconfig -> "ST7735 Hardware Test".
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "st7735.h"

static const char *TAG = "hw_test";

#define BOOT_GPIO   GPIO_NUM_0
#define STRIP_ROWS  16
#define STRIP_MAX_W 160
#define SPEED_FRAMES 60

#define C_BLACK   ST7735_BE(ST7735_RGB(0, 0, 0))
#define C_WHITE   ST7735_BE(ST7735_RGB(255, 255, 255))
#define C_RED     ST7735_BE(ST7735_RGB(255, 0, 0))
#define C_GREEN   ST7735_BE(ST7735_RGB(0, 255, 0))
#define C_BLUE    ST7735_BE(ST7735_RGB(0, 0, 255))
#define C_YELLOW  ST7735_BE(ST7735_RGB(255, 255, 0))
#define C_CYAN    ST7735_BE(ST7735_RGB(0, 255, 255))
#define C_MAGENTA ST7735_BE(ST7735_RGB(255, 0, 255))
#define C_GRAY    ST7735_BE(ST7735_RGB(80, 80, 80))

/* ===================== results ===================== */

typedef enum { R_PASS, R_FAIL, R_WARN, R_LOOK } result_t;
static const char *const RESULT_STR[] = {"PASS", "FAIL", "WARN", "LOOK"};

#define MAX_RESULTS 10
static struct { const char *name; result_t r; char detail[120]; } s_res[MAX_RESULTS];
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

/* ===================== state ===================== */

static st7735_handle_t s_lcd;
static uint16_t *s_buf[2];      /* strip buffers, internal DMA memory */
static uint32_t s_ticket[2];    /* last draw of each buffer */
static uint8_t s_rot = CONFIG_HWT_LCD_ROTATION;
static uint8_t s_gx = CONFIG_HWT_LCD_GAP_X, s_gy = CONFIG_HWT_LCD_GAP_Y;
#if CONFIG_HWT_LCD_BGR
static bool s_bgr = true;
#else
static bool s_bgr = false;
#endif
#if CONFIG_HWT_LCD_INVERT
static bool s_inv = true;
#else
static bool s_inv = false;
#endif
static int s_speed_x;           /* position of the moving bar in the speed test */

/* ===================== patterns ===================== */

typedef struct pattern pattern_t;
typedef void (*render_fn)(const pattern_t *p, int y0, int rows, int W, int H, uint16_t *buf);
struct pattern {
    const char *name;
    render_fn fn;
    uint16_t color;
    const char *brief;   /* what to see, for the summary */
    const char *expect;  /* what to see and what fixes it, for the log */
};

static void render_fill(const pattern_t *p, int y0, int rows, int W, int H, uint16_t *buf)
{
    (void)y0;
    (void)H;
    for (int i = 0; i < rows * W; i++) buf[i] = p->color;
}

static void render_frame(const pattern_t *p, int y0, int rows, int W, int H, uint16_t *buf)
{
    (void)p;
    const int C = 12;  /* corner square size */
    for (int r = 0; r < rows; r++) {
        const int y = y0 + r;
        for (int x = 0; x < W; x++) {
            uint16_t c = C_BLACK;
            const int ay = y - 4, half = ay / 2;  /* arrow: rows 4..21 at the top center */
            if (x == 0 || y == 0 || x == W - 1 || y == H - 1)       c = C_WHITE;
            else if (x >= 2 && x < 2 + C && y >= 2 && y < 2 + C)     c = C_RED;
            else if (x >= W - 2 - C && x < W - 2 && y >= 2 && y < 2 + C) c = C_GREEN;
            else if (x >= 2 && x < 2 + C && y >= H - 2 - C && y < H - 2) c = C_BLUE;
            else if (x >= W - 2 - C && x < W - 2 && y >= H - 2 - C && y < H - 2) c = C_YELLOW;
            else if (ay >= 0 && ay < 18 && x >= W / 2 - half && x <= W / 2 + half) c = C_WHITE;
            else if (x == W / 2 || y == H / 2)                       c = C_GRAY;
            buf[r * W + x] = c;
        }
    }
}

static void render_bars(const pattern_t *p, int y0, int rows, int W, int H, uint16_t *buf)
{
    (void)p;
    static const uint16_t bars[8] = {C_WHITE, C_YELLOW, C_CYAN, C_GREEN, C_MAGENTA, C_RED, C_BLUE, C_BLACK};
    const int top = H * 2 / 3;          /* color bars above, four ramps below */
    const int ramp_h = (H - top) / 4;
    for (int r = 0; r < rows; r++) {
        const int y = y0 + r;
        for (int x = 0; x < W; x++) {
            uint16_t c;
            if (y < top) {
                c = bars[x * 8 / W];
            } else {
                const int v = x * 255 / (W - 1);
                int k = (y - top) / ramp_h;
                if (k > 3) k = 3;
                c = k == 0 ? ST7735_BE(ST7735_RGB(v, v, v))
                  : k == 1 ? ST7735_BE(ST7735_RGB(v, 0, 0))
                  : k == 2 ? ST7735_BE(ST7735_RGB(0, v, 0))
                           : ST7735_BE(ST7735_RGB(0, 0, v));
            }
            buf[r * W + x] = c;
        }
    }
}

static void render_speed(const pattern_t *p, int y0, int rows, int W, int H, uint16_t *buf)
{
    (void)p;
    (void)y0;
    (void)H;
    for (int r = 0; r < rows; r++)
        for (int x = 0; x < W; x++)
            buf[r * W + x] = (x >= s_speed_x && x < s_speed_x + 8) ? C_WHITE : C_GRAY;
}

static const pattern_t PATTERNS[] = {
    {"fill red", render_fill, C_RED, "all RED",
     "whole screen RED. Blue -> bgr 1. Cyan -> inv 1. Yellow -> bgr 1 + inv 1. "
     "Plain white/no change -> no data reaches the panel: check SCK, SDA, CS, A0, RESET, GND"},
    {"fill green", render_fill, C_GREEN, "all GREEN", "whole screen GREEN. Magenta -> inv 1"},
    {"fill blue", render_fill, C_BLUE, "all BLUE", "whole screen BLUE. Red -> bgr 1. Yellow -> inv 1"},
    {"fill white", render_fill, C_WHITE, "all WHITE", "whole screen WHITE. Black -> inv 1"},
    {"frame", render_frame, 0, "white border; corners R G (top) B Y (bottom); arrow up",
     "1-px white border on all 4 edges; corners top-left RED, top-right GREEN, bottom-left BLUE, "
     "bottom-right YELLOW; white arrow at the top points up. A missing edge with a noisy line on "
     "the opposite side -> gap X Y. Upside down -> rot 3 (or 1); portrait wanted -> rot 0/2"},
    {"bars", render_bars, 0, "8 color bars; smooth gray/R/G/B ramps",
     "8 bars white yellow cyan green magenta red blue black, then smooth gray/red/green/blue ramps. "
     "Speckled or striped ramps -> byte order or SPI clock too high (lower the clock)"},
};
#define N_PATTERNS ((int)(sizeof PATTERNS / sizeof PATTERNS[0]))
static const pattern_t SPEED_PATTERN = {"speed", render_speed, 0, "", ""};
static int s_pat;

/* Renders the next strip while the previous one is sent (2 buffers), like the camera preview. */
static esp_err_t draw_pattern(const pattern_t *p)
{
    const int W = st7735_width(s_lcd), H = st7735_height(s_lcd);
    int i = 0;
    for (int y = 0; y < H; y += STRIP_ROWS, i ^= 1) {
        const int rows = (H - y < STRIP_ROWS) ? H - y : STRIP_ROWS;
        ESP_RETURN_ON_ERROR(st7735_wait(s_lcd, s_ticket[i], 500), TAG, "strip at row %d never finished", y);
        p->fn(p, y, rows, W, H, s_buf[i]);
        ESP_RETURN_ON_ERROR(st7735_draw(s_lcd, 0, y, W, rows, s_buf[i], &s_ticket[i]), TAG, "draw");
    }
    return st7735_wait_all(s_lcd, 500);
}

static void show(int idx)
{
    s_pat = idx;
    const pattern_t *p = &PATTERNS[idx];
    esp_err_t err = draw_pattern(p);
    if (err != ESP_OK) ESP_LOGE(TAG, "pattern '%s': %s", p->name, esp_err_to_name(err));
    else ESP_LOGI(TAG, "pattern %d '%s': %s", idx, p->name, p->expect);
}

static void print_settings(void)
{
    printf("settings: rot %u, gap %u %u, bgr %d, inv %d  (%dx%d)\n", s_rot, s_gx, s_gy, s_bgr, s_inv,
           st7735_width(s_lcd), st7735_height(s_lcd));
    printf("  for sdkconfig: CONFIG_HWT_LCD_ROTATION=%u CONFIG_HWT_LCD_GAP_X=%u CONFIG_HWT_LCD_GAP_Y=%u "
           "CONFIG_HWT_LCD_BGR=%s CONFIG_HWT_LCD_INVERT=%s\n",
           s_rot, s_gx, s_gy, s_bgr ? "y" : "n", s_inv ? "y" : "n");
}

/* ===================== test steps ===================== */

static void test_speed(void)
{
    const int W = st7735_width(s_lcd), H = st7735_height(s_lcd);
    const int64_t t0 = esp_timer_get_time();
    for (int f = 0; f < SPEED_FRAMES; f++) {
        s_speed_x = f * (W - 8) / (SPEED_FRAMES - 1);
        esp_err_t err = draw_pattern(&SPEED_PATTERN);
        if (err != ESP_OK) {
            report("speed", R_FAIL, "frame %d: %s", f, esp_err_to_name(err));
            return;
        }
    }
    const double secs = (esp_timer_get_time() - t0) / 1e6;
    const double fps = SPEED_FRAMES / secs;
    const double wire_fps = CONFIG_HWT_LCD_PCLK_KHZ * 1000.0 / ((double)W * H * 16);
    report("speed", fps >= CONFIG_HWT_MIN_FPS ? R_PASS : R_WARN,
           "%.1f fps (%.1f ms/frame); wire limit %.1f fps at %.2f MHz (%.0f %%)", fps, 1000.0 / fps,
           wire_fps, CONFIG_HWT_LCD_PCLK_KHZ / 1000.0, 100.0 * fps / wire_fps);
}

static void print_summary(void)
{
    int fails = 0, looks = 0;
    printf("\n======================== ST7735 TFT test ========================\n");
    printf("SCK=%d SDA=%d CS=%d A0=%d RESET=%d LED=%d   SPI %.2f MHz\n", CONFIG_HWT_LCD_SCK,
           CONFIG_HWT_LCD_SDA, CONFIG_HWT_LCD_CS, CONFIG_HWT_LCD_A0, CONFIG_HWT_LCD_RST, CONFIG_HWT_LCD_LED,
           CONFIG_HWT_LCD_PCLK_KHZ / 1000.0);
    printf("-----------------------------------------------------------------\n");
    for (int i = 0; i < s_nres; i++) {
        printf("%-4s  %-11s %s\n", RESULT_STR[s_res[i].r], s_res[i].name, s_res[i].detail);
        if (s_res[i].r == R_FAIL) fails++;
        if (s_res[i].r == R_LOOK) looks++;
    }
    printf("-----------------------------------------------------------------\n");
    printf("RESULT: %s (%d failed)%s\n", fails ? "FAIL" : "PASS", fails,
           looks ? "; LOOK = sent fine, confirm the picture by eye (no read-back on this module)" : "");
    printf("=================================================================\n\n");
}

/* ===================== interactive tuning ===================== */

static void print_help(void)
{
    printf("\ncommands (Enter to run), BOOT = next pattern:\n"
           "  n | p <0..%d>   next pattern / pattern number (fill R G B W, frame, bars)\n"
           "  rot <0..3>      rotation: 0/2 portrait, 1/3 landscape\n"
           "  gap <x> <y>     RAM offset 0..4 (edge missing on one side, noise on the other)\n"
           "  bgr <0|1>       red and blue swapped\n"
           "  inv <0|1>       colors look like a negative\n"
           "  speed           run the speed test again\n"
           "  cfg             print the settings as sdkconfig lines\n",
           N_PATTERNS - 1);
}

static void run_command(char *line)
{
    int a = 0, b = 0;
    esp_err_t err = ESP_OK;
    if (line[0] == '\0') return;
    if (strcmp(line, "help") == 0 || strcmp(line, "?") == 0) {
        print_help();
        return;
    } else if (strcmp(line, "n") == 0) {
        show((s_pat + 1) % N_PATTERNS);
        return;
    } else if (sscanf(line, "p %d", &a) == 1 && a >= 0 && a < N_PATTERNS) {
        show(a);
        return;
    } else if (strcmp(line, "speed") == 0) {
        s_nres = 0;
        test_speed();
        show(s_pat);
        return;
    } else if (strcmp(line, "cfg") == 0) {
        print_settings();
        return;
    } else if (sscanf(line, "rot %d", &a) == 1 && a >= 0 && a <= 3) {
        s_rot = a;
        err = st7735_set_rotation(s_lcd, s_rot, s_bgr);
    } else if (sscanf(line, "gap %d %d", &a, &b) == 2 && a >= 0 && a <= 4 && b >= 0 && b <= 4) {
        s_gx = a;
        s_gy = b;
        st7735_set_gap(s_lcd, s_gx, s_gy);
    } else if (sscanf(line, "bgr %d", &a) == 1) {
        s_bgr = a != 0;
        err = st7735_set_rotation(s_lcd, s_rot, s_bgr);
    } else if (sscanf(line, "inv %d", &a) == 1) {
        s_inv = a != 0;
        err = st7735_set_invert(s_lcd, s_inv);
    } else {
        printf("unknown command '%s', type help\n", line);
        return;
    }
    if (err != ESP_OK) ESP_LOGE(TAG, "setting failed: %s", esp_err_to_name(err));
    print_settings();
    show(s_pat);
}

static void interactive_loop(void)
{
#if CONFIG_ESP_CONSOLE_UART
    const uart_port_t port = CONFIG_ESP_CONSOLE_UART_NUM;
    bool uart_ok = uart_driver_install(port, 256, 0, 0, NULL, 0) == ESP_OK;
    if (uart_ok) uart_vfs_dev_use_driver(port);
#else
    const bool uart_ok = false;
#endif
    if (uart_ok) print_help();
    else ESP_LOGW(TAG, "console is not on a UART: only BOOT (next pattern) works");

    const gpio_config_t g = {.pin_bit_mask = 1ULL << BOOT_GPIO, .mode = GPIO_MODE_INPUT,
                             .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&g);
    char line[40];
    size_t n = 0;
    int last = 1;
    if (uart_ok) {
        printf("> ");
        fflush(stdout);
    }
    for (;;) {
        const int lvl = gpio_get_level(BOOT_GPIO);
        if (last == 1 && lvl == 0) show((s_pat + 1) % N_PATTERNS);
        last = lvl;
#if CONFIG_ESP_CONSOLE_UART
        uint8_t c;
        if (uart_ok && uart_read_bytes(port, &c, 1, pdMS_TO_TICKS(30)) == 1) {
            if (c == '\r' || c == '\n') {
                printf("\n");
                line[n] = '\0';
                n = 0;
                run_command(line);
                printf("> ");
                fflush(stdout);
            } else if ((c == 0x08 || c == 0x7F) && n > 0) {
                n--;
                printf("\b \b");
                fflush(stdout);
            } else if (c >= 0x20 && c < 0x7F && n < sizeof line - 1) {
                line[n++] = (char)c;
                putchar(c);
                fflush(stdout);
            }
            continue;
        }
#endif
        if (!uart_ok) vTaskDelay(pdMS_TO_TICKS(30));
    }
}

/* ===================== main ===================== */

void app_main(void)
{
    ESP_LOGI(TAG, "ST7735 1.8\" TFT hardware test");

    s_buf[0] = heap_caps_malloc(STRIP_MAX_W * STRIP_ROWS * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_buf[1] = heap_caps_malloc(STRIP_MAX_W * STRIP_ROWS * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (s_buf[0] == NULL || s_buf[1] == NULL) {
        report("init", R_FAIL, "no DMA memory for 2 x %d-byte strip buffers", STRIP_MAX_W * STRIP_ROWS * 2);
        print_summary();
        return;
    }

    const st7735_config_t cfg = {
        .host = SPI2_HOST,
        .pin_sck = CONFIG_HWT_LCD_SCK,
        .pin_mosi = CONFIG_HWT_LCD_SDA,
        .pin_cs = CONFIG_HWT_LCD_CS,
        .pin_dc = CONFIG_HWT_LCD_A0,
        .pin_rst = CONFIG_HWT_LCD_RST,
        .pin_bl = CONFIG_HWT_LCD_LED,
        .pclk_hz = CONFIG_HWT_LCD_PCLK_KHZ * 1000,
        .rotation = s_rot,
        .gap_x = s_gx,
        .gap_y = s_gy,
        .bgr = s_bgr,
        .invert = s_inv,
        .max_transfer = STRIP_MAX_W * STRIP_ROWS * 2,
    };
    esp_err_t err = st7735_init(&cfg, &s_lcd);
    if (err != ESP_OK) {
        report("init", R_FAIL, "%s: check the pin numbers in menuconfig (GPIO in use or invalid)",
               esp_err_to_name(err));
        print_summary();
        return;
    }
    report("init", R_PASS, "%dx%d, rot %u, gap %u,%u, bgr %d, inv %d", st7735_width(s_lcd),
           st7735_height(s_lcd), s_rot, s_gx, s_gy, s_bgr, s_inv);

    for (int i = 0; i < N_PATTERNS; i++) {
        s_pat = i;
        err = draw_pattern(&PATTERNS[i]);
        if (err != ESP_OK) {
            report(PATTERNS[i].name, R_FAIL, "SPI draw failed: %s", esp_err_to_name(err));
            continue;
        }
        ESP_LOGI(TAG, "%s: %s", PATTERNS[i].name, PATTERNS[i].expect);
        report(PATTERNS[i].name, R_LOOK, "%s", PATTERNS[i].brief);
        vTaskDelay(pdMS_TO_TICKS(i < 4 ? 1500 : 4000));
    }

    test_speed();
    print_summary();
    print_settings();
    show(4);  /* leave the frame on screen: it shows most problems at once */
    interactive_loop();
}
