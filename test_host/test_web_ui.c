/* Host unit tests for web_ui same-origin protection, POST /cmd handler, and JSON escaping. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
enum {
  ESP_OK = 0,
  ESP_FAIL = -1,
  ESP_ERR_INVALID_STATE = 0x103,
  ESP_ERR_INVALID_ARG = 0x102,
  ESP_ERR_INVALID_SIZE = 0x104,
  ESP_ERR_TIMEOUT = 0x107,
  ESP_ERR_NO_MEM = 0x101,
  ESP_ERR_NOT_FOUND = 0x105,
};
enum { pdTRUE = 1, pdPASS = 1, HTTP_GET = 0, HTTP_POST = 1 };
#define CONFIG_LWIP_MAX_SOCKETS 16
#define HTTPD_RESP_USE_STRLEN (-1)
#define pdMS_TO_TICKS(ms) (ms)
#define ESP_LOGI(tag, ...) do { (void)(tag); if (0) printf(__VA_ARGS__); } while (0)
#define ESP_LOGW(tag, ...) do { (void)(tag); if (0) printf(__VA_ARGS__); } while (0)
#define ESP_LOGE(tag, ...) do { (void)(tag); if (0) printf(__VA_ARGS__); } while (0)
#define ESP_RETURN_ON_FALSE(cond, code, tag, ...) do { if (!(cond)) { (void)(tag); return (code); } } while (0)
#define ESP_RETURN_ON_ERROR(expr, tag, ...) do { esp_err_t _e = (expr); if (_e != ESP_OK) { (void)(tag); return _e; } } while (0)
static const char *esp_err_to_name(esp_err_t e) { (void)e; return "err"; }

typedef int *SemaphoreHandle_t;
static int s_fake_mtx;
static SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &s_fake_mtx; }
static void vSemaphoreDelete(SemaphoreHandle_t m) { (void)m; }
static int xSemaphoreTake(SemaphoreHandle_t m, unsigned t) { (void)m; (void)t; return pdTRUE; }
static void xSemaphoreGive(SemaphoreHandle_t m) { (void)m; }
static int64_t esp_timer_get_time(void) { return 0; }
static int xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, uint32_t stack, void *arg,
                                   int prio, void *out, int core) {
  (void)fn; (void)name; (void)stack; (void)arg; (void)prio; (void)out; (void)core;
  return pdPASS;
}
static void vTaskDelete(void *t) { (void)t; }

typedef struct {
  const char *uri;
  size_t content_len;
  const char *query;
  const char *hdr_sfs;
  const char *hdr_origin;
  const char *hdr_host;
  const char *status;
  bool sent;
} httpd_req_t;

typedef void *httpd_handle_t;
typedef struct {
  const char *uri;
  int method;
  esp_err_t (*handler)(httpd_req_t *);
} httpd_uri_t;

typedef struct {
  uint16_t server_port;
  uint16_t ctrl_port;
  uint16_t max_open_sockets;
  uint16_t max_uri_handlers;
  uint16_t send_wait_timeout;
  size_t stack_size;
  bool lru_purge_enable;
} httpd_config_t;
#define HTTPD_DEFAULT_CONFIG() { .server_port = 80, .ctrl_port = 32768, .max_open_sockets = 4, .max_uri_handlers = 8, .send_wait_timeout = 5, .stack_size = 4096, .lru_purge_enable = false }

static const char *lookup_hdr(const httpd_req_t *req, const char *field) {
  if (strcmp(field, "Sec-Fetch-Site") == 0) return req->hdr_sfs;
  if (strcmp(field, "Origin") == 0) return req->hdr_origin;
  if (strcmp(field, "Host") == 0) return req->hdr_host;
  return NULL;
}

static size_t httpd_req_get_hdr_value_len(httpd_req_t *req, const char *field) {
  const char *v = lookup_hdr(req, field);
  return v ? strlen(v) : 0;
}

static esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *req, const char *field, char *val, size_t val_size) {
  const char *v = lookup_hdr(req, field);
  if (!v) return ESP_ERR_NOT_FOUND;
  if (strlen(v) >= val_size) return ESP_ERR_INVALID_ARG;
  strcpy(val, v);
  return ESP_OK;
}

static esp_err_t httpd_req_get_url_query_str(httpd_req_t *req, char *buf, size_t buf_len) {
  if (!req->query) return ESP_ERR_NOT_FOUND;
  if (strlen(req->query) >= buf_len) return ESP_ERR_INVALID_ARG;
  strcpy(buf, req->query);
  return ESP_OK;
}

static esp_err_t httpd_query_key_value(const char *qry, const char *key, char *val, size_t val_size) {
  const size_t klen = strlen(key);
  while (*qry) {
    const size_t len = strcspn(qry, "&");
    if (len > klen && qry[klen] == '=' && strncmp(qry, key, klen) == 0) {
      const size_t vlen = len - klen - 1;
      if (vlen >= val_size) return ESP_ERR_INVALID_ARG;
      memcpy(val, qry + klen + 1, vlen);
      val[vlen] = '\0';
      return ESP_OK;
    }
    qry += len + (qry[len] == '&');
  }
  return ESP_ERR_NOT_FOUND;
}

static esp_err_t httpd_resp_set_type(httpd_req_t *req, const char *t) { (void)req; (void)t; return ESP_OK; }
static esp_err_t httpd_resp_set_hdr(httpd_req_t *req, const char *f, const char *v) { (void)req; (void)f; (void)v; return ESP_OK; }
static esp_err_t httpd_resp_set_status(httpd_req_t *req, const char *st) { req->status = st; return ESP_OK; }
static esp_err_t httpd_resp_send(httpd_req_t *req, const char *buf, ssize_t len) {
  (void)buf; (void)len;
  if (!req->status) req->status = "200 OK";
  req->sent = true;
  return ESP_OK;
}
static esp_err_t httpd_resp_send_404(httpd_req_t *req) { req->status = "404 Not Found"; req->sent = true; return ESP_OK; }
static esp_err_t httpd_resp_send_500(httpd_req_t *req) { req->status = "500 Internal Server Error"; req->sent = true; return ESP_OK; }
static esp_err_t httpd_resp_send_chunk(httpd_req_t *req, const char *buf, ssize_t len) { (void)req; (void)buf; (void)len; return ESP_OK; }
static esp_err_t httpd_req_async_handler_begin(httpd_req_t *req, httpd_req_t **out) { *out = req; return ESP_OK; }
static esp_err_t httpd_req_async_handler_complete(httpd_req_t *req) { (void)req; return ESP_OK; }
static esp_err_t httpd_start(httpd_handle_t *h, const httpd_config_t *c) { (void)c; static int srv; *h = &srv; return ESP_OK; }
static esp_err_t httpd_stop(httpd_handle_t h) { (void)h; return ESP_OK; }
static esp_err_t httpd_register_uri_handler(httpd_handle_t h, const httpd_uri_t *u) { (void)h; (void)u; return ESP_OK; }

#include "../components/web_ui/web_ui.c"

static char last_cmd[32];
static bool fake_on_cmd(const char *cmd, void *ctx) {
  (void)ctx;
  if (strcmp(cmd, "space") == 0) {
    snprintf(last_cmd, sizeof last_cmd, "%s", cmd);
    return true;
  }
  return false;
}

int main(void) {
  web_ui_config_t cfg = WEB_UI_DEFAULT_CONFIG("<html></html>");
  cfg.on_cmd = fake_on_cmd;
  assert(web_ui_start(&cfg) == ESP_OK);

  /* 1. Reject non-empty body on POST /cmd with 400 and ESP_FAIL (closes keep-alive) */
  httpd_req_t r1 = { .uri = "/cmd", .content_len = 5, .query = "c=space" };
  assert(cmd_handler(&r1) == ESP_FAIL);
  assert(r1.sent && strcmp(r1.status, "400 Bad Request") == 0);

  /* 2. Reject Sec-Fetch-Site: cross-site with 403 */
  httpd_req_t r2 = { .uri = "/cmd", .query = "c=space", .hdr_sfs = "cross-site", .hdr_origin = "http://evil.test", .hdr_host = "192.168.4.1" };
  assert(cmd_handler(&r2) == ESP_OK);
  assert(r2.sent && strcmp(r2.status, "403 Forbidden") == 0);
  assert(last_cmd[0] == '\0');

  /* 3. Reject Origin != Host even when Sec-Fetch-Site is absent */
  httpd_req_t r3 = { .uri = "/wifi", .hdr_origin = "http://evil.test", .hdr_host = "192.168.1.50" };
  assert(!web_ui_check_same_origin(&r3));
  assert(r3.sent && strcmp(r3.status, "403 Forbidden") == 0);

  /* 4. Reject Origin with missing Host */
  httpd_req_t r4 = { .uri = "/wifi", .hdr_origin = "http://192.168.4.1", .hdr_host = NULL };
  assert(!web_ui_check_same_origin(&r4));
  assert(r4.sent && strcmp(r4.status, "403 Forbidden") == 0);

  /* 5. Allow matching Origin == Host and Sec-Fetch-Site: same-origin */
  httpd_req_t r5 = { .uri = "/cmd", .query = "c=space", .hdr_sfs = "same-origin", .hdr_origin = "http://192.168.1.50", .hdr_host = "192.168.1.50" };
  assert(cmd_handler(&r5) == ESP_OK);
  assert(r5.sent && strcmp(r5.status, "200 OK") == 0);
  assert(strcmp(last_cmd, "space") == 0);

  /* 6. Reject unknown command with 404 */
  httpd_req_t r6 = { .uri = "/cmd", .query = "c=badcmd", .hdr_sfs = "same-origin", .hdr_origin = "http://192.168.4.1", .hdr_host = "192.168.4.1" };
  assert(cmd_handler(&r6) == ESP_OK);
  assert(r6.sent && strcmp(r6.status, "404 Not Found") == 0);

  /* 7. JSON string escaping drops control chars and escapes quotes/backslashes */
  char jbuf[64];
  web_ui_json_str(jbuf, sizeof jbuf, "a\"b\\c\n\x07!");
  assert(strcmp(jbuf, "\"a\\\"b\\\\c!\"") == 0);

  puts("web_ui host tests passed");
  return 0;
}
