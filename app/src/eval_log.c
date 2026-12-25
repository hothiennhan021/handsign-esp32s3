/* Frame ring and web endpoints behind the Đúng / Sai ratings (see eval_log.h). */
#include "eval_log.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"

#include "web_ui.h"

static const char *TAG = "eval_log";

#define RING_FRAMES    48             // ~10 s at 5 inferences per second, 1.2 MB of PSRAM
#define JPEG_SLOT      (16 * 1024)    // a QVGA frame at quality 12 is 4..10 KB
#define MAX_REPLY      24             // frames per /eval reply: ~10 KB, fits the TCP send buffer
#define FRAME_JSON_MAX 1152           // includes all SF_MAX_CLASSES EMA entries
#define INFO_JSON_MAX  2048
#define EVAL_JSON_CAP  (INFO_JSON_MAX + MAX_REPLY * FRAME_JSON_MAX)
#define EVAL_IMG_CAP   (EVAL_GRAY_BYTES + JPEG_SLOT)
#define SEQ_MAX        UINT64_C(9007199254740991)  // largest exact safe JSON integer in the browser

extern const char eval_js_start[] asm("_binary_eval_js_start");

static eval_info_t s_info;
static StaticSemaphore_t s_mtx_buf;
static SemaphoreHandle_t s_mtx = NULL;
static eval_frame_t *s_frames = NULL;     // [RING_FRAMES], frame seq is in slot seq % RING_FRAMES
static uint8_t *s_gray = NULL;            // [RING_FRAMES][EVAL_GRAY_BYTES]
static uint8_t *s_jpeg = NULL;            // [RING_FRAMES][JPEG_SLOT]
static eval_frame_t *s_tx_frames = NULL;  // [MAX_REPLY], preallocated scratch for /eval
static char *s_tx_json = NULL;            // [EVAL_JSON_CAP], preallocated scratch for /eval
static uint8_t *s_tx_img = NULL;          // [EVAL_IMG_CAP], preallocated scratch for /eval_img
static atomic_bool s_tx_busy = false;     // re-entrancy guard for single-task httpd scratch
static uint64_t s_last_seq = 0;           // protected by s_mtx
static uint32_t s_count = 0;            // occupied slots, protected by s_mtx
static uint32_t s_boot_id;              // immutable after s_ready is published
static atomic_bool s_ready = false;

static void *psram_alloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }

esp_err_t eval_log_init(const eval_info_t *info) {
  if (atomic_load(&s_ready)) return ESP_ERR_INVALID_STATE;
  if (!info || !info->labels || info->num_classes < 1 || info->num_classes > SF_MAX_CLASSES) return ESP_ERR_INVALID_ARG;
  s_info = *info;
  s_mtx = xSemaphoreCreateMutexStatic(&s_mtx_buf);
  s_frames = heap_caps_calloc(RING_FRAMES, sizeof(*s_frames), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_gray = psram_alloc(RING_FRAMES * EVAL_GRAY_BYTES);
  s_jpeg = psram_alloc(RING_FRAMES * JPEG_SLOT);
  s_tx_frames = psram_alloc(MAX_REPLY * sizeof(*s_tx_frames));
  s_tx_json = psram_alloc(EVAL_JSON_CAP);
  s_tx_img = psram_alloc(EVAL_IMG_CAP);
  if (!s_frames || !s_gray || !s_jpeg || !s_tx_frames || !s_tx_json || !s_tx_img) {
    heap_caps_free(s_frames);
    heap_caps_free(s_gray);
    heap_caps_free(s_jpeg);
    heap_caps_free(s_tx_frames);
    heap_caps_free(s_tx_json);
    heap_caps_free(s_tx_img);
    s_frames = s_tx_frames = NULL;
    s_gray = s_jpeg = s_tx_img = NULL;
    s_tx_json = NULL;
    return ESP_ERR_NO_MEM;
  }
  s_boot_id = esp_random();
  if (s_boot_id == 0) s_boot_id = 1;
  atomic_store(&s_tx_busy, false);
  atomic_store(&s_ready, true);
  return ESP_OK;
}

uint32_t eval_log_boot_id(void) {
  return atomic_load(&s_ready) ? s_boot_id : 0;
}

uint64_t eval_log_push(const eval_frame_t *f, const uint8_t *gray, const uint8_t *jpeg, size_t jpeg_len) {
  if (!f || !gray || !atomic_load(&s_ready)) return 0;
  if (xSemaphoreTake(s_mtx, 1) != pdTRUE) return 0;
  if (s_last_seq == SEQ_MAX) {
    xSemaphoreGive(s_mtx);
    return 0;
  }
  const uint64_t seq = s_last_seq + 1;
  const size_t i = seq % RING_FRAMES;
  s_frames[i] = *f;
  s_frames[i].seq = seq;
  memcpy(s_gray + i * EVAL_GRAY_BYTES, gray, EVAL_GRAY_BYTES);
  if (jpeg && jpeg_len > 0 && jpeg_len <= JPEG_SLOT) {
    memcpy(s_jpeg + i * JPEG_SLOT, jpeg, jpeg_len);
    s_frames[i].jpeg_len = (uint16_t)jpeg_len;
  } else {
    s_frames[i].jpeg_len = 0;
  }
  s_last_seq = seq;
  if (s_count < RING_FRAMES) s_count++;
  xSemaphoreGive(s_mtx);
  return seq;
}

/* ===================== web ===================== */

typedef struct {
  char *buf;
  size_t cap, len;
  bool overflow;
} out_t;

static void __attribute__((format(printf, 2, 3))) put(out_t *o, const char *fmt, ...) {
  if (o->overflow) return;
  va_list ap;
  va_start(ap, fmt);
  const int n = vsnprintf(o->buf + o->len, o->cap - o->len, fmt, ap);
  va_end(ap);
  if (n < 0 || (size_t)n >= o->cap - o->len) o->overflow = true;
  else o->len += (size_t)n;
}

// A missing parameter leaves the caller's default in place.
static bool query_uint(const char *query, const char *key, uint64_t *value) {
  char v[21];
  if (*query == '\0') return true;
  const esp_err_t err = httpd_query_key_value(query, key, v, sizeof(v));
  if (err == ESP_ERR_NOT_FOUND) return true;
  if (err != ESP_OK || v[0] == '\0') return false;
  uint64_t n = 0;
  for (const char *p = v; *p; p++) {
    if (*p < '0' || *p > '9') return false;
    const unsigned digit = (unsigned)(*p - '0');
    if (n > (SEQ_MAX - digit) / 10) return false;
    n = n * 10 + digit;
  }
  *value = n;
  return true;
}

// Evidence requests must identify the boot that supplied the displayed sequence.
static const char *boot_query_error(const char *query) {
  char v[9];
  if (!*query || httpd_query_key_value(query, "boot", v, sizeof(v)) != ESP_OK || strlen(v) != 8)
    return "400 Bad Request";
  for (const char *p = v; *p; p++) {
    if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')))
      return "400 Bad Request";
  }
  return strtoul(v, NULL, 16) == s_boot_id ? NULL : "409 Conflict";
}

static esp_err_t reply_status(httpd_req_t *req, const char *status) {
  httpd_resp_set_status(req, status);
  return httpd_resp_send(req, NULL, 0);
}

static esp_err_t send_bytes(httpd_req_t *req, const char *type, const void *data, size_t len) {
  esp_err_t err = httpd_resp_set_type(req, type);
  if (err == ESP_OK) err = httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  if (err == ESP_OK) err = httpd_resp_send(req, data, (ssize_t)len);
  return err;
}

static void put_json_str(out_t *o, const char *s) {
  if (o->overflow) return;
  const size_t remaining = o->cap - o->len;
  // Reserve two bytes per input byte plus the quotes and terminator.
  if (remaining < 3 || (s && strlen(s) > (remaining - 3) / 2)) {
    o->overflow = true;
    return;
  }
  web_ui_json_str(o->buf + o->len, remaining, s);
  o->len += strlen(o->buf + o->len);
}

static void put_info(out_t *o) {
  const sign_filter_cfg_t *c = &s_info.filter;
  const esp_app_desc_t *app = esp_app_get_description();
  char built[sizeof(app->date) + sizeof(app->time)];
  snprintf(built, sizeof(built), "%s %s", app->date, app->time);
  put(o, "{\"boot\":\"%08x\",\"fw\":", (unsigned)s_boot_id);
  put_json_str(o, app->version);
  put(o, ",\"built\":");
  put_json_str(o, built);
  put(o, ",\"model_bytes\":%u,\"model_crc32\":\"%08x\",\"raw_scale\":%.9g,",
      (unsigned)s_info.model_bytes, (unsigned)s_info.model_crc32, (double)s_info.raw_scale);
  put(o, "\"filter\":{\"alpha_pct\":%d,\"enter_pct\":%u,\"stay_pct\":%u,\"margin_pct\":%u,\"hold_ms\":%u,"
         "\"grace_frames\":%u,\"stale_ms\":%u,\"cmd_enter_pct\":%u,\"cmd_hold_ms\":%u},\"labels\":[",
      (int)(c->alpha * 100.0f + 0.5f), c->enter_pct, c->stay_pct, c->margin_pct, (unsigned)(c->hold_us / 1000),
      c->grace_frames, (unsigned)(c->stale_us / 1000), c->cmd_enter_pct, (unsigned)(c->cmd_hold_us / 1000));
  for (int k = 0; k < s_info.num_classes; k++) {
    if (k) put(o, ",");
    put_json_str(o, s_info.labels[k]);
  }
  put(o, "]}");
}

static void put_frame(out_t *o, const eval_frame_t *f) {
  static const char *const EV[] = {"", "HOLD", "ACC", "REL"};  // sf_event_t
  put(o, "{\"sq\":%" PRIu64 ",\"gen\":%" PRIu64 ",\"t\":%u,\"mi\":%u,\"mass\":%u,\"c1\":%d,\"p1\":%u,\"c2\":%d,\"p2\":%u,"
         "\"ev\":\"%s\",\"c\":%d,\"e1\":%u,\"e2\":%u,\"held\":%u,\"miss\":%u,\"lat\":%d,\"cap\":%u,\"inf\":%u,\"jl\":%u,\"raw\":\"",
      f->seq, f->gen, (unsigned)f->t_ms, f->mode, f->mass, f->top_cls[0], f->top_pct[0], f->top_cls[1],
      f->top_pct[1], f->event < 4 ? EV[f->event] : "", f->cls, f->ema_pct[0], f->ema_pct[1],
      (unsigned)f->held_ms, f->miss, f->latched, f->capture_ms, f->infer_ms, f->jpeg_len);
  for (int k = 0; k < s_info.num_classes; k++) put(o, "%02x", f->raw[k]);
  put(o, "\",\"ema\":[");
  bool first = true;
  for (int k = 0; k < s_info.num_classes; k++) {
    if (f->ema[k] < 50) continue;  // below 0.5%
    put(o, "%s[%d,%u,%u]", first ? "" : ",", k, f->ema[k], f->ema_rounded[k]);
    first = false;
  }
  put(o, "]}");
}

// Copies up to n retained frames at or before upto, oldest first.
static int copy_frames(eval_frame_t *dst, uint32_t n, uint64_t upto) {
  if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) != pdTRUE) return -1;
  const uint64_t last = upto < s_last_seq ? upto : s_last_seq;
  const uint64_t first = s_last_seq - s_count + 1;
  const uint64_t available = last >= first ? last - first + 1 : 0;
  if (n > available) n = (uint32_t)available;
  for (uint32_t k = 0; k < n; k++) {
    dst[k] = s_frames[(last - n + 1 + k) % RING_FRAMES];
  }
  xSemaphoreGive(s_mtx);
  return (int)n;
}

static esp_err_t eval_handler(httpd_req_t *req) {
  if (!atomic_load(&s_ready)) return reply_status(req, "503 Service Unavailable");
  char q[64] = "";
  const esp_err_t query_err = httpd_req_get_url_query_str(req, q, sizeof(q));
  uint64_t requested = UINT64_MAX, upto = SEQ_MAX;
  if ((query_err != ESP_OK && query_err != ESP_ERR_NOT_FOUND) ||
      !query_uint(q, "n", &requested) || !query_uint(q, "upto", &upto))
    return reply_status(req, "400 Bad Request");
  uint32_t n = 0;
  if (requested != UINT64_MAX) {
    if (requested == 0) return reply_status(req, "400 Bad Request");
    const char *error = boot_query_error(q);
    if (error) return reply_status(req, error);
    n = requested > MAX_REPLY ? MAX_REPLY : (uint32_t)requested;
  } else if (q[0] != '\0') {
    return reply_status(req, "400 Bad Request");
  }

  if (atomic_exchange(&s_tx_busy, true)) return reply_status(req, "503 Service Unavailable");

  out_t o = {.buf = s_tx_json, .cap = INFO_JSON_MAX + n * FRAME_JSON_MAX};
  eval_frame_t *frames = n ? s_tx_frames : NULL;
  esp_err_t err = ESP_OK;
  if (n == 0) {
    put_info(&o);
  } else {
    const int got = copy_frames(frames, n, upto);
    if (got < 0) {
      atomic_store(&s_tx_busy, false);
      return reply_status(req, "503 Service Unavailable");
    }
    put(&o, "{\"boot\":\"%08x\",\"frames\":[", (unsigned)s_boot_id);
    for (int k = 0; k < got; k++) {
      if (k) put(&o, ",");
      put_frame(&o, &frames[k]);
    }
    put(&o, "]}");
  }
  if (o.overflow) {
    ESP_LOGE(TAG, "GET /eval: reply larger than %u bytes", (unsigned)o.cap);
    err = reply_status(req, "500 Internal Server Error");
  } else {
    err = send_bytes(req, "application/json; charset=utf-8", o.buf, o.len);
  }
  atomic_store(&s_tx_busy, false);
  return err;
}

static esp_err_t eval_img_handler(httpd_req_t *req) {
  if (!atomic_load(&s_ready)) return reply_status(req, "503 Service Unavailable");
  char q[64];
  uint64_t seq = 0;
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK || !query_uint(q, "sq", &seq) || seq == 0)
    return reply_status(req, "400 Bad Request");
  const char *error = boot_query_error(q);
  if (error) return reply_status(req, error);
  if (atomic_exchange(&s_tx_busy, true)) return reply_status(req, "503 Service Unavailable");

  const size_t i = seq % RING_FRAMES;
  uint8_t *buf = s_tx_img;
  size_t len = 0;
  const bool locked = xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE;
  if (locked) {
    if (s_frames[i].seq == seq) {
      const size_t jlen = s_frames[i].jpeg_len;
      memcpy(buf, s_gray + i * EVAL_GRAY_BYTES, EVAL_GRAY_BYTES);
      memcpy(buf + EVAL_GRAY_BYTES, s_jpeg + i * JPEG_SLOT, jlen);
      len = EVAL_GRAY_BYTES + jlen;
    }
    xSemaphoreGive(s_mtx);
  }
  const esp_err_t err = len ? send_bytes(req, "application/octet-stream", buf, len)
                            : reply_status(req, locked ? "404 Not Found" : "503 Service Unavailable");
  atomic_store(&s_tx_busy, false);
  return err;
}

static esp_err_t eval_js_handler(httpd_req_t *req) {
  return send_bytes(req, "text/javascript; charset=utf-8", eval_js_start, strlen(eval_js_start));
}

esp_err_t eval_log_register_web(void) {
  static const httpd_uri_t uris[] = {
      {.uri = "/eval.js", .method = HTTP_GET, .handler = eval_js_handler},
      {.uri = "/eval", .method = HTTP_GET, .handler = eval_handler},
      {.uri = "/eval_img", .method = HTTP_GET, .handler = eval_img_handler},
  };
  for (size_t k = 0; k < sizeof(uris) / sizeof(uris[0]); k++) {
    const esp_err_t err = web_ui_add_handler(&uris[k]);
    if (err != ESP_OK) return err;
  }
  return ESP_OK;
}
