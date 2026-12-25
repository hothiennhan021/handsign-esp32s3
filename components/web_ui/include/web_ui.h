#pragma once
/*
 * Minimal web UI over esp_http_server, independent of the page content:
 *   GET /             the HTML page given in the config
 *   GET /state        the last JSON document passed to web_ui_set_state() (no-store)
 *   POST /cmd?c=<cmd> calls on_cmd(cmd); 200 if accepted, 403 on cross-site/origin mismatch, 404 otherwise
 * More endpoints (e.g. a camera preview) are added with web_ui_add_handler().
 *
 * The page polls /state and sends commands with fetch('/cmd?c=...', {method:'POST'}), using relative URLs so it
 * works on any interface (AP or STA).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Runs in the HTTP server task: keep it short (e.g. push to a queue). Return false to reject. */
typedef bool (*web_ui_cmd_cb_t)(const char *cmd, void *ctx);

typedef struct {
    const char *page;           /* UTF-8 HTML, must stay valid (usually a static string) */
    uint16_t port;
    size_t state_max;           /* largest JSON document for /state */
    size_t task_stack;          /* HTTP server task stack; handlers that encode JPEG need ~12 KB */
    web_ui_cmd_cb_t on_cmd;     /* optional */
    void *ctx;
} web_ui_config_t;

#define WEB_UI_DEFAULT_CONFIG(html) {                                          \
    .page = (html), .port = 80, .state_max = 1024, .task_stack = 4096,        \
    .on_cmd = NULL, .ctx = NULL,                                               \
}

esp_err_t web_ui_start(const web_ui_config_t *cfg);
bool      web_ui_running(void);

/* Replaces the /state document (copied). Never blocks: ESP_ERR_TIMEOUT if a request is reading it. */
esp_err_t web_ui_set_state(const char *json);

/* Registers an extra endpoint; call after web_ui_start(). */
esp_err_t web_ui_add_handler(const httpd_uri_t *uri);

/* Rejects cross-site POST requests (Sec-Fetch-Site / Origin != Host) with 403 Forbidden.
 * Returns true if the request is allowed to proceed, false if a 403 response was already sent. */
bool      web_ui_check_same_origin(httpd_req_t *req);

/*
 * MJPEG video: GET http://<ip>:<port>/stream (multipart/x-mixed-replace, shown by an <img> tag).
 * Runs on its own HTTP server so a video never blocks the page; every viewer gets its own task
 * (async request), so several phones can watch at once.
 *
 * The source copies the newest JPEG newer than *seq into *buf (growing it), waiting up to wait_ms;
 * it returns ESP_ERR_TIMEOUT when no new frame came (the stream keeps waiting).
 */
typedef esp_err_t (*web_ui_jpeg_source_t)(uint8_t **buf, size_t *cap, size_t *len, uint32_t *seq,
                                          uint32_t wait_ms);

typedef struct {
    uint16_t port;              /* 81, so the page on port 80 stays independent */
    uint8_t max_viewers;        /* streams at the same time; more are answered 503 */
    int task_core;              /* core of the viewer tasks */
    int task_priority;          /* keep it below audio */
    web_ui_jpeg_source_t source;
} web_ui_stream_config_t;

#define WEB_UI_STREAM_DEFAULT_CONFIG(src) {                                    \
    .port = 81, .max_viewers = 2, .task_core = 0, .task_priority = 5,          \
    .source = (src),                                                           \
}

esp_err_t web_ui_stream_start(const web_ui_stream_config_t *cfg);
int       web_ui_stream_viewers(void);

/* Writes s as a quoted JSON string ("..." with " and \ escaped, control characters dropped). */
void      web_ui_json_str(char *out, size_t n, const char *s);

#ifdef __cplusplus
}
#endif
