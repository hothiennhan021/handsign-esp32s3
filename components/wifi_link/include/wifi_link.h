#pragma once
/*
 * WiFi link: the ESP32 runs its own access point (SoftAP) with a fixed IP, so the web page is
 * always at the same address and no router or hotspot is needed.
 *
 *     const wifi_link_config_t cfg = WIFI_LINK_DEFAULT_CONFIG("HandSign-ESP32", "doi-mat-khau");
 *     wifi_link_start(&cfg);          // web page at http://192.168.4.1
 *
 * Porting to AP+STA later (join an existing WiFi as well): only wifi_link.c changes. Add sta_ssid /
 * sta_password to the config, use WIFI_MODE_APSTA, create the STA netif and handle the STA events
 * with a reconnect back-off (a STA scan stops the AP for a moment, so never retry in a tight loop).
 * Pick an AP subnet that the upstream network does not use. The rest of the firmware only calls
 * the functions below and does not change.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WIFI_LINK_EV_CLIENT_JOINED,   /* a phone/laptop connected to the AP */
    WIFI_LINK_EV_CLIENT_LEFT,
} wifi_link_event_t;

typedef enum {
    WIFI_LINK_STA_OFF = 0,        /* no upstream WiFi configured */
    WIFI_LINK_STA_CONNECTING,     /* connecting / retrying upstream WiFi */
    WIFI_LINK_STA_CONNECTED,      /* connected with valid IPv4 address */
    WIFI_LINK_STA_FAILED,         /* retry budget exhausted; SoftAP remains up */
} wifi_link_sta_state_t;

typedef struct {
    wifi_link_sta_state_t state;
    char ssid[33];
    char ip[16];                  /* "" unless WIFI_LINK_STA_CONNECTED */
} wifi_link_sta_info_t;

/* Called from the ESP-IDF event task: keep it short and non-blocking. */
typedef void (*wifi_link_cb_t)(wifi_link_event_t ev, int clients, void *ctx);

typedef struct {
    const char *ssid;           /* 1..32 characters */
    const char *password;       /* 8..63 characters (WPA2), or "" for an open network */
    const char *ip;             /* AP address */
    uint8_t channel;            /* 1..13 */
    uint8_t max_clients;        /* 1..10 */
    int8_t tx_power;            /* units of 0.25 dBm, 8..84; lower = less supply droop */
    wifi_link_cb_t on_event;    /* optional */
    void *ctx;
} wifi_link_config_t;

#define WIFI_LINK_DEFAULT_CONFIG(s, p) {                                       \
    .ssid = (s), .password = (p), .ip = "192.168.4.1",                         \
    .channel = 6, .max_clients = 4, .tx_power = 60,                            \
    .on_event = NULL, .ctx = NULL,                                             \
}

/* Initializes NVS, netif, the event loop and WiFi (AP+STA), starts SoftAP and reconnects saved STA if any. */
esp_err_t   wifi_link_start(const wifi_link_config_t *cfg);
bool        wifi_link_running(void);
const char *wifi_link_ip(void);         /* SoftAP IP, "" until started */
const char *wifi_link_ssid(void);       /* SoftAP SSID */
int         wifi_link_clients(void);    /* stations connected to the AP */
void        wifi_link_log_status(void);

/* Saves upstream WiFi credentials in NVS and starts connecting immediately. Never logs the password. */
esp_err_t   wifi_link_set_sta(const char *ssid, const char *password);
/* Clears saved upstream WiFi credentials from NVS and disconnects STA. */
esp_err_t   wifi_link_clear_sta(void);
/* Thread-safe snapshot of current STA status, SSID and IPv4 (never exposes password). */
void        wifi_link_get_sta(wifi_link_sta_info_t *out);
const char *wifi_link_sta_state_str(wifi_link_sta_state_t st);

#define WIFI_LINK_SCAN_MAX 12

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool auth;       /* true when authmode != WIFI_AUTH_OPEN */
} wifi_link_ap_t;

typedef struct {
    bool scanning;
    size_t count;
    wifi_link_ap_t aps[WIFI_LINK_SCAN_MAX];
} wifi_link_scan_result_t;

/* Starts a non-blocking 2.4 GHz scan (cooldown-protected). Returns ESP_ERR_INVALID_STATE while STA is connecting. */
esp_err_t   wifi_link_scan_start(void);
/* Thread-safe snapshot of latest cached scan list and whether a scan is currently running. */
void        wifi_link_scan_get(wifi_link_scan_result_t *out);

#ifdef __cplusplus
}
#endif
