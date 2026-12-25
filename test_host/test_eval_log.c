/* Test the actual ring and endpoint handlers with in-memory IDF shims. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_INVALID_STATE, ESP_ERR_INVALID_ARG, ESP_ERR_NO_MEM, ESP_ERR_NOT_FOUND };
enum { MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2 };
enum { pdTRUE = 1, HTTP_GET = 0 };
#define pdMS_TO_TICKS(ms) (ms)
#define ESP_LOGE(tag, ...) ((void)(tag))

typedef bool StaticSemaphore_t;
typedef StaticSemaphore_t *SemaphoreHandle_t;
static bool mutex_busy;

static SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *mtx) {
  return mtx;
}

static int xSemaphoreTake(SemaphoreHandle_t mtx, unsigned ticks) {
  assert(ticks > 0);
  if (mutex_busy) return 0;
  assert(!*mtx);
  *mtx = true;
  return pdTRUE;
}

static void xSemaphoreGive(SemaphoreHandle_t mtx) {
  assert(*mtx);
  *mtx = false;
}

static unsigned alloc_calls;

static void *heap_caps_malloc(size_t n, unsigned caps) {
  assert(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  alloc_calls++;
  return malloc(n);
}

static void *heap_caps_calloc(size_t n, size_t size, unsigned caps) {
  assert(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  alloc_calls++;
  return calloc(n, size);
}

#define heap_caps_free free

static uint32_t random_boot_id = 0xcafe12ab;
static uint32_t esp_random(void) { return random_boot_id; }

typedef struct { char version[32], date[16], time[16]; } esp_app_desc_t;
static const esp_app_desc_t *esp_app_get_description(void) {
  static const esp_app_desc_t desc = {"host\"\\test", "2026\"-12-08", "00:00\\00"};
  return &desc;
}

typedef struct {
  const char *query;
  const char *status;
  size_t len;
  char body[32768];
} httpd_req_t;

typedef struct {
  const char *uri;
  int method;
  esp_err_t (*handler)(httpd_req_t *);
} httpd_uri_t;

static esp_err_t web_ui_add_handler(const httpd_uri_t *uri) {
  assert(uri->handler && uri->method == HTTP_GET);
  return ESP_OK;
}

static esp_err_t httpd_req_get_url_query_str(httpd_req_t *req, char *out, size_t size) {
  if (!req->query) return ESP_ERR_NOT_FOUND;
  if (strlen(req->query) >= size) return ESP_ERR_INVALID_ARG;
  strcpy(out, req->query);
  return ESP_OK;
}

static esp_err_t httpd_query_key_value(const char *query, const char *key, char *out, size_t size) {
  const size_t key_len = strlen(key);
  while (*query) {
    const size_t len = strcspn(query, "&");
    if (len > key_len && query[key_len] == '=' && strncmp(query, key, key_len) == 0) {
      const size_t value_len = len - key_len - 1;
      if (value_len >= size) return ESP_ERR_INVALID_ARG;
      memcpy(out, query + key_len + 1, value_len);
      out[value_len] = '\0';
      return ESP_OK;
    }
    query += len;
    if (*query == '&') query++;
  }
  return ESP_ERR_NOT_FOUND;
}

static esp_err_t httpd_resp_set_status(httpd_req_t *req, const char *status) {
  req->status = status;
  return ESP_OK;
}

static esp_err_t httpd_resp_set_type(httpd_req_t *req, const char *type) {
  assert(req && type);
  return ESP_OK;
}

static esp_err_t httpd_resp_set_hdr(httpd_req_t *req, const char *key, const char *value) {
  assert(req && key && value);
  return ESP_OK;
}

static esp_err_t httpd_resp_send(httpd_req_t *req, const char *data, ssize_t len) {
  assert(len >= 0 && (size_t)len < sizeof(req->body));
  if (len) memcpy(req->body, data, (size_t)len);
  req->body[len] = '\0';
  req->len = (size_t)len;
  return ESP_OK;
}

#include "../app/src/eval_log.c"
const char eval_js_start[] = "";

static void free_eval_buffers(void) {
  free(s_frames);
  free(s_gray);
  free(s_jpeg);
  free(s_tx_frames);
  free(s_tx_json);
  free(s_tx_img);
  s_frames = s_tx_frames = NULL;
  s_gray = s_jpeg = s_tx_img = NULL;
  s_tx_json = NULL;
}

static void request(esp_err_t (*handler)(httpd_req_t *), httpd_req_t *req,
                    const char *query, const char *status) {
  req->query = query;
  req->status = "200 OK";
  assert(handler(req) == ESP_OK);
  assert(strcmp(req->status, status) == 0);
}

static void expect_frames(const char *json, uint64_t first, uint32_t count) {
  for (uint32_t k = 0; k < count; k++) {
    char field[32];
    snprintf(field, sizeof(field), "\"sq\":%" PRIu64 ",", first + k);
    json = strstr(json, "\"sq\":");
    assert(json && strncmp(json, field, strlen(field)) == 0);
    json += strlen(field);
  }
  assert(!strstr(json, "\"sq\":"));
}

#define BOOT "&boot=cafe12ab"

int main(void) {
  static httpd_req_t req;
  static uint8_t gray[EVAL_GRAY_BYTES];
  const uint8_t jpeg[] = {0xff, 0xd8, 0xff, 0xd9};
  const char *const labels[] = {"A\"\\"};
  const eval_info_t info = {.labels = labels, .num_classes = 1, .raw_scale = 0.00390625f};
  eval_frame_t frame = {.gen = 12, .raw = {16}, .ema = {5460}, .ema_rounded = {55}};
  assert(eval_log_boot_id() == 0);
  assert(eval_log_push(&frame, gray, jpeg, sizeof(jpeg)) == 0);
  assert(eval_log_init(&info) == ESP_OK);
  assert(eval_log_boot_id() == random_boot_id);
  assert(eval_log_register_web() == ESP_OK);
  const unsigned alloc_after_init = alloc_calls;
  request(eval_handler, &req, NULL, "200 OK");
  assert(alloc_calls == alloc_after_init);
  assert(strstr(req.body, "\"boot\":\"cafe12ab\","));
  assert(strstr(req.body, "\"raw_scale\":0.00390625,"));
  puts(req.body);  // The runner parses the actual JSON and checks the escaped values.
  request(eval_handler, &req, "n=24", "400 Bad Request");
  request(eval_handler, &req, "n=0", "400 Bad Request");
  request(eval_handler, &req, "n=0" BOOT, "400 Bad Request");
  request(eval_handler, &req, "upto=1" BOOT, "400 Bad Request");
  request(eval_handler, &req, "boot=cafe12ab", "400 Bad Request");
  request(eval_handler, &req, "n=24&boot=cafe12ag", "400 Bad Request");
  request(eval_handler, &req, "n=24&boot=cafe12a", "400 Bad Request");
  request(eval_handler, &req, "n=24&boot=0cafe12ab", "400 Bad Request");
  request(eval_handler, &req, "n=24&boot=00000000", "409 Conflict");
  request(eval_handler, &req, "n=24&boot=CAFE12AB", "200 OK");
  assert(strstr(req.body, "\"boot\":\"cafe12ab\","));
  expect_frames(req.body, 0, 0);

  const uint64_t start = UINT32_MAX - 26;
  s_last_seq = start;  // seed near rollover without pushing billions of frames
  assert(eval_log_push(&frame, gray, jpeg, sizeof(jpeg)) == start + 1);
  request(eval_handler, &req, "n=24" BOOT, "200 OK");
  expect_frames(req.body, start + 1, 1);
  mutex_busy = true;
  assert(eval_log_push(&frame, gray, jpeg, sizeof(jpeg)) == 0);
  request(eval_handler, &req, "n=24" BOOT, "503 Service Unavailable");
  request(eval_img_handler, &req, "sq=4294967296" BOOT, "503 Service Unavailable");
  mutex_busy = false;

  for (unsigned k = 2; k <= 55; k++) {
    memset(gray, (int)k, sizeof(gray));
    frame.t_ms = k;
    assert(eval_log_push(&frame, gray, jpeg, sizeof(jpeg)) == start + k);
  }
  request(eval_handler, &req, "n=99" BOOT, "200 OK");
  expect_frames(req.body, start + 32, 24);
  request(eval_handler, &req, "n=24&upto=4294967295" BOOT, "200 OK");
  expect_frames(req.body, start + 8, 19);
  request(eval_handler, &req, "n=24&upto=4294967302" BOOT, "200 OK");
  expect_frames(req.body, start + 10, 24);
  assert(strstr(req.body, "\"gen\":12,") && strstr(req.body, "[0,5460,55]"));
  request(eval_handler, &req, "n=24&upto=4294967276" BOOT, "200 OK");
  expect_frames(req.body, 0, 0);
  request(eval_handler, &req, "n=24&upto=9007199254740991" BOOT, "200 OK");
  expect_frames(req.body, start + 32, 24);
  request(eval_handler, &req, "n=24&upto=9007199254740992" BOOT, "400 Bad Request");
  request(eval_handler, &req, "n=24&upto=-1" BOOT, "400 Bad Request");
  request(eval_handler, &req, "n=24&upto=" BOOT, "400 Bad Request");
  request(eval_img_handler, &req, "sq=0" BOOT, "400 Bad Request");
  request(eval_img_handler, &req, "sq=4294967296", "400 Bad Request");
  request(eval_img_handler, &req, "sq=4294967296&boot=+afe12ab", "400 Bad Request");
  request(eval_img_handler, &req, "sq=4294967296&boot=deadbeef", "409 Conflict");
  request(eval_img_handler, &req, "sq=4294967276" BOOT, "404 Not Found");
  atomic_store(&s_tx_busy, true);
  request(eval_handler, &req, NULL, "503 Service Unavailable");
  request(eval_handler, &req, "n=24" BOOT, "503 Service Unavailable");
  request(eval_img_handler, &req, "sq=4294967296" BOOT, "503 Service Unavailable");
  atomic_store(&s_tx_busy, false);

  request(eval_img_handler, &req, "sq=4294967296" BOOT, "200 OK");
  assert(alloc_calls == alloc_after_init);
  assert(req.len == EVAL_GRAY_BYTES + sizeof(jpeg));
  assert((uint8_t)req.body[0] == 27 && (uint8_t)req.body[EVAL_GRAY_BYTES - 1] == 27);
  assert(memcmp(req.body + EVAL_GRAY_BYTES, jpeg, sizeof(jpeg)) == 0);

  s_last_seq = SEQ_MAX - 1;
  s_count = 0;
  assert(eval_log_push(&frame, gray, NULL, 0) == SEQ_MAX);
  assert(eval_log_push(&frame, gray, NULL, 0) == 0);
  request(eval_handler, &req, "n=24" BOOT, "200 OK");
  expect_frames(req.body, SEQ_MAX, 1);
  request(eval_img_handler, &req, "sq=9007199254740991" BOOT, "200 OK");
  assert(req.len == EVAL_GRAY_BYTES);
  free_eval_buffers();

  // Simulate the state reset on a reboot, including a zero result from esp_random().
  atomic_store(&s_ready, false);
  s_last_seq = s_count = 0;
  random_boot_id = 0;
  assert(eval_log_init(&info) == ESP_OK);
  assert(eval_log_boot_id() == 1);
  assert(eval_log_push(&frame, gray, jpeg, sizeof(jpeg)) == 1);
  request(eval_handler, &req, "n=24&upto=1" BOOT, "409 Conflict");
  request(eval_img_handler, &req, "sq=1" BOOT, "409 Conflict");
  request(eval_handler, &req, "n=24&upto=1&boot=00000001", "200 OK");
  expect_frames(req.body, 1, 1);
  request(eval_img_handler, &req, "sq=1&boot=00000001", "200 OK");
  assert(req.len == EVAL_GRAY_BYTES + sizeof(jpeg));
  free_eval_buffers();

  // Multi-class C-to-JS contract fixture: negative cls/latched, HOLD/REL/ACC events, filtered & retained EMA.
  atomic_store(&s_ready, false);
  s_last_seq = s_count = 0;
  random_boot_id = 0x13572468;
  const char *const contract_labels[] = {"A", "B", "NONE"};
  const eval_info_t contract_info = {
      .labels = contract_labels,
      .num_classes = 3,
      .raw_scale = 0.00390625f,
      .model_bytes = 329792,
      .model_crc32 = 0xa1b2c3d4,
      .filter = {.alpha = 0.5f, .enter_pct = 55, .stay_pct = 40, .margin_pct = 12,
                 .hold_us = 800000, .grace_frames = 2, .stale_us = 700000,
                 .cmd_enter_pct = 70, .cmd_hold_us = 1200000},
  };
  assert(eval_log_init(&contract_info) == ESP_OK);
  eval_frame_t f1 = {
      .gen = 3, .t_ms = 100, .held_ms = 190, .ema = {5460, 1200, 40}, .mass = 9400,
      .capture_ms = 58, .infer_ms = 121, .raw = {144, 32, 4}, .ema_rounded = {55, 12, 0},
      .mode = 1, .top_pct = {56, 13}, .ema_pct = {55, 12}, .miss = 0, .event = SF_EV_HOLDING,
      .top_cls = {0, 1}, .cls = 0, .latched = -1,
  };
  eval_frame_t f2 = f1;
  f2.t_ms = 290;
  f2.held_ms = 0;
  f2.event = SF_EV_NONE;
  f2.cls = -1;
  f2.ema[0] = 4800;
  f2.ema_rounded[0] = 48;
  f2.ema_pct[0] = 48;
  assert(eval_log_push(&f1, gray, jpeg, sizeof(jpeg)) == 1);
  assert(eval_log_push(&f2, gray, jpeg, sizeof(jpeg)) == 2);
  const unsigned contract_allocs = alloc_calls;
  request(eval_handler, &req, NULL, "200 OK");
  assert(alloc_calls == contract_allocs);
  puts(req.body);
  request(eval_handler, &req, "n=24&upto=2&boot=13572468", "200 OK");
  assert(alloc_calls == contract_allocs);
  puts(req.body);
  free_eval_buffers();
  puts("eval_log host tests passed");
  return 0;
}
