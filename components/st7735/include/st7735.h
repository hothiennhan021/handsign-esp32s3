#pragma once
/*
 * Minimal ST7735S driver (1.8" 128x160 SPI TFT) on top of esp_lcd panel IO.
 *
 * Write-only: the module has no MISO, so the panel cannot be detected or read back; a wrong
 * wiring only shows as a blank or garbled screen.
 *
 * Pixels are RGB565 in big-endian order (the panel takes the high byte first): store
 * ST7735_BE(ST7735_RGB(r, g, b)), or decode JPEG with esp_jpeg's flags.swap_color_bytes = 1.
 *
 * Drawing is asynchronous (SPI DMA). st7735_draw() returns a ticket; the pixel buffer must stay
 * untouched until st7735_wait(ticket) returns. Draws complete in order, so with two strip
 * buffers the next strip can be rendered while the previous one is being sent.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "driver/spi_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ST7735_RGB(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
#define ST7735_BE(c)        ((uint16_t)(((uint16_t)(c) >> 8) | ((uint16_t)(c) << 8)))

typedef struct {
    spi_host_device_t host;     /* SPI2_HOST; the driver initializes and owns the bus */
    int pin_sck;                /* module SCK */
    int pin_mosi;               /* module SDA */
    int pin_cs;                 /* module CS */
    int pin_dc;                 /* module A0 */
    int pin_rst;                /* module RESET, -1 when tied to 3.3V (software reset only) */
    int pin_bl;                 /* module LED, -1 when tied to 3.3V; a GPIO only drives it high */
    uint32_t pclk_hz;           /* SPI clock; 80 MHz / n: 40, 26.67, 20, 16 MHz ... */
    uint8_t rotation;           /* 0/2 portrait 128x160, 1/3 landscape 160x128 */
    uint8_t gap_x, gap_y;       /* panel offset in controller RAM, in the chosen rotation (0..4) */
    bool bgr;                   /* panel wired BGR: red and blue swapped */
    bool invert;                /* panel needs display inversion: colors look like a negative */
    size_t max_transfer;        /* largest draw in bytes per SPI transaction (e.g. a 160x16 strip);
                                   bigger draws are split automatically */
} st7735_config_t;

typedef struct st7735 *st7735_handle_t;

esp_err_t st7735_init(const st7735_config_t *cfg, st7735_handle_t *out);
void      st7735_deinit(st7735_handle_t h);

int       st7735_width(st7735_handle_t h);
int       st7735_height(st7735_handle_t h);

/* Queues a w x h block at (x, y). px: big-endian RGB565, DMA-capable memory (internal RAM),
 * unchanged until st7735_wait(*ticket). Blocks only while the previous draw is still sending. */
esp_err_t st7735_draw(st7735_handle_t h, int x, int y, int w, int hgt, const uint16_t *px,
                      uint32_t *ticket);

/* Waits until the draw with this ticket (and all before it) has been sent. Ticket 0: no wait. */
esp_err_t st7735_wait(st7735_handle_t h, uint32_t ticket, uint32_t timeout_ms);
/* Waits until every queued draw has been sent. */
esp_err_t st7735_wait_all(st7735_handle_t h, uint32_t timeout_ms);

/* Run-time tuning (the next draw uses the new setting; the screen content is not redrawn). */
esp_err_t st7735_set_rotation(st7735_handle_t h, uint8_t rotation, bool bgr);
esp_err_t st7735_set_invert(st7735_handle_t h, bool invert);
void      st7735_set_gap(st7735_handle_t h, uint8_t gap_x, uint8_t gap_y);
/* Turns the panel output off/on (backlight stays as wired). */
esp_err_t st7735_display_on(st7735_handle_t h, bool on);

#ifdef __cplusplus
}
#endif
