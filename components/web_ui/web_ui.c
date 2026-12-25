#include "web_ui.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "web_ui";

#define CMD_MAX 16
#define HTTP_SOCKET_BUDGET 15
#define HTTP_SERVER_SOCKETS 3
#define HTTP_STREAM_CLIENTS 4
#define HTTP_PAGE_CLIENTS (HTTP_SOCKET_BUDGET - 2 * HTTP_SERVER_SOCKETS - HTTP_STREAM_CLIENTS)

_Static_assert(HTTP_SOCKET_BUDGET < CONFIG_LWIP_MAX_SOCKETS, "leave a socket outside the HTTP budget");

static httpd_handle_t s_srv;
static web_ui_config_t s_cfg;
static SemaphoreHandle_t s_mtx;
static char *s_state;   /* /state document */
static char *s_tx;      /* copy sent by the handler, so the mutex is not held during the send */

static esp_err_t index_handler(httpd_req_t *req)
{
    esp_err_t err = httpd_resp_set_type(req, "text/html; charset=utf-8");
    if (err == ESP_OK) err = httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (err == ESP_OK) err = httpd_resp_send(req, s_cfg.page, HTTPD_RESP_USE_STRLEN);
    if (err != ESP_OK) ESP_LOGW(TAG, "GET / failed: %s", esp_err_to_name(err));
    return err;
}

/* Only one HTTP server task runs the handlers, so s_tx needs no extra lock. */
static esp_err_t state_handler(httpd_req_t *req)
{
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGW(TAG, "GET /state: state busy");
        return httpd_resp_send_500(req);
    }
    strcpy(s_tx, s_state);
    xSemaphoreGive(s_mtx);

    esp_err_t err = httpd_resp_set_type(req, "application/json; charset=utf-8");
    if (err == ESP_OK) err = httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (err == ESP_OK) err = httpd_resp_send(req, s_tx, HTTPD_RESP_USE_STRLEN);
    if (err != ESP_OK) ESP_LOGW(TAG, "GET /state failed: %s", esp_err_to_name(err));
    return err;
}

bool web_ui_check_same_origin(httpd_req_t *req)
{
    char hdr[64] = "", host[40] = "";
    const size_t sfs_len = httpd_req_get_hdr_value_len(req, "Sec-Fetch-Site");
    if (sfs_len > 0) {
        if (sfs_len >= sizeof hdr ||
            httpd_req_get_hdr_value_str(req, "Sec-Fetch-Site", hdr, sizeof hdr) != ESP_OK ||
            (strcmp(hdr, "same-origin") != 0 && strcmp(hdr, "none") != 0)) {
            ESP_LOGW(TAG, "POST %s: blocked cross-site request", req->uri ? req->uri : "?");
            httpd_resp_set_status(req, "403 Forbidden");
            httpd_resp_send(req, NULL, 0);
            return false;
        }
    }
    const size_t org_len = httpd_req_get_hdr_value_len(req, "Origin");
    if (org_len > 0) {
        const size_t host_len = httpd_req_get_hdr_value_len(req, "Host");
        const char *o = NULL;
        if (org_len < sizeof hdr && host_len > 0 && host_len < sizeof host &&
            httpd_req_get_hdr_value_str(req, "Origin", hdr, sizeof hdr) == ESP_OK &&
            httpd_req_get_hdr_value_str(req, "Host", host, sizeof host) == ESP_OK) {
            if (strncmp(hdr, "http://", 7) == 0) o = hdr + 7;
            else if (strncmp(hdr, "https://", 8) == 0) o = hdr + 8;
        }
        if (o == NULL || strcmp(o, host) != 0) {
            ESP_LOGW(TAG, "POST %s: origin mismatch", req->uri ? req->uri : "?");
            httpd_resp_set_status(req, "403 Forbidden");
            httpd_resp_send(req, NULL, 0);
            return false;
        }
    }
    return true;
}

static esp_err_t cmd_handler(httpd_req_t *req)
{
    if (req->content_len > 0) {
        ESP_LOGW(TAG, "POST /cmd: unexpected body (%u bytes)", (unsigned)req->content_len);
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_send(req, NULL, 0);
        return ESP_FAIL;   /* close connection so unread body cannot desync keep-alive */
    }
    if (!web_ui_check_same_origin(req)) return ESP_OK;

    char q[48] = "", v[CMD_MAX] = "";
    bool ok = httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK &&
              httpd_query_key_value(q, "c", v, sizeof v) == ESP_OK &&
              s_cfg.on_cmd != NULL && s_cfg.on_cmd(v, s_cfg.ctx);
    if (!ok) {
        ESP_LOGW(TAG, "POST /cmd: rejected (%s)", q);
        httpd_resp_send_404(req);
        return ESP_OK;   /* keep the connection open */
    }
    return httpd_resp_send(req, NULL, 0);
}

esp_err_t web_ui_start(const web_ui_config_t *cfg)
{
    ESP_RETURN_ON_FALSE(s_srv == NULL, ESP_ERR_INVALID_STATE, TAG, "already started");
    ESP_RETURN_ON_FALSE(cfg && cfg->page && cfg->state_max >= 16, ESP_ERR_INVALID_ARG, TAG, "invalid config");
    s_cfg = *cfg;

    s_mtx = xSemaphoreCreateMutex();
    s_state = calloc(1, cfg->state_max);
    s_tx = calloc(1, cfg->state_max);
    if (!s_mtx || !s_state || !s_tx) {
        ESP_LOGE(TAG, "no memory for the state buffers");
        goto fail;
    }
    strcpy(s_state, "{}");

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.server_port = cfg->port;
    hc.max_open_sockets = HTTP_PAGE_CLIENTS;
    hc.max_uri_handlers = 12;
    if (cfg->task_stack > hc.stack_size) hc.stack_size = cfg->task_stack;
    hc.lru_purge_enable = true;   /* free old sockets when the page is reloaded often */
    esp_err_t err = httpd_start(&s_srv, &hc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        s_srv = NULL;
        goto fail;
    }

    static const httpd_uri_t uris[] = {
        { .uri = "/",      .method = HTTP_GET, .handler = index_handler },
        { .uri = "/state", .method = HTTP_GET, .handler = state_handler },
        { .uri = "/cmd",   .method = HTTP_POST, .handler = cmd_handler },
    };
    for (size_t i = 0; i < sizeof uris / sizeof uris[0]; i++) {
        err = httpd_register_uri_handler(s_srv, &uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "failed to register %s: %s", uris[i].uri, esp_err_to_name(err));
            httpd_stop(s_srv);
            s_srv = NULL;
            goto fail;
        }
    }
    ESP_LOGI(TAG, "web server started on port %u (stack %u)", (unsigned)cfg->port, (unsigned)hc.stack_size);
    return ESP_OK;

fail:
    if (s_mtx) vSemaphoreDelete(s_mtx);
    free(s_state);
    free(s_tx);
    s_mtx = NULL;
    s_state = s_tx = NULL;
    return ESP_FAIL;
}

bool web_ui_running(void) { return s_srv != NULL; }

esp_err_t web_ui_set_state(const char *json)
{
    if (s_srv == NULL || json == NULL) return ESP_ERR_INVALID_STATE;
    if (strlen(json) >= s_cfg.state_max) {
        ESP_LOGW(TAG, "state document too long (%u >= %u)", (unsigned)strlen(json), (unsigned)s_cfg.state_max);
        return ESP_ERR_INVALID_SIZE;
    }
    if (xSemaphoreTake(s_mtx, 0) != pdTRUE) return ESP_ERR_TIMEOUT;   /* a request is copying it */
    strcpy(s_state, json);
    xSemaphoreGive(s_mtx);
    return ESP_OK;
}

esp_err_t web_ui_add_handler(const httpd_uri_t *uri)
{
    if (s_srv == NULL) return ESP_ERR_INVALID_STATE;
    return httpd_register_uri_handler(s_srv, uri);
}

/* ===================== MJPEG stream ===================== */

#define PART_BOUNDARY "hsr7b3c9e1d5a2f8"
static const char *STREAM_TYPE = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char *STREAM_PART = "\r\n--" PART_BOUNDARY "\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

static httpd_handle_t s_stream_srv;
static web_ui_stream_config_t s_scfg;
static atomic_int s_viewers;

static void stream_worker(void *arg)
{
    httpd_req_t *req = arg;
    uint8_t *buf = NULL;
    size_t cap = 0, len = 0;
    uint32_t seq = 0, frames = 0;
    char hdr[128];
    const int64_t t0 = esp_timer_get_time();

    esp_err_t err = httpd_resp_set_type(req, STREAM_TYPE);
    if (err == ESP_OK) err = httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (err == ESP_OK) err = httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    while (err == ESP_OK) {
        err = s_scfg.source(&buf, &cap, &len, &seq, 1000);
        if (err == ESP_ERR_TIMEOUT) { err = ESP_OK; continue; }   /* camera restarting: keep waiting */
        if (err != ESP_OK) break;
        int n = snprintf(hdr, sizeof hdr, STREAM_PART, (unsigned)len);
        err = httpd_resp_send_chunk(req, hdr, n);
        if (err == ESP_OK) err = httpd_resp_send_chunk(req, (const char *)buf, len);
        frames++;
    }
    const float secs = (esp_timer_get_time() - t0) / 1e6f;
    ESP_LOGI(TAG, "video viewer left after %.0f s, %u frames (%.1f fps)", secs, (unsigned)frames,
             secs > 0 ? frames / secs : 0);
    free(buf);
    httpd_req_async_handler_complete(req);
    atomic_fetch_sub(&s_viewers, 1);
    vTaskDelete(NULL);
}

static esp_err_t stream_handler(httpd_req_t *req)
{
    if (atomic_fetch_add(&s_viewers, 1) >= s_scfg.max_viewers) {
        atomic_fetch_sub(&s_viewers, 1);
        ESP_LOGW(TAG, "video: %u viewers already, request refused", (unsigned)s_scfg.max_viewers);
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_req_t *copy = NULL;
    esp_err_t err = httpd_req_async_handler_begin(req, &copy);
    if (err == ESP_OK &&
        xTaskCreatePinnedToCore(stream_worker, "mjpeg", 4096, copy, s_scfg.task_priority, NULL,
                                s_scfg.task_core) == pdPASS) {
        ESP_LOGI(TAG, "video viewer joined (%d)", atomic_load(&s_viewers));
        return ESP_OK;   /* the worker owns the request now */
    }
    ESP_LOGE(TAG, "video: cannot start a viewer task: %s", esp_err_to_name(err == ESP_OK ? ESP_ERR_NO_MEM : err));
    if (copy) httpd_req_async_handler_complete(copy);
    atomic_fetch_sub(&s_viewers, 1);
    return err == ESP_OK ? ESP_FAIL : err;
}

esp_err_t web_ui_stream_start(const web_ui_stream_config_t *cfg)
{
    ESP_RETURN_ON_FALSE(s_stream_srv == NULL, ESP_ERR_INVALID_STATE, TAG, "stream already started");
    ESP_RETURN_ON_FALSE(cfg && cfg->source && cfg->max_viewers > 0, ESP_ERR_INVALID_ARG, TAG, "invalid config");
    s_scfg = *cfg;
    if (s_scfg.max_viewers >= HTTP_STREAM_CLIENTS) s_scfg.max_viewers = HTTP_STREAM_CLIENTS - 1;

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.server_port = cfg->port;
    hc.ctrl_port += 1;           /* the page server uses the default control port */
    hc.max_open_sockets = HTTP_STREAM_CLIENTS;
    hc.send_wait_timeout = 5;    /* drop a viewer that stopped reading */
    hc.lru_purge_enable = false; /* never close a running video to make room */
    ESP_RETURN_ON_ERROR(httpd_start(&s_stream_srv, &hc), TAG, "stream server start failed");
    const httpd_uri_t uri = { .uri = "/stream", .method = HTTP_GET, .handler = stream_handler };
    esp_err_t err = httpd_register_uri_handler(s_stream_srv, &uri);
    if (err != ESP_OK) {
        httpd_stop(s_stream_srv);
        s_stream_srv = NULL;
        return err;
    }
    ESP_LOGI(TAG, "video stream on port %u (/stream, up to %u viewers)", (unsigned)cfg->port,
             (unsigned)s_scfg.max_viewers);
    return ESP_OK;
}

int web_ui_stream_viewers(void) { return atomic_load(&s_viewers); }

void web_ui_json_str(char *out, size_t n, const char *s)
{
    size_t o = 0;
    if (n < 3) {
        if (n) out[0] = 0;
        return;
    }
    if (s == NULL) s = "";
    out[o++] = '"';
    for (; *s && o + 3 < n; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') { out[o++] = '\\'; out[o++] = (char)ch; }
        else if (ch >= 0x20) out[o++] = (char)ch;
    }
    out[o++] = '"';
    out[o] = 0;
}
