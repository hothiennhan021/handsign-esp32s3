#include "st7735.h"

#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_log.h"

static const char *TAG = "st7735";

#define PANEL_W 128  /* native (portrait) size */
#define PANEL_H 160

/* MADCTL bits */
#define MADCTL_MY  0x80
#define MADCTL_MX  0x40
#define MADCTL_MV  0x20
#define MADCTL_BGR 0x08

/* Per rotation: memory access order (same as the common Adafruit ST7735 tables) */
static const uint8_t ROT_MADCTL[4] = {
    MADCTL_MX | MADCTL_MY,  /* 0: portrait */
    MADCTL_MY | MADCTL_MV,  /* 1: landscape */
    0,                      /* 2: portrait, upside down */
    MADCTL_MX | MADCTL_MV,  /* 3: landscape, upside down */
};

struct st7735 {
    esp_lcd_panel_io_handle_t io;
    spi_host_device_t host;
    int pin_bl;
    int width, height;
    uint8_t gap_x, gap_y;
    volatile uint32_t issued;   /* tickets handed out (task side) */
    volatile uint32_t done;     /* draws finished (SPI ISR side) */
    SemaphoreHandle_t done_sem;
};

static bool IRAM_ATTR on_color_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *e,
                                    void *ctx)
{
    (void)io;
    (void)e;
    struct st7735 *st = ctx;
    st->done = st->done + 1;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(st->done_sem, &woken);
    return woken == pdTRUE;
}

typedef struct {
    uint8_t cmd;
    uint8_t len;
    uint8_t delay_ms;
    uint8_t data[16];
} init_cmd_t;

/* ST7735S power-up sequence (frame rate, power, VCOM, gamma) as used by the common 1.8" panels.
 * MADCTL and INVON/INVOFF are sent afterwards from the configuration. */
static const init_cmd_t INIT_CMDS[] = {
    {0x11, 0, 120, {0}},                                  /* SLPOUT, wait for the booster */
    {0xB1, 3, 0, {0x01, 0x2C, 0x2D}},                     /* FRMCTR1: normal mode frame rate */
    {0xB2, 3, 0, {0x01, 0x2C, 0x2D}},                     /* FRMCTR2: idle mode */
    {0xB3, 6, 0, {0x01, 0x2C, 0x2D, 0x01, 0x2C, 0x2D}},   /* FRMCTR3: partial mode */
    {0xB4, 1, 0, {0x07}},                                 /* INVCTR: no line inversion */
    {0xC0, 3, 0, {0xA2, 0x02, 0x84}},                     /* PWCTR1: -4.6 V, auto mode */
    {0xC1, 1, 0, {0xC5}},                                 /* PWCTR2: VGH25 2.4 V, VGL -10 V */
    {0xC2, 2, 0, {0x0A, 0x00}},                           /* PWCTR3: opamp current small */
    {0xC3, 2, 0, {0x8A, 0x2A}},                           /* PWCTR4: BCLK/2 */
    {0xC4, 2, 0, {0x8A, 0xEE}},                           /* PWCTR5 */
    {0xC5, 1, 0, {0x0E}},                                 /* VMCTR1: VCOM */
    {0x3A, 1, 0, {0x05}},                                 /* COLMOD: 16-bit RGB565 */
    {0xE0, 16, 0, {0x02, 0x1C, 0x07, 0x12, 0x37, 0x32, 0x29, 0x2D,
                   0x29, 0x25, 0x2B, 0x39, 0x00, 0x01, 0x03, 0x10}},  /* GMCTRP1 */
    {0xE1, 16, 0, {0x03, 0x1D, 0x07, 0x06, 0x2E, 0x2C, 0x29, 0x2D,
                   0x2E, 0x2E, 0x37, 0x3F, 0x00, 0x00, 0x02, 0x10}},  /* GMCTRN1 */
    {0x13, 0, 10, {0}},                                   /* NORON */
};

esp_err_t st7735_init(const st7735_config_t *cfg, st7735_handle_t *out)
{
    ESP_RETURN_ON_FALSE(cfg && out && cfg->rotation < 4 && cfg->max_transfer > 0, ESP_ERR_INVALID_ARG,
                        TAG, "invalid config");
    esp_err_t ret = ESP_OK;
    bool bus_ok = false;
    struct st7735 *st = calloc(1, sizeof *st);
    ESP_RETURN_ON_FALSE(st, ESP_ERR_NO_MEM, TAG, "no memory");
    st->host = cfg->host;
    st->pin_bl = cfg->pin_bl;
    st->done_sem = xSemaphoreCreateBinary();
    ESP_GOTO_ON_FALSE(st->done_sem, ESP_ERR_NO_MEM, err, TAG, "no memory");

    if (cfg->pin_bl >= 0) {
        gpio_reset_pin(cfg->pin_bl);
        gpio_set_direction(cfg->pin_bl, GPIO_MODE_OUTPUT);
        gpio_set_level(cfg->pin_bl, 0);  /* dark until the panel shows a clean frame */
    }
    if (cfg->pin_rst >= 0) {
        gpio_reset_pin(cfg->pin_rst);
        gpio_set_direction(cfg->pin_rst, GPIO_MODE_OUTPUT);
        gpio_set_level(cfg->pin_rst, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(cfg->pin_rst, 1);
        vTaskDelay(pdMS_TO_TICKS(120));
    }

    const spi_bus_config_t bus = {
        .sclk_io_num = cfg->pin_sck,
        .mosi_io_num = cfg->pin_mosi,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = (int)cfg->max_transfer,
    };
    ESP_GOTO_ON_ERROR(spi_bus_initialize(cfg->host, &bus, SPI_DMA_CH_AUTO), err, TAG,
                      "spi_bus_initialize (SCK=%d MOSI=%d)", cfg->pin_sck, cfg->pin_mosi);
    bus_ok = true;

    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = cfg->pin_cs,
        .dc_gpio_num = cfg->pin_dc,
        .spi_mode = 0,
        .pclk_hz = cfg->pclk_hz,
        .trans_queue_depth = 10,
        .on_color_trans_done = on_color_done,
        .user_ctx = st,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)cfg->host, &io_cfg, &st->io),
                      err, TAG, "panel io (CS=%d DC=%d)", cfg->pin_cs, cfg->pin_dc);

    ESP_GOTO_ON_ERROR(esp_lcd_panel_io_tx_param(st->io, 0x01, NULL, 0), err, TAG, "SWRESET");
    vTaskDelay(pdMS_TO_TICKS(150));
    for (size_t i = 0; i < sizeof INIT_CMDS / sizeof INIT_CMDS[0]; i++) {
        const init_cmd_t *c = &INIT_CMDS[i];
        ESP_GOTO_ON_ERROR(esp_lcd_panel_io_tx_param(st->io, c->cmd, c->len ? c->data : NULL, c->len),
                          err, TAG, "init command 0x%02X", c->cmd);
        if (c->delay_ms) vTaskDelay(pdMS_TO_TICKS(c->delay_ms));
    }
    ESP_GOTO_ON_ERROR(st7735_set_rotation(st, cfg->rotation, cfg->bgr), err, TAG, "MADCTL");
    ESP_GOTO_ON_ERROR(st7735_set_invert(st, cfg->invert), err, TAG, "INVON/INVOFF");
    st7735_set_gap(st, cfg->gap_x, cfg->gap_y);
    ESP_GOTO_ON_ERROR(st7735_display_on(st, true), err, TAG, "DISPON");
    vTaskDelay(pdMS_TO_TICKS(20));
    if (cfg->pin_bl >= 0) gpio_set_level(cfg->pin_bl, 1);

    ESP_LOGI(TAG, "ready: %dx%d, SCK=%d SDA=%d CS=%d A0=%d RST=%d LED=%d, %.2f MHz, rot=%u gap=%u,%u%s%s",
             st->width, st->height, cfg->pin_sck, cfg->pin_mosi, cfg->pin_cs, cfg->pin_dc, cfg->pin_rst,
             cfg->pin_bl, cfg->pclk_hz / 1e6, cfg->rotation, cfg->gap_x, cfg->gap_y,
             cfg->bgr ? " BGR" : "", cfg->invert ? " inverted" : "");
    *out = st;
    return ESP_OK;

err:
    if (st->io) esp_lcd_panel_io_del(st->io);
    if (bus_ok) spi_bus_free(cfg->host);
    if (st->done_sem) vSemaphoreDelete(st->done_sem);
    free(st);
    return ret;
}

void st7735_deinit(st7735_handle_t h)
{
    if (h == NULL) return;
    (void)st7735_wait_all(h, 1000);
    if (h->pin_bl >= 0) gpio_set_level(h->pin_bl, 0);
    esp_lcd_panel_io_del(h->io);
    spi_bus_free(h->host);
    vSemaphoreDelete(h->done_sem);
    free(h);
}

int st7735_width(st7735_handle_t h) { return h->width; }
int st7735_height(st7735_handle_t h) { return h->height; }

esp_err_t st7735_set_rotation(st7735_handle_t h, uint8_t rotation, bool bgr)
{
    ESP_RETURN_ON_FALSE(rotation < 4, ESP_ERR_INVALID_ARG, TAG, "rotation 0..3");
    const uint8_t madctl = ROT_MADCTL[rotation] | (bgr ? MADCTL_BGR : 0);
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(h->io, 0x36, &madctl, 1), TAG, "MADCTL");
    const bool landscape = rotation & 1;
    h->width = landscape ? PANEL_H : PANEL_W;
    h->height = landscape ? PANEL_W : PANEL_H;
    return ESP_OK;
}

esp_err_t st7735_set_invert(st7735_handle_t h, bool invert)
{
    return esp_lcd_panel_io_tx_param(h->io, invert ? 0x21 : 0x20, NULL, 0);
}

void st7735_set_gap(st7735_handle_t h, uint8_t gap_x, uint8_t gap_y)
{
    h->gap_x = gap_x;
    h->gap_y = gap_y;
}

esp_err_t st7735_display_on(st7735_handle_t h, bool on)
{
    return esp_lcd_panel_io_tx_param(h->io, on ? 0x29 : 0x28, NULL, 0);
}

esp_err_t st7735_draw(st7735_handle_t h, int x, int y, int w, int hgt, const uint16_t *px,
                      uint32_t *ticket)
{
    ESP_RETURN_ON_FALSE(h && px && w > 0 && hgt > 0 && x >= 0 && y >= 0 && x + w <= h->width &&
                            y + hgt <= h->height, ESP_ERR_INVALID_ARG, TAG,
                        "draw %dx%d at %d,%d outside %dx%d", w, hgt, x, y, h->width, h->height);
    const int x0 = x + h->gap_x, x1 = x0 + w - 1;
    const int y0 = y + h->gap_y, y1 = y0 + hgt - 1;
    const uint8_t caset[4] = {x0 >> 8, x0 & 0xFF, x1 >> 8, x1 & 0xFF};
    const uint8_t raset[4] = {y0 >> 8, y0 & 0xFF, y1 >> 8, y1 & 0xFF};
    /* tx_param waits until the previously queued pixels are sent, so the window never changes
     * under a running transfer */
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(h->io, 0x2A, caset, 4), TAG, "CASET");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(h->io, 0x2B, raset, 4), TAG, "RASET");
    h->issued = h->issued + 1;
    const uint32_t t = h->issued;
    esp_err_t err = esp_lcd_panel_io_tx_color(h->io, 0x2C, px, (size_t)w * hgt * 2);  /* RAMWR */
    if (err != ESP_OK) {
        h->issued = h->issued - 1;
        ESP_LOGE(TAG, "RAMWR: %s", esp_err_to_name(err));
        return err;
    }
    if (ticket) *ticket = t;
    return ESP_OK;
}

esp_err_t st7735_wait(st7735_handle_t h, uint32_t ticket, uint32_t timeout_ms)
{
    const TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(timeout_ms);
    while ((int32_t)(h->done - ticket) < 0) {
        const TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= limit) return ESP_ERR_TIMEOUT;
        (void)xSemaphoreTake(h->done_sem, limit - elapsed);
    }
    return ESP_OK;
}

esp_err_t st7735_wait_all(st7735_handle_t h, uint32_t timeout_ms)
{
    return st7735_wait(h, h->issued, timeout_ms);
}
