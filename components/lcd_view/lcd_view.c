#include "lcd_view.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "jpeg_decoder.h"

static const char *TAG = "lcd_view";

#define STRIP_ROWS      16
#define SOURCE_WAIT_MS  500
#define NO_CAM_AFTER_US (2 * 1000 * 1000)   /* "no cam" after 2 s without a frame */
#define JPEG_WORK_SIZE  3100                /* esp_jpeg's documented scratch size */
#define TEXT_FG         ST7735_BE(ST7735_RGB(255, 230, 0))
#define TEXT_BG         ST7735_BE(ST7735_RGB(0, 0, 0))
#define ROI_COLOR       ST7735_BE(ST7735_RGB(255, 209, 102))  /* #ffd166, the web page's box */
#define ROI_THICK       2
#define STATS_PERIOD_US (10 * 1000 * 1000)

static lcd_view_config_t s_cfg;
static st7735_handle_t s_lcd;
static uint16_t *s_strip[2];       /* internal DMA memory, screen width x STRIP_ROWS */
static uint32_t s_ticket[2];
static volatile float s_fps;
static bool s_running;

/* ===================== 5x7 text (only the characters shown) ===================== */

static const struct { char c; uint8_t col[5]; } FONT[] = {  /* column bits, bit 0 = top row */
    {'0', {0x3E, 0x51, 0x49, 0x45, 0x3E}}, {'1', {0x00, 0x42, 0x7F, 0x40, 0x00}},
    {'2', {0x42, 0x61, 0x51, 0x49, 0x46}}, {'3', {0x21, 0x41, 0x45, 0x4B, 0x31}},
    {'4', {0x18, 0x14, 0x12, 0x7F, 0x10}}, {'5', {0x27, 0x45, 0x45, 0x45, 0x39}},
    {'6', {0x3C, 0x4A, 0x49, 0x49, 0x30}}, {'7', {0x01, 0x71, 0x09, 0x05, 0x03}},
    {'8', {0x36, 0x49, 0x49, 0x49, 0x36}}, {'9', {0x06, 0x49, 0x49, 0x29, 0x1E}},
    {'.', {0x00, 0x60, 0x60, 0x00, 0x00}}, {'-', {0x08, 0x08, 0x08, 0x08, 0x08}},
    {'f', {0x08, 0x7E, 0x09, 0x01, 0x02}}, {'p', {0x7C, 0x14, 0x14, 0x14, 0x08}},
    {'s', {0x48, 0x54, 0x54, 0x54, 0x20}}, {'n', {0x7C, 0x08, 0x04, 0x04, 0x78}},
    {'o', {0x38, 0x44, 0x44, 0x44, 0x38}}, {'c', {0x38, 0x44, 0x44, 0x44, 0x20}},
    {'a', {0x20, 0x54, 0x54, 0x54, 0x78}}, {'m', {0x7C, 0x04, 0x18, 0x04, 0x78}},
};

static const uint8_t *glyph(char c)
{
    for (size_t i = 0; i < sizeof FONT / sizeof FONT[0]; i++)
        if (FONT[i].c == c) return FONT[i].col;
    return NULL;  /* space and anything else: blank */
}

static int text_width(const char *s) { return (int)strlen(s) * 6 + 1; }  /* 1-px margin left */

/* Paints the text box (black, 1-px margin, 9 rows) at (bx, by) of the area held in buf
 * (buf_w wide, its first row is area row y0, `rows` rows), clipped to the strip. */
static void paint_text(uint16_t *buf, int buf_w, int y0, int rows, int bx, int by, const char *s)
{
    const int n = (int)strlen(s), box_w = text_width(s);
    for (int r = 0; r < rows; r++) {
        const int ty = y0 + r - by - 1;  /* glyph row, -1 and 7 are the margins */
        if (ty < -1 || ty > 7) continue;
        uint16_t *row = buf + (size_t)r * buf_w;
        for (int x = 0; x < box_w && bx + x < buf_w; x++) {
            const int k = (x - 1) / 6, cx = (x - 1) % 6;
            uint16_t c = TEXT_BG;
            if (x >= 1 && k < n && cx < 5 && ty >= 0 && ty < 7) {
                const uint8_t *g = glyph(s[k]);
                if (g && (g[cx] >> ty) & 1) c = TEXT_FG;
            }
            if (bx + x >= 0) row[bx + x] = c;
        }
    }
}

/* ===================== drawing ===================== */

/* Fills the whole screen black, with an optional centered message. */
static esp_err_t draw_screen(const char *msg)
{
    const int W = st7735_width(s_lcd), H = st7735_height(s_lcd);
    const int bx = msg ? (W - text_width(msg)) / 2 : 0, by = H / 2 - 4;
    int i = 0;
    for (int y = 0; y < H; y += STRIP_ROWS, i ^= 1) {
        const int rows = (H - y < STRIP_ROWS) ? H - y : STRIP_ROWS;
        ESP_RETURN_ON_ERROR(st7735_wait(s_lcd, s_ticket[i], 500), TAG, "strip timeout");
        for (int p = 0; p < rows * W; p++) s_strip[i][p] = TEXT_BG;
        if (msg) paint_text(s_strip[i], W, y, rows, bx, by, msg);
        ESP_RETURN_ON_ERROR(st7735_draw(s_lcd, 0, y, W, rows, s_strip[i], &s_ticket[i]), TAG, "draw");
    }
    return ESP_OK;
}

/* Largest JPEG scale whose output fits the screen; 1/8 (cropped) if none does. */
static esp_jpeg_image_scale_t pick_scale(int w, int h, int W, int H)
{
    static const esp_jpeg_image_scale_t SCALES[] = {JPEG_IMAGE_SCALE_0, JPEG_IMAGE_SCALE_1_2,
                                                    JPEG_IMAGE_SCALE_1_4, JPEG_IMAGE_SCALE_1_8};
    for (int s = 0; s < 4; s++)
        if ((w >> s) <= W && (h >> s) <= H) return SCALES[s];
    return JPEG_IMAGE_SCALE_1_8;
}

/* Paints the ROI_THICK-px outline of the rectangle (x0,y0)-(x1,y1) (area coordinates) into the
 * strip: buf is buf_w wide, its first row is area row y0s, `rows` rows. */
static void paint_box(uint16_t *buf, int buf_w, int y0s, int rows, int x0, int y0, int x1, int y1)
{
    const int lx = x0 < 0 ? 0 : x0, rx = x1 >= buf_w ? buf_w - 1 : x1;
    for (int r = 0; r < rows; r++) {
        const int y = y0s + r;
        if (y < y0 || y > y1) continue;
        uint16_t *row = buf + (size_t)r * buf_w;
        if (y - y0 < ROI_THICK || y1 - y < ROI_THICK) {        /* top or bottom edge */
            for (int x = lx; x <= rx; x++) row[x] = ROI_COLOR;
            continue;
        }
        for (int t = 0; t < ROI_THICK; t++) {                  /* left and right edges */
            if (x0 + t >= 0 && x0 + t < buf_w) row[x0 + t] = ROI_COLOR;
            if (x1 - t >= 0 && x1 - t < buf_w) row[x1 - t] = ROI_COLOR;
        }
    }
}

/* Sends the decoded iw x ih image centered on the screen, with the model box and the fps text. */
static esp_err_t present(const uint16_t *img, int iw, int ih, const char *fps_text)
{
    const int W = st7735_width(s_lcd), H = st7735_height(s_lcd);
    const int cw = iw < W ? iw : W, ch = ih < H ? ih : H;       /* shown part */
    const int sx = (iw - cw) / 2, sy = (ih - ch) / 2;           /* crop in the image */
    const int dx = (W - cw) / 2, dy = (H - ch) / 2;             /* position on the screen */
    /* model input: center square of the frame (image_provider_get_gray), in shown coordinates */
    const int S = iw < ih ? iw : ih;
    const int bx0 = (iw - S) / 2 - sx, by0 = (ih - S) / 2 - sy;
    int i = 0;
    for (int y = 0; y < ch; y += STRIP_ROWS, i ^= 1) {
        const int rows = (ch - y < STRIP_ROWS) ? ch - y : STRIP_ROWS;
        ESP_RETURN_ON_ERROR(st7735_wait(s_lcd, s_ticket[i], 500), TAG, "strip timeout");
        for (int r = 0; r < rows; r++)
            memcpy(s_strip[i] + (size_t)r * cw, img + (size_t)(sy + y + r) * iw + sx, (size_t)cw * 2);
        if (s_cfg.show_roi) paint_box(s_strip[i], cw, y, rows, bx0, by0, bx0 + S - 1, by0 + S - 1);
        if (fps_text) paint_text(s_strip[i], cw, y, rows, 2, 2, fps_text);
        ESP_RETURN_ON_ERROR(st7735_draw(s_lcd, dx, dy + y, cw, rows, s_strip[i], &s_ticket[i]), TAG,
                            "draw");
    }
    return ESP_OK;
}

/* ===================== task ===================== */

/* Bounds-checked SOF0 dimension parser (avoids unbounded reads in esp_jpeg_get_image_info). */
static bool parse_jpeg_sof0(const uint8_t *data, size_t size, uint16_t *w, uint16_t *h)
{
    if (!data || !w || !h || size < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
    size_t ofs = 2;
    while (ofs + 1 < size) {
        if (data[ofs] != 0xFF) return false;
        while (ofs < size && data[ofs] == 0xFF) ofs++;
        if (ofs >= size) return false;
        const uint8_t marker = data[ofs++];
        if (marker == 0x00 || marker == 0xD9 || marker == 0xDA) return false;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) continue;
        if (ofs + 2 > size) return false;
        const size_t seg_len = ((size_t)data[ofs] << 8) | data[ofs + 1];
        if (seg_len < 2 || ofs + seg_len > size) return false;
        if (marker == 0xC0) {
            if (seg_len < 7) return false;
            const uint16_t ih = (uint16_t)(((uint16_t)data[ofs + 3] << 8) | data[ofs + 4]);
            const uint16_t iw = (uint16_t)(((uint16_t)data[ofs + 5] << 8) | data[ofs + 6]);
            if (iw == 0 || ih == 0) return false;
            *w = iw;
            *h = ih;
            return true;
        }
        ofs += seg_len;
    }
    return false;
}

/* Decodes the JPEG to big-endian RGB565 at the scale that fits the screen into *img (grown when
 * needed, PSRAM preferred). */
static esp_err_t decode(uint8_t *jpg, size_t len, uint8_t *work, uint16_t **img, size_t *img_cap,
                        esp_jpeg_image_output_t *info)
{
    uint16_t raw_w = 0, raw_h = 0;
    if (!parse_jpeg_sof0(jpg, len, &raw_w, &raw_h)) return ESP_FAIL;

    esp_jpeg_image_cfg_t jc = {
        .indata = jpg,
        .indata_size = len,
        .out_format = JPEG_IMAGE_FORMAT_RGB565,
        .out_scale = pick_scale(raw_w, raw_h, st7735_width(s_lcd), st7735_height(s_lcd)),
        .flags = {.swap_color_bytes = 1},  /* the panel takes the high byte first */
        .advanced = {.working_buffer = work, .working_buffer_size = work ? JPEG_WORK_SIZE : 0},
    };
    const uint32_t sw = (uint32_t)raw_w >> jc.out_scale;
    const uint32_t sh = (uint32_t)raw_h >> jc.out_scale;
    if (sw == 0 || sh == 0 || sw > (SIZE_MAX / 2u) / sh) return ESP_FAIL;
    const size_t need = (size_t)sw * (size_t)sh * 2u;
    if (need > *img_cap) {
        heap_caps_free(*img);
        *img = heap_caps_malloc_prefer(need, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                       MALLOC_CAP_8BIT);
        *img_cap = *img ? need : 0;
        if (*img == NULL) return ESP_ERR_NO_MEM;
    }
    jc.outbuf = (uint8_t *)*img;
    jc.outbuf_size = *img_cap;
    return esp_jpeg_decode(&jc, info);
}

static void view_task(void *arg)
{
    (void)arg;
    uint8_t *jpg = NULL;
    size_t jpg_cap = 0, len = 0;
    uint32_t seq = 0;
    uint16_t *img = NULL;
    size_t img_cap = 0;
    uint8_t *work = heap_caps_malloc(JPEG_WORK_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    char fps_text[12] = "-- fps";
    int last_iw = 0, last_ih = 0;
    bool no_cam_shown = false;
    uint32_t win_frames = 0, decode_errors = 0;
    uint32_t st_frames = 0;
    int64_t st_decode = 0, st_send = 0, st_t0 = esp_timer_get_time();
    int64_t win_t0 = esp_timer_get_time(), last_frame = win_t0;
    const int64_t period_us = s_cfg.max_fps ? 1000000 / s_cfg.max_fps : 0;

    (void)draw_screen(NULL);
    for (;;) {
        const int64_t t_start = esp_timer_get_time();
        esp_err_t err = s_cfg.source(&jpg, &jpg_cap, &len, &seq, SOURCE_WAIT_MS);
        if (err != ESP_OK) {
            if (err != ESP_ERR_TIMEOUT) vTaskDelay(pdMS_TO_TICKS(200));  /* camera not started yet */
            if (!no_cam_shown && esp_timer_get_time() - last_frame > NO_CAM_AFTER_US) {
                (void)draw_screen("no cam");
                no_cam_shown = true;
                last_iw = last_ih = 0;
                s_fps = 0;
                strcpy(fps_text, "-- fps");
                win_frames = 0;
            }
            continue;
        }

        esp_jpeg_image_output_t info;
        const int64_t t_dec = esp_timer_get_time();
        err = decode(jpg, len, work, &img, &img_cap, &info);
        if (err != ESP_OK) {
            if (++decode_errors == 1 || decode_errors % 100 == 0)
                ESP_LOGW(TAG, "JPEG frame not decoded (%u bytes): %s, %u so far", (unsigned)len,
                         esp_err_to_name(err), (unsigned)decode_errors);
            if (err == ESP_ERR_NO_MEM) vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        if (no_cam_shown || info.width != last_iw || info.height != last_ih) {
            (void)draw_screen(NULL);  /* clear the message or the old bars */
            if (no_cam_shown) win_t0 = esp_timer_get_time();  /* fps from now, not across the gap */
            no_cam_shown = false;
            last_iw = info.width;
            last_ih = info.height;
            ESP_LOGI(TAG, "showing %ux%u camera frames", info.width, info.height);
        }
        const int64_t t_send = esp_timer_get_time();
        err = present(img, info.width, info.height, s_cfg.show_fps ? fps_text : NULL);
        if (err == ESP_OK) err = st7735_wait_all(s_lcd, 200);  /* measured to the last pixel */
        if (err != ESP_OK) ESP_LOGW(TAG, "frame not sent: %s", esp_err_to_name(err));

        last_frame = esp_timer_get_time();
        st_decode += t_send - t_dec;
        st_send += last_frame - t_send;
        st_frames++;
        if (last_frame - st_t0 >= STATS_PERIOD_US) {
            const float secs = (last_frame - st_t0) / 1e6f;
            const float dec_ms = st_decode / 1000.0f / st_frames, send_ms = st_send / 1000.0f / st_frames;
            ESP_LOGI(TAG, "%.1f fps; per frame: decode %.1f ms + SPI %.1f ms = %.1f ms (display limit ~%.0f fps)",
                     st_frames / secs, dec_ms, send_ms, dec_ms + send_ms, 1000.0f / (dec_ms + send_ms));
            st_frames = 0;
            st_decode = st_send = 0;
            st_t0 = last_frame;
        }
        win_frames++;
        if (last_frame - win_t0 >= 1000000) {
            s_fps = win_frames * 1e6f / (float)(last_frame - win_t0);
            snprintf(fps_text, sizeof fps_text, "%.1f fps", s_fps);
            win_frames = 0;
            win_t0 = last_frame;
        }
        if (period_us) {  /* fps cap: sleep the rest of the frame period */
            const int64_t rest_us = t_start + period_us - esp_timer_get_time();
            const TickType_t ticks = rest_us > 0 ? pdMS_TO_TICKS((uint32_t)(rest_us / 1000)) : 0;
            if (ticks > 0) vTaskDelay(ticks);
        }
    }
}

esp_err_t lcd_view_start(const lcd_view_config_t *cfg)
{
    ESP_RETURN_ON_FALSE(cfg && cfg->source, ESP_ERR_INVALID_ARG, TAG, "no frame source");
    ESP_RETURN_ON_FALSE(!s_running, ESP_ERR_INVALID_STATE, TAG, "already running");
    s_cfg = *cfg;
    const int max_w = 160;  /* the longer side, any rotation */
    const size_t strip_bytes = (size_t)max_w * STRIP_ROWS * 2;
    s_cfg.panel.max_transfer = strip_bytes;

    esp_err_t err = ESP_OK;
    for (int i = 0; i < 2; i++) {
        if (s_strip[i] == NULL) s_strip[i] = heap_caps_malloc(strip_bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (s_strip[i] == NULL) {
            ESP_LOGE(TAG, "no DMA memory for the strips");
            err = ESP_ERR_NO_MEM;
            goto fail;
        }
        s_ticket[i] = 0;
    }
    err = st7735_init(&s_cfg.panel, &s_lcd);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel init failed: %s", esp_err_to_name(err));
        goto fail;
    }
    if (xTaskCreatePinnedToCore(view_task, "lcd_view", s_cfg.task_stack, NULL, s_cfg.task_priority, NULL,
                                s_cfg.task_core) != pdPASS) {
        st7735_deinit(s_lcd);
        s_lcd = NULL;
        err = ESP_ERR_NO_MEM;
        goto fail;
    }
    s_running = true;
    ESP_LOGI(TAG, "display task on core %d, priority %d, cap %u fps (0 = camera rate), fps %s, model box %s",
             s_cfg.task_core, s_cfg.task_priority, s_cfg.max_fps, s_cfg.show_fps ? "on" : "off",
             s_cfg.show_roi ? "on" : "off");
    return ESP_OK;

fail:
    for (int i = 0; i < 2; i++) {
        heap_caps_free(s_strip[i]);
        s_strip[i] = NULL;
    }
    return err;
}

bool lcd_view_running(void) { return s_running; }
float lcd_view_fps(void) { return s_fps; }
