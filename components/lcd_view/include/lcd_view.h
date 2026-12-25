#pragma once
/*
 * Live camera view on a 1.8" ST7735S TFT, next to the web MJPEG stream.
 *
 * A task takes the newest camera JPEG from the same source as the web stream (its own copy and
 * frame counter, so neither slows the other), decodes it to RGB565 at the largest JPEG scale
 * (1/1, 1/2, 1/4, 1/8) that fits the screen, centers it (black bars around, center crop if even
 * 1/8 is too big) and sends it in strips through two DMA buffers. A QVGA frame becomes 160x120
 * on the 160x128 landscape screen.
 *
 * Optional overlays: the yellow box of the model input (the center square of the frame, as the
 * web page draws it) and the display frame rate in the top-left corner. "no cam" is shown while
 * no frame arrives (camera not started yet or restarting). Every 10 s the log gives the frame
 * rate and the average decode and SPI time per frame.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "st7735.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Copies the newest JPEG newer than *seq into *buf (growing it), waiting up to wait_ms.
 * Same contract as image_provider_get_jpeg() / web_ui_jpeg_source_t. */
typedef esp_err_t (*lcd_view_jpeg_source_t)(uint8_t **buf, size_t *cap, size_t *len, uint32_t *seq,
                                            uint32_t wait_ms);

typedef struct {
    st7735_config_t panel;      /* pins, clock, rotation, offsets; max_transfer is set here */
    uint8_t max_fps;            /* display refresh cap, 0 = every camera frame */
    bool show_fps;              /* frame rate in the top-left corner */
    bool show_roi;              /* yellow box around the center square the model looks at */
    int task_core;
    int task_priority;          /* below the web video and audio: the display may drop frames */
    size_t task_stack;
    lcd_view_jpeg_source_t source;
} lcd_view_config_t;

#define LCD_VIEW_DEFAULT_CONFIG(src) {                                         \
    .panel = {                                                                 \
        .host = SPI2_HOST, .pin_sck = 21, .pin_mosi = 47, .pin_cs = 14,        \
        .pin_dc = 1, .pin_rst = -1, .pin_bl = -1, .pclk_hz = 26667 * 1000,     \
        .rotation = 1, .gap_x = 0, .gap_y = 0, .bgr = false, .invert = false,  \
    },                                                                         \
    .max_fps = 0, .show_fps = true, .show_roi = true,                          \
    .task_core = 0, .task_priority = 4, .task_stack = 5120,                    \
    .source = (src),                                                           \
}

/* Starts the panel and the display task. The source may fail until the camera runs. */
esp_err_t lcd_view_start(const lcd_view_config_t *cfg);
bool      lcd_view_running(void);
/* Frames per second shown on the display (measured over ~1 s), 0 while no camera frame comes. */
float     lcd_view_fps(void);

#ifdef __cplusplus
}
#endif
