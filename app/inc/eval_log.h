/* Evidence for the Đúng / Sai ratings of the web page.
 *
 * The application task pushes every inferred frame (model input, camera JPEG, all raw scores and the
 * filter state, all of the same frame) into a ring in PSRAM. When the tester rates a sign, the page
 * reads the last few seconds back, so the log keeps what the model saw while the sign was made and
 * not the hand reaching for the button. Nothing is written to the microSD card: the page keeps the
 * ratings in the browser and builds the ZIP there (app/web/eval.js).
 *
 *   GET /eval.js           page script
 *   GET /eval              model and filter information (labels, thresholds, firmware)
 *   GET /eval?n=<1..24>&boot=<hex>    the newest n frames, oldest first, without images
 *                                    optional &upto=<seq> limits the reply to frames at or before seq
 *   GET /eval_img?sq=<seq>&boot=<hex> images of one frame: 9216 gray bytes, then the 320x240 JPEG
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "sign_filter.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EVAL_GRAY_BYTES (96 * 96)

typedef struct {
  const char *const *labels;  // must stay valid
  int num_classes;
  float raw_scale;            // probability = eval_frame_t.raw * raw_scale
  uint32_t model_bytes;
  uint32_t model_crc32;       // CRC-32 of the .tflite, as computed by zip / zlib
  sign_filter_cfg_t filter;
} eval_info_t;

typedef struct {
  uint64_t seq;                   // set by eval_log_push(), from 1
  uint64_t gen;                   // input generation at inference time
  uint32_t t_ms;                  // time since boot at the end of the inference
  uint32_t held_ms;               // filter: how long the candidate has been held
  uint16_t ema[SF_MAX_CLASSES];   // filter: smoothed scores after the mode was applied, 1/10000
  uint16_t mass;                  // raw probability left in the active mode, 1/10000
  uint16_t capture_ms, infer_ms;
  uint16_t jpeg_len;              // 0: no JPEG stored
  uint8_t raw[SF_MAX_CLASSES];    // model output before the mode is applied, 0..255
  uint8_t ema_rounded[SF_MAX_CLASSES]; // same integer percentages used by the filter
  uint8_t mode;                   // text_mode_t
  uint8_t top_pct[2];             // top-2 of this frame after the mode was applied
  uint8_t ema_pct[2];             // filter: smoothed top-2
  uint8_t miss;
  uint8_t event;                  // sf_event_t
  int8_t top_cls[2];
  int8_t cls;                     // filter: candidate or event class, -1 = none
  int8_t latched;                 // filter: accepted sign still being shown, -1 = none
} eval_frame_t;

// Allocates the ring. Call once, when the model is ready.
esp_err_t eval_log_init(const eval_info_t *info);

// Identifies this evidence ring. Returns 0 until initialization succeeds.
uint32_t eval_log_boot_id(void);

// Registers the endpoints. Call after web_ui_start(); they answer 503 until eval_log_init().
esp_err_t eval_log_register_web(void);

// Stores a frame (application task only). gray is EVAL_GRAY_BYTES long. Never waits more than one
// tick. Returns the assigned sequence, or 0 if the frame could not be stored.
uint64_t eval_log_push(const eval_frame_t *f, const uint8_t *gray, const uint8_t *jpeg, size_t jpeg_len);

#ifdef __cplusplus
}
#endif
