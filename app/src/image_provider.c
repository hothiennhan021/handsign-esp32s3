/* Camera frame provider (see image_provider.h).
 *
 * Capture task (core 1, above the inference task): esp_camera_fb_get() -> copy the JPEG into the
 * back buffer -> swap it with the front buffer under a mutex. Readers copy the front buffer under
 * the same mutex, so the camera frame buffer is returned to the driver at once and the sensor
 * never waits for the model or for the WiFi.
 */
#include "image_provider.h"

#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_caps.h"
#include "esp_timer.h"
#include "jpeg_decoder.h"
#include "app_camera_esp.h"
#include "esp_camera.h"
#include "gray_reduce.h"

#if CONFIG_JD_USE_ROM && defined(ESP_ROM_HAS_JPEG_DECODE) && !defined(CONFIG_JD_FASTDECODE_TABLE)
#include "rom/tjpgd.h"
#define USE_FUSED_ROM_JPEG 1
#else
#define USE_FUSED_ROM_JPEG 0
#endif

static const char *TAG = "image_provider";

#define CAPTURE_FAILS_BEFORE_REINIT 30   // consecutive failures before the camera is restarted
#define CAPTURE_TASK_CORE  1             // with the camera driver and the inference
#define CAPTURE_TASK_PRIO  9             // above the inference task (8): frames are taken on time
#define CAPTURE_TASK_STACK 4096
#define GRAY_WAIT_MS       1000
#define MIN_DECODE_W       320           // the dataset was QVGA: decode to at least 320x240
#define MIN_DECODE_H       240
#define JPEG_WORK_SIZE     3100          // esp_jpeg's documented internal-RAM scratch size
#define SNAP_W             96
#define SNAP_H             96
#define SNAP_BYTES         (SNAP_W * SNAP_H)

typedef struct {
  uint8_t *buf;
  size_t cap;
  size_t len;
} jpeg_slot_t;

static SemaphoreHandle_t s_mtx = NULL;
// Wakes every reader waiting for a frame (set and cleared at once: a broadcast). Readers used to poll
// with vTaskDelay(pdMS_TO_TICKS(5)), which is 0 ticks at CONFIG_FREERTOS_HZ=100: they spun on the CPU.
static EventGroupHandle_t s_frame_evt = NULL;
#define FRAME_BIT BIT0
static jpeg_slot_t s_slot[2];   // [s_front] is readable, the other one is filled by the capture task
static int s_front = 0;
static _Atomic uint32_t s_seq = 0;    // number of the frame in the front slot, 0 = none yet
static bool s_running = false;
static atomic_bool s_reinit_req = false;

static uint32_t s_fail_count = 0;
static volatile float s_fps = 0;

static StaticSemaphore_t s_snap_mtx_buf;
static SemaphoreHandle_t s_snap_mtx = NULL;
static uint8_t *s_snap = NULL;
static uint32_t s_snap_seq = 0;
static atomic_bool s_snap_ready = false;

static const uint8_t *s_gray_jpeg = NULL;  // JPEG behind the last image_provider_get_gray() (app_task only)
static size_t s_gray_jpeg_len = 0;
#ifndef CONFIG_JD_FASTDECODE_TABLE
// Reusable internal-RAM scratch for tjpgd (safe: only app_task calls image_provider_get_gray).
// When CONFIG_JD_FASTDECODE_TABLE is enabled, tjpgd requires ~65 KB, so let esp_jpeg manage it.
static uint8_t s_jpeg_work[JPEG_WORK_SIZE] __attribute__((aligned(4)));
#endif

static void *psram_alloc(size_t n) {
  return heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
}

static bool slot_reserve(jpeg_slot_t *s, size_t n) {
  if (n <= s->cap) return true;
  n += n / 4;  // headroom: JPEG sizes vary from frame to frame
  uint8_t *b = psram_alloc(n);
  if (b == NULL) return false;
  heap_caps_free(s->buf);
  s->buf = b;
  s->cap = n;
  return true;
}

/* ===================== capture task ===================== */

// Counts a failed capture, logs it (first and every 10th) and restarts the camera after a run of them
static void note_capture_failure(const char *reason) {
  s_fail_count++;
  if (s_fail_count == 1 || s_fail_count % 10 == 0) {
    ESP_LOGE(TAG, "frame capture failed: %s (consecutive failures=%u)", reason, (unsigned)s_fail_count);
  }
  if (s_fail_count % CAPTURE_FAILS_BEFORE_REINIT == 0) {
    ESP_LOGW(TAG, "camera link seems lost after %u failures, reinitializing", (unsigned)s_fail_count);
    (void)app_camera_deinit();
    (void)app_camera_init();  // logs success or the reason of the failure
  }
}

static void capture_task(void *arg) {
  int64_t fps_t0 = esp_timer_get_time();
  int fps_n = 0;
  for (;;) {
    if (atomic_exchange_explicit(&s_reinit_req, false, memory_order_acq_rel)) {
      ESP_LOGW(TAG, "reinitializing camera by request");
      (void)app_camera_deinit();
      (void)app_camera_init();
      s_fail_count = 0;
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb == NULL) {
      note_capture_failure("no frame buffer");
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    if (fb->format != PIXFORMAT_JPEG || fb->len < 4) {
      esp_camera_fb_return(fb);
      note_capture_failure("not a JPEG frame");
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    jpeg_slot_t *back = &s_slot[!s_front];  // only this task touches the back slot
    if (!slot_reserve(back, fb->len)) {
      esp_camera_fb_return(fb);
      note_capture_failure("no memory for the frame copy");
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    memcpy(back->buf, fb->buf, fb->len);
    back->len = fb->len;
    esp_camera_fb_return(fb);

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_front = !s_front;
    uint32_t next_seq = atomic_load_explicit(&s_seq, memory_order_relaxed) + 1u;
    if (next_seq == 0) next_seq = 1u;  // 0 is reserved for "no frame yet"
    atomic_store_explicit(&s_seq, next_seq, memory_order_release);
    xSemaphoreGive(s_mtx);
    xEventGroupSetBits(s_frame_evt, FRAME_BIT);  // releases the readers blocked on the bit
    xEventGroupClearBits(s_frame_evt, FRAME_BIT);

    if (s_fail_count > 0) {
      ESP_LOGI(TAG, "frame capture recovered after %u failures", (unsigned)s_fail_count);
      s_fail_count = 0;
    }
    fps_n++;
    const int64_t now = esp_timer_get_time();
    if (now - fps_t0 >= 2000000) {
      s_fps = fps_n * 1e6f / (float)(now - fps_t0);
      fps_t0 = now;
      fps_n = 0;
    }
  }
}

/* ===================== API ===================== */

esp_err_t image_provider_init(void) {
  if (s_running) return ESP_OK;
  if (s_mtx == NULL) s_mtx = xSemaphoreCreateMutex();
  if (s_frame_evt == NULL) s_frame_evt = xEventGroupCreate();
  if (!atomic_load_explicit(&s_snap_ready, memory_order_relaxed)) {
    if (s_snap_mtx == NULL) s_snap_mtx = xSemaphoreCreateMutexStatic(&s_snap_mtx_buf);
    if (s_snap == NULL) s_snap = psram_alloc(SNAP_BYTES);
    if (s_snap_mtx != NULL && s_snap != NULL) {
      atomic_store_explicit(&s_snap_ready, true, memory_order_release);
    }
  }
  if (s_mtx == NULL || s_frame_evt == NULL) return ESP_ERR_NO_MEM;

  esp_err_t err = app_camera_init();  // logs the reason on failure
  if (err != ESP_OK) return err;
  s_fail_count = 0;
  atomic_store_explicit(&s_reinit_req, false, memory_order_relaxed);
  if (xTaskCreatePinnedToCore(capture_task, "cam_grab", CAPTURE_TASK_STACK, NULL, CAPTURE_TASK_PRIO, NULL,
                              CAPTURE_TASK_CORE) != pdPASS) {
    ESP_LOGE(TAG, "failed to create the capture task");
    app_camera_deinit();
    return ESP_ERR_NO_MEM;
  }
  s_running = true;
  ESP_LOGI(TAG, "capture task started (core %d, priority %d)", CAPTURE_TASK_CORE, CAPTURE_TASK_PRIO);
  return ESP_OK;
}

void image_provider_deinit(void) {
  if (!s_running) {
    (void)app_camera_deinit();
  } else {
    atomic_store_explicit(&s_reinit_req, true, memory_order_release);
  }
}

float image_provider_fps(void) { return s_fps; }

void image_provider_publish_gray(const uint8_t *gray, int w, int h) {
  static uint32_t published_frames = 0;
  if (!gray || w <= 0 || h <= 0) return;
  if (w == SNAP_W && h == SNAP_H && atomic_load_explicit(&s_snap_ready, memory_order_acquire)) {
    if (xSemaphoreTake(s_snap_mtx, pdMS_TO_TICKS(5)) == pdTRUE) {
      memcpy(s_snap, gray, SNAP_BYTES);
      s_snap_seq++;
      xSemaphoreGive(s_snap_mtx);
    }
  }
  published_frames++;
  if (published_frames % 25 == 0) {
    const int total = w * h;
    uint32_t sum = 0;
    uint64_t sum_sq = 0;
    uint8_t vmin = 255, vmax = 0;
    for (int k = 0; k < total; k++) {
      const uint8_t v = gray[k];
      sum += v;
      sum_sq += (uint64_t)v * v;
      if (v < vmin) vmin = v;
      if (v > vmax) vmax = v;
    }
    const float mean = (float)sum / (float)total;
    float var = (float)sum_sq / (float)total - mean * mean;
    if (var < 0.0f) var = 0.0f;
    ESP_LOGI(TAG, "INPUT seq=%u mean=%.1f std=%.1f min=%u max=%u",
             (unsigned)s_snap_seq, mean, sqrtf(var), (unsigned)vmin, (unsigned)vmax);
  }
}

bool image_provider_copy_last_gray(uint8_t *dst, size_t len, uint32_t *seq_out) {
  if (!dst || len < SNAP_BYTES || !atomic_load_explicit(&s_snap_ready, memory_order_acquire)) return false;
  if (xSemaphoreTake(s_snap_mtx, pdMS_TO_TICKS(50)) != pdTRUE) return false;
  const bool ok = (s_snap_seq != 0);
  if (ok) {
    memcpy(dst, s_snap, SNAP_BYTES);
    if (seq_out) *seq_out = s_snap_seq;
  }
  xSemaphoreGive(s_snap_mtx);
  return ok;
}

esp_err_t image_provider_get_jpeg(uint8_t **buf, size_t *cap, size_t *len, uint32_t *seq, uint32_t wait_ms) {
  if (!buf || !cap || !len || !seq) return ESP_ERR_INVALID_ARG;
  if (s_mtx == NULL || s_frame_evt == NULL) return ESP_ERR_INVALID_STATE;
  const int64_t end = esp_timer_get_time() + (int64_t)wait_ms * 1000;
  bool grew_zero_wait = false;
  for (;;) {
    const uint32_t cur_seq = atomic_load_explicit(&s_seq, memory_order_acquire);
    if (cur_seq != 0 && cur_seq != *seq) {
      const int64_t rem_us = end - esp_timer_get_time();
      TickType_t lock_ticks = 0;
      if (rem_us > 0) {
        lock_ticks = pdMS_TO_TICKS((uint32_t)((rem_us + 999) / 1000));
        if (lock_ticks == 0) lock_ticks = 1;  // block (priority inheritance) instead of spinning
      }
      if (xSemaphoreTake(s_mtx, lock_ticks) != pdTRUE) {
        if (wait_ms == 0 || esp_timer_get_time() >= end) return ESP_ERR_TIMEOUT;
        continue;
      }

      bool copied = false;
      size_t need_grow = 0;
      const uint32_t locked_seq = atomic_load_explicit(&s_seq, memory_order_relaxed);
      if (locked_seq != 0 && locked_seq != *seq) {
        const jpeg_slot_t *f = &s_slot[s_front];
        if (f->len <= *cap) {
          memcpy(*buf, f->buf, f->len);
          *len = f->len;
          *seq = locked_seq;
          copied = true;
        } else {
          need_grow = f->len;
        }
      }
      xSemaphoreGive(s_mtx);

      if (copied) return ESP_OK;
      if (need_grow > 0) {
        const size_t new_cap = need_grow + need_grow / 4;
        uint8_t *b = psram_alloc(new_cap);
        if (b == NULL) return ESP_ERR_NO_MEM;
        heap_caps_free(*buf);
        *buf = b;
        *cap = new_cap;
        if (wait_ms == 0) {
          if (grew_zero_wait) return ESP_ERR_TIMEOUT;
          grew_zero_wait = true;
          continue;  // allow one nonblocking reacquisition after buffer growth
        }
        if (esp_timer_get_time() >= end) return ESP_ERR_TIMEOUT;
        continue;  // reacquire mutex and recheck latest slot/size
      }
    }
    if (esp_timer_get_time() >= end) return ESP_ERR_TIMEOUT;
    // Sleep until the next frame. At most 1 tick, so a frame that arrives between the check above
    // and this wait (its broadcast missed) costs one tick, not a frame period.
    (void)xEventGroupWaitBits(s_frame_evt, FRAME_BIT, pdFALSE, pdFALSE, 1);
  }
}

/* ===================== frame for the model ===================== */

bool image_provider_last_jpeg(const uint8_t **buf, size_t *len) {
  if (!buf || !len || s_gray_jpeg == NULL) return false;
  *buf = s_gray_jpeg;
  *len = s_gray_jpeg_len;
  return true;
}

// Bounds-checked SOF0 dimension parser (avoids unbounded reads in esp_jpeg_get_image_info).
static bool parse_jpeg_sof0(const uint8_t *data, size_t size, uint16_t *w, uint16_t *h) {
  if (!data || !w || !h || size < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
  size_t ofs = 2;
  while (ofs + 1 < size) {
    if (data[ofs] != 0xFF) return false;
    while (ofs < size && data[ofs] == 0xFF) ofs++;
    if (ofs >= size) return false;
    const uint8_t marker = data[ofs++];
    if (marker == 0x00 || marker == 0xD9 || marker == 0xDA) return false;  // SOS/EOI before SOF0
    if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) continue;    // standalone marker
    if (ofs + 2 > size) return false;
    const size_t seg_len = ((size_t)data[ofs] << 8) | data[ofs + 1];
    if (seg_len < 2 || ofs + seg_len > size) return false;
    if (marker == 0xC0) {  // SOF0 baseline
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

// Smallest decode (1/8, 1/4, 1/2, 1/1) that still gives at least 320x240, like the dataset
static esp_jpeg_image_scale_t pick_scale(int w, int h) {
  if ((w >> 3) >= MIN_DECODE_W && (h >> 3) >= MIN_DECODE_H) return JPEG_IMAGE_SCALE_1_8;
  if ((w >> 2) >= MIN_DECODE_W && (h >> 2) >= MIN_DECODE_H) return JPEG_IMAGE_SCALE_1_4;
  if ((w >> 1) >= MIN_DECODE_W && (h >> 1) >= MIN_DECODE_H) return JPEG_IMAGE_SCALE_1_2;
  return JPEG_IMAGE_SCALE_0;
}

#if USE_FUSED_ROM_JPEG
typedef struct {
  const uint8_t *data;
  size_t size;
  size_t pos;
  gray_reduce_ctx_t *reduce;
} fused_jpeg_ctx_t;

// Reusable reducer state (safe: only app_task calls image_provider_get_gray).
static gray_reduce_ctx_t s_gray_reduce;
static uint16_t *s_rgb_strip = NULL;  // RGB accumulators (PSRAM, 9 KB), allocated on the first color frame

static UINT fused_jpeg_in_cb(JDEC *jd, BYTE *buff, UINT nbyte) {
  fused_jpeg_ctx_t *ctx = (fused_jpeg_ctx_t *)jd->device;
  if (!ctx || ctx->pos >= ctx->size) return 0;
  size_t avail = ctx->size - ctx->pos;
  size_t take = (nbyte < avail) ? (size_t)nbyte : avail;
  if (buff) {
    memcpy(buff, ctx->data + ctx->pos, take);
  }
  ctx->pos += take;
  return (UINT)take;
}

static UINT fused_jpeg_out_cb(JDEC *jd, void *bitmap, JRECT *rect) {
  fused_jpeg_ctx_t *ctx = (fused_jpeg_ctx_t *)jd->device;
  if (!ctx || !ctx->reduce || !bitmap || !rect) return 0;
  return gray_reduce_tile_rgb888(ctx->reduce, (const uint8_t *)bitmap,
                                 (int)rect->left, (int)rect->top,
                                 (int)rect->right, (int)rect->bottom) ? 1u : 0u;
}

// Attempts fused full-scale ROM TJpgDec -> center-crop -> box-average reduction (gray, plus RGB when rgb != NULL).
// Returns: ESP_OK on success, ESP_ERR_NOT_SUPPORTED to fall back to legacy path, ESP_FAIL on corrupt JPEG,
// ESP_ERR_NO_MEM if the RGB accumulators cannot be allocated.
static esp_err_t decode_gray_fused(const uint8_t *jpg, size_t len, int out_w, int out_h, uint8_t *out, uint8_t *rgb,
                                   int *dec_w, int *dec_h) {
  JDEC jdec;
  fused_jpeg_ctx_t ctx = {.data = jpg, .size = len, .pos = 0, .reduce = &s_gray_reduce};
  const JRESULT prep = jd_prepare(&jdec, fused_jpeg_in_cb, s_jpeg_work, sizeof(s_jpeg_work), &ctx);
  if (prep != JDR_OK) return ESP_FAIL;

  const int w = (int)jdec.width;
  const int h = (int)jdec.height;
  if (pick_scale(w, h) != JPEG_IMAGE_SCALE_0) return ESP_ERR_NOT_SUPPORTED;
  if (!gray_reduce_init(&s_gray_reduce, w, h, out_w, out_h, out)) return ESP_ERR_NOT_SUPPORTED;
  if (rgb != NULL) {
    if (s_rgb_strip == NULL) {
      s_rgb_strip = psram_alloc(GRAY_REDUCE_RGB_STRIP_ELEMS * sizeof(uint16_t));
      if (s_rgb_strip == NULL) {
        ESP_LOGE(TAG, "no memory for the RGB reducer (%u bytes)", (unsigned)(GRAY_REDUCE_RGB_STRIP_ELEMS * sizeof(uint16_t)));
        return ESP_ERR_NO_MEM;
      }
    }
    if (!gray_reduce_enable_rgb(&s_gray_reduce, rgb, s_rgb_strip)) return ESP_ERR_NOT_SUPPORTED;
  }

  const JRESULT dec = jd_decomp(&jdec, fused_jpeg_out_cb, 0);
  if (dec != JDR_OK || !gray_reduce_finish(&s_gray_reduce)) return ESP_FAIL;

  *dec_w = w;
  *dec_h = h;
  return ESP_OK;
}
#endif

esp_err_t image_provider_get_gray(int out_w, int out_h, uint8_t *out) {
  return image_provider_get_frame(out_w, out_h, out, NULL);
}

esp_err_t image_provider_get_frame(int out_w, int out_h, uint8_t *out, uint8_t *out_rgb) {
  s_gray_jpeg = NULL;
  s_gray_jpeg_len = 0;
  static uint8_t *jpg = NULL;  // only the application task calls this
  static size_t jpg_cap = 0;
  static uint32_t seq = 0;
  static uint8_t *rgb = NULL;  // decoded frame, RGB888 (legacy fallback path)
  static size_t rgb_cap = 0;
  static uint32_t timeouts = 0;
  static bool first_logged = false;

  if (out == NULL || out_w <= 0 || out_h <= 0) {
    ESP_LOGE(TAG, "invalid arguments: out=%p size=%dx%d", (void *)out, out_w, out_h);
    return ESP_ERR_INVALID_ARG;
  }
  if (!s_running) return ESP_ERR_INVALID_STATE;

  size_t len = 0;
  esp_err_t err = image_provider_get_jpeg(&jpg, &jpg_cap, &len, &seq, GRAY_WAIT_MS);
  if (err != ESP_OK) {
    timeouts++;
    if (timeouts == 1 || timeouts % 10 == 0) {
      ESP_LOGE(TAG, "no new camera frame: %s (consecutive=%u)", esp_err_to_name(err), (unsigned)timeouts);
    }
    return err;
  }
  timeouts = 0;

  const int64_t t0 = esp_timer_get_time();
  uint16_t raw_w = 0, raw_h = 0;
  if (!parse_jpeg_sof0(jpg, len, &raw_w, &raw_h)) {
    ESP_LOGW(TAG, "corrupt JPEG frame (%u bytes), skipped", (unsigned)len);
    return ESP_FAIL;
  }
  const esp_jpeg_image_scale_t scale = pick_scale(raw_w, raw_h);
#if USE_FUSED_ROM_JPEG
  if (scale == JPEG_IMAGE_SCALE_0) {
    int fused_w = 0, fused_h = 0;
    const esp_err_t ferr = decode_gray_fused(jpg, len, out_w, out_h, out, out_rgb, &fused_w, &fused_h);
    if (ferr == ESP_OK) {
      if (!first_logged) {
        first_logged = true;
        const int S = (fused_w < fused_h) ? fused_w : fused_h;
        ESP_LOGI(TAG, "first frame (fused): JPEG %u bytes, decoded %dx%d (1/1), crop %d -> %dx%d %s in %d ms",
                 (unsigned)len, fused_w, fused_h, S, out_w, out_h, out_rgb ? "gray+RGB" : "gray",
                 (int)((esp_timer_get_time() - t0) / 1000));
      }
      s_gray_jpeg = jpg;
      s_gray_jpeg_len = len;
      return ESP_OK;
    }
    if (ferr == ESP_FAIL) {
      ESP_LOGW(TAG, "corrupt JPEG frame (%u bytes), skipped", (unsigned)len);
      return ESP_FAIL;
    }
    if (ferr == ESP_ERR_NO_MEM) return ferr;
    /* ferr == ESP_ERR_NOT_SUPPORTED -> fall through to legacy general decode path */
  }
#endif
  esp_jpeg_image_cfg_t cfg = {
      .indata = jpg,
      .indata_size = len,
      .out_format = JPEG_IMAGE_FORMAT_RGB888,
      .out_scale = scale,
#ifndef CONFIG_JD_FASTDECODE_TABLE
      .advanced = {.working_buffer = s_jpeg_work, .working_buffer_size = sizeof(s_jpeg_work)},
#endif
  };
  const uint32_t sw = (uint32_t)raw_w >> cfg.out_scale;
  const uint32_t sh = (uint32_t)raw_h >> cfg.out_scale;
  if (sw == 0 || sh == 0 || sw > (SIZE_MAX / 3u) / sh) return ESP_FAIL;
  const size_t need_bytes = (size_t)sw * (size_t)sh * 3u;
  if (need_bytes > rgb_cap) {
    heap_caps_free(rgb);
    rgb = psram_alloc(need_bytes);
    rgb_cap = rgb ? need_bytes : 0;
    if (rgb == NULL) {
      ESP_LOGE(TAG, "no memory for the decoded frame (%u bytes)", (unsigned)need_bytes);
      return ESP_ERR_NO_MEM;
    }
  }
  esp_jpeg_image_output_t info;
  cfg.outbuf = rgb;
  cfg.outbuf_size = rgb_cap;
  if (esp_jpeg_decode(&cfg, &info) != ESP_OK || info.width == 0 || info.height == 0) {
    ESP_LOGW(TAG, "JPEG decode failed (%u bytes), frame skipped", (unsigned)len);
    return ESP_FAIL;
  }

  // Center square, box-averaged to out_w x out_h; gray = 0.299 R + 0.587 G + 0.114 B (as OpenCV)
  const int W = info.width, H = info.height;
  const int S = (W < H) ? W : H;
  const int x0 = (W - S) / 2, y0 = (H - S) / 2;
  for (int i = 0; i < out_h; i++) {
    int ys = y0 + i * S / out_h, ye = y0 + (i + 1) * S / out_h;
    if (ye <= ys) ye = ys + 1;
    for (int j = 0; j < out_w; j++) {
      int xs = x0 + j * S / out_w, xe = x0 + (j + 1) * S / out_w;
      if (xe <= xs) xe = xs + 1;
      uint32_t sum = 0, sr = 0, sg = 0, sb = 0;
      for (int y = ys; y < ye; y++) {
        const uint8_t *p = rgb + ((size_t)y * W + xs) * 3;
        for (int x = xs; x < xe; x++, p += 3) {
          sum += (77u * p[0] + 150u * p[1] + 29u * p[2]) >> 8;
          sr += p[0];
          sg += p[1];
          sb += p[2];
        }
      }
      const uint32_t area = (uint32_t)((ye - ys) * (xe - xs));
      out[i * out_w + j] = (uint8_t)(sum / area);
      if (out_rgb != NULL) {  // same bins, each channel averaged separately (= gray_reduce RGB output)
        uint8_t *q = out_rgb + ((size_t)i * out_w + j) * 3;
        q[0] = (uint8_t)(sr / area);
        q[1] = (uint8_t)(sg / area);
        q[2] = (uint8_t)(sb / area);
      }
    }
  }

  if (!first_logged) {
    first_logged = true;
    ESP_LOGI(TAG, "first frame: JPEG %u bytes, decoded %dx%d (1/%d), crop %d -> %dx%d %s in %d ms",
             (unsigned)len, W, H, 1 << cfg.out_scale, S, out_w, out_h, out_rgb ? "gray+RGB" : "gray",
             (int)((esp_timer_get_time() - t0) / 1000));
  }
  s_gray_jpeg = jpg;
  s_gray_jpeg_len = len;
  return ESP_OK;
}
