#include "wifi_link.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "wifi_link";

#define STA_NVS_NS       "wifi_sta"
#define STA_KEY_SSID     "ssid"
#define STA_KEY_PASS     "pass"
#define STA_MAX_RETRIES   3
#define STA_START_US      (150 * 1000LL)
#define SCAN_COOLDOWN_US  (3LL * 1000000LL)
#define SCAN_FETCH_MAX    24

static const int64_t STA_BACKOFF_US[STA_MAX_RETRIES] = {
    3LL * 1000000LL,
    6LL * 1000000LL,
    12LL * 1000000LL,
};

static bool s_running;
static char s_ip[16];
static char s_ssid[33];
static uint32_t s_ap_subnet;
static atomic_int s_clients;
static wifi_link_cb_t s_cb;
static void *s_ctx;

static SemaphoreHandle_t s_mtx;
static esp_timer_handle_t s_retry_timer;
static bool s_sta_configured;
static bool s_sta_pending_start;
static int s_sta_retries;
static wifi_link_sta_state_t s_sta_state = WIFI_LINK_STA_OFF;
static char s_sta_ssid[33];
static char s_sta_ip[16];
static bool s_scanning;
static int64_t s_last_scan_done_us;
static size_t s_scan_count;
static wifi_link_ap_t s_scan_aps[WIFI_LINK_SCAN_MAX];

static void sta_timer_cb(void *arg)
{
    (void)arg;
    bool should_connect = false;
    bool defer_for_scan = false;
    if (s_mtx && xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_scanning && s_sta_configured && s_sta_state == WIFI_LINK_STA_CONNECTING) {
            s_sta_pending_start = true;
            defer_for_scan = true;
        } else {
            s_sta_pending_start = false;
            should_connect = s_sta_configured && (s_sta_state == WIFI_LINK_STA_CONNECTING);
        }
        xSemaphoreGive(s_mtx);
    }
    if (defer_for_scan && s_retry_timer) {
        (void)esp_timer_start_once(s_retry_timer, 500 * 1000LL);
        return;
    }
    if (should_connect) {
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "STA connect attempt failed to start: %s", esp_err_to_name(err));
        }
    }
}

/* noinline: keeps the scan buffers out of on_wifi_event's frame, which every Wi-Fi/IP event pays for */
static void __attribute__((noinline)) handle_scan_done(void)
{
    uint16_t ap_num = 0;
    (void)esp_wifi_scan_get_ap_num(&ap_num);
    uint16_t fetch = ap_num > SCAN_FETCH_MAX ? SCAN_FETCH_MAX : ap_num;
    wifi_ap_record_t *recs = fetch ? calloc(fetch, sizeof(*recs)) : NULL;
    if (fetch > 0 && recs == NULL) {
        ESP_LOGW(TAG, "scan done: no memory for %u records", (unsigned)fetch);
        (void)esp_wifi_clear_ap_list();
        if (s_mtx && xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_scanning = false;
            xSemaphoreGive(s_mtx);
        }
        return;
    }
    if (fetch > 0 && esp_wifi_scan_get_ap_records(&fetch, recs) != ESP_OK) {
        fetch = 0;
    }

    wifi_link_ap_t tmp[WIFI_LINK_SCAN_MAX];
    size_t n = 0;
    for (uint16_t i = 0; i < fetch; i++) {
        char ssid[33];
        memcpy(ssid, recs[i].ssid, 32);
        ssid[32] = '\0';
        if (ssid[0] == '\0' || strcmp(ssid, s_ssid) == 0) continue;

        const int8_t rssi = recs[i].rssi;
        const bool auth = recs[i].authmode != WIFI_AUTH_OPEN;

        size_t dup = n;
        for (size_t j = 0; j < n; j++) {
            if (strcmp(tmp[j].ssid, ssid) == 0) { dup = j; break; }
        }
        if (dup < n) {
            if (rssi > tmp[dup].rssi) {
                tmp[dup].rssi = rssi;
                tmp[dup].auth = auth;
                while (dup > 0 && tmp[dup].rssi > tmp[dup - 1].rssi) {
                    wifi_link_ap_t sw = tmp[dup - 1];
                    tmp[dup - 1] = tmp[dup];
                    tmp[dup] = sw;
                    dup--;
                }
            }
            continue;
        }
        if (n == WIFI_LINK_SCAN_MAX && rssi <= tmp[n - 1].rssi) continue;
        size_t pos = (n < WIFI_LINK_SCAN_MAX) ? n++ : (WIFI_LINK_SCAN_MAX - 1);
        snprintf(tmp[pos].ssid, sizeof tmp[pos].ssid, "%s", ssid);
        tmp[pos].rssi = rssi;
        tmp[pos].auth = auth;
        while (pos > 0 && tmp[pos].rssi > tmp[pos - 1].rssi) {
            wifi_link_ap_t sw = tmp[pos - 1];
            tmp[pos - 1] = tmp[pos];
            tmp[pos] = sw;
            pos--;
        }
    }
    free(recs);

    if (s_mtx && xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_scan_count = n;
        if (n > 0) memcpy(s_scan_aps, tmp, n * sizeof(tmp[0]));
        s_scanning = false;
        s_last_scan_done_us = esp_timer_get_time();
        xSemaphoreGive(s_mtx);
    }
    ESP_LOGI(TAG, "2.4 GHz scan done: %u unique networks cached", (unsigned)n);
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        const wifi_event_ap_staconnected_t *e = data;
        int n = atomic_fetch_add(&s_clients, 1) + 1;
        ESP_LOGI(TAG, "client joined: " MACSTR " (clients=%d)", MAC2STR(e->mac), n);
        if (s_cb) s_cb(WIFI_LINK_EV_CLIENT_JOINED, n, s_ctx);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        const wifi_event_ap_stadisconnected_t *e = data;
        int n = atomic_fetch_sub(&s_clients, 1) - 1;
        if (n < 0) { atomic_store(&s_clients, 0); n = 0; }
        ESP_LOGI(TAG, "client left: " MACSTR " reason=%d (clients=%d)", MAC2STR(e->mac), e->reason, n);
        if (s_cb) s_cb(WIFI_LINK_EV_CLIENT_LEFT, n, s_ctx);
    } else if (base == IP_EVENT && id == IP_EVENT_AP_STAIPASSIGNED) {
        const ip_event_ap_staipassigned_t *e = data;
        ESP_LOGI(TAG, "client got " IPSTR ", web page at http://%s", IP2STR(&e->ip), s_ip);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *e = data;
        int64_t delay_us = 0;
        int attempt = 0;
        bool gave_up = false;
        char ssid_copy[33] = "";
        if (s_mtx && xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (s_sta_configured && !s_sta_pending_start) {
                s_sta_ip[0] = '\0';
                snprintf(ssid_copy, sizeof ssid_copy, "%s", s_sta_ssid);
                if (s_sta_retries < STA_MAX_RETRIES) {
                    s_sta_state = WIFI_LINK_STA_CONNECTING;
                    delay_us = STA_BACKOFF_US[s_sta_retries];
                    s_sta_retries++;
                    attempt = s_sta_retries;
                } else {
                    s_sta_state = WIFI_LINK_STA_FAILED;
                    gave_up = true;
                }
            }
            xSemaphoreGive(s_mtx);
        }
        if (delay_us > 0 && s_retry_timer) {
            ESP_LOGW(TAG, "STA '%s' disconnected (reason=%d), retry %d/%d in %d s",
                     ssid_copy, e->reason, attempt, STA_MAX_RETRIES, (int)(delay_us / 1000000LL));
            (void)esp_timer_stop(s_retry_timer);
            (void)esp_timer_start_once(s_retry_timer, delay_us);
        } else if (gave_up) {
            ESP_LOGW(TAG, "STA '%s' unreachable (reason=%d); stopped scanning so SoftAP stays smooth at http://%s",
                     ssid_copy, e->reason, s_ip);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        char ip_buf[16];
        char ssid_copy[33] = "";
        snprintf(ip_buf, sizeof ip_buf, IPSTR, IP2STR(&e->ip_info.ip));
        if (s_retry_timer) (void)esp_timer_stop(s_retry_timer);
        if (s_mtx && xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_sta_retries = 0;
            s_sta_pending_start = false;
            s_sta_state = WIFI_LINK_STA_CONNECTED;
            snprintf(s_sta_ip, sizeof s_sta_ip, "%s", ip_buf);
            snprintf(ssid_copy, sizeof ssid_copy, "%s", s_sta_ssid);
            xSemaphoreGive(s_mtx);
        }
        ESP_LOGI(TAG, "STA connected to '%s': web page at http://%s", ssid_copy, ip_buf);
        if ((e->ip_info.ip.addr & e->ip_info.netmask.addr) == s_ap_subnet) {
            ESP_LOGW(TAG, "STA subnet overlaps SoftAP (%s/24); use http://%s on the upstream network", s_ip, ip_buf);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        handle_scan_done();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        if (s_mtx && xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_sta_ip[0] = '\0';
            if (s_sta_configured && s_sta_state == WIFI_LINK_STA_CONNECTED) {
                s_sta_state = WIFI_LINK_STA_CONNECTING;
            }
            xSemaphoreGive(s_mtx);
        }
    }
}

static esp_err_t nvs_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition must be erased (%s)", esp_err_to_name(err));
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "nvs_flash_erase failed");
        err = nvs_flash_init();
    }
    return err;
}

static bool load_sta_nvs(char *ssid, size_t ssid_cap, char *pass, size_t pass_cap)
{
    ssid[0] = '\0';
    pass[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(STA_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t slen = ssid_cap;
    esp_err_t err = nvs_get_str(h, STA_KEY_SSID, ssid, &slen);
    if (err == ESP_OK && ssid[0] != '\0') {
        size_t plen = pass_cap;
        if (nvs_get_str(h, STA_KEY_PASS, pass, &plen) != ESP_OK) pass[0] = '\0';
    } else {
        ssid[0] = '\0';
    }
    nvs_close(h);
    return ssid[0] != '\0';
}

static esp_err_t save_sta_nvs(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(STA_NVS_NS, NVS_READWRITE, &h), TAG, "nvs_open failed");
    esp_err_t err = nvs_set_str(h, STA_KEY_SSID, ssid);
    if (err == ESP_OK) err = nvs_set_str(h, STA_KEY_PASS, pass);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static esp_err_t erase_sta_nvs(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(STA_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    err = nvs_erase_all(h);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* Static AP address without DHCP router/DNS offer so phones keep cellular Internet on SoftAP fallback. */
static esp_err_t set_ap_ip(esp_netif_t *ap, const char *ip)
{
    esp_netif_ip_info_t info = { 0 };
    ESP_RETURN_ON_ERROR(esp_netif_str_to_ip4(ip, &info.ip), TAG, "invalid AP IP '%s'", ip);
    info.gw.addr = 0;
    esp_netif_set_ip4_addr(&info.netmask, 255, 255, 255, 0);
    s_ap_subnet = info.ip.addr & info.netmask.addr;

    esp_err_t err = esp_netif_dhcps_stop(ap);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) return err;
    ESP_RETURN_ON_ERROR(esp_netif_set_ip_info(ap, &info), TAG, "esp_netif_set_ip_info failed");
    uint8_t dhcps_off = 0;
    (void)esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_ROUTER_SOLICITATION_ADDRESS,
                                 &dhcps_off, sizeof dhcps_off);
    (void)esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER,
                                 &dhcps_off, sizeof dhcps_off);
    return esp_netif_dhcps_start(ap);
}

static esp_err_t configure_sta_if(const char *ssid, const char *pass)
{
    wifi_config_t sc = { 0 };
    const size_t slen = strlen(ssid), plen = strlen(pass);
    memcpy(sc.sta.ssid, ssid, slen);
    memcpy(sc.sta.password, pass, plen);
    sc.sta.threshold.authmode = plen ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    sc.sta.pmf_cfg.capable = true;
    sc.sta.pmf_cfg.required = false;
    return esp_wifi_set_config(WIFI_IF_STA, &sc);
}

esp_err_t wifi_link_start(const wifi_link_config_t *cfg)
{
    ESP_RETURN_ON_FALSE(!s_running, ESP_ERR_INVALID_STATE, TAG, "already started");
    ESP_RETURN_ON_FALSE(cfg && cfg->ssid && cfg->password && cfg->ip, ESP_ERR_INVALID_ARG, TAG, "invalid config");
    const size_t ssid_len = strlen(cfg->ssid), pass_len = strlen(cfg->password);
    ESP_RETURN_ON_FALSE(ssid_len >= 1 && ssid_len <= 32, ESP_ERR_INVALID_ARG, TAG, "SSID must be 1..32 characters");
    ESP_RETURN_ON_FALSE(pass_len == 0 || (pass_len >= 8 && pass_len <= 63), ESP_ERR_INVALID_ARG, TAG,
                        "password must be 8..63 characters (or empty for an open network)");
    ESP_RETURN_ON_FALSE(cfg->channel >= 1 && cfg->channel <= 13, ESP_ERR_INVALID_ARG, TAG, "channel must be 1..13");

    ESP_RETURN_ON_ERROR(nvs_init(), TAG, "nvs_flash_init failed");
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");
    esp_err_t err = esp_event_loop_create_default();
    ESP_RETURN_ON_FALSE(err == ESP_OK || err == ESP_ERR_INVALID_STATE, err, TAG,
                        "esp_event_loop_create_default failed");

    s_mtx = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_mtx != NULL, ESP_ERR_NO_MEM, TAG, "no memory for wifi mutex");
    const esp_timer_create_args_t targs = {
        .callback = sta_timer_cb,
        .name = "wifi_sta_retry",
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&targs, &s_retry_timer), TAG, "esp_timer_create failed");

    esp_netif_t *ap = esp_netif_create_default_wifi_ap();
    ESP_RETURN_ON_FALSE(ap != NULL, ESP_FAIL, TAG, "failed to create the AP netif");
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    ESP_RETURN_ON_FALSE(sta != NULL, ESP_FAIL, TAG, "failed to create the STA netif");
    ESP_RETURN_ON_ERROR(set_ap_ip(ap, cfg->ip), TAG, "failed to set the AP address");

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "esp_wifi_init failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL), TAG,
                        "failed to register the WiFi event handler");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL), TAG,
                        "failed to register the IP event handler");

    wifi_config_t wc = { 0 };
    memcpy(wc.ap.ssid, cfg->ssid, ssid_len);
    wc.ap.ssid_len = (uint8_t)ssid_len;
    memcpy(wc.ap.password, cfg->password, pass_len);
    wc.ap.channel = cfg->channel;
    wc.ap.max_connection = cfg->max_clients < 1 ? 1 : (cfg->max_clients > 10 ? 10 : cfg->max_clients);
    wc.ap.authmode = pass_len ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.ap.pmf_cfg.required = false;

    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "esp_wifi_set_storage failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "esp_wifi_set_mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &wc), TAG, "esp_wifi_set_config AP failed");

    char saved_ssid[33], saved_pass[64];
    const bool has_sta = load_sta_nvs(saved_ssid, sizeof saved_ssid, saved_pass, sizeof saved_pass);
    if (has_sta) {
        if (configure_sta_if(saved_ssid, saved_pass) == ESP_OK) {
            s_sta_configured = true;
            s_sta_retries = 0;
            s_sta_state = WIFI_LINK_STA_CONNECTING;
            snprintf(s_sta_ssid, sizeof s_sta_ssid, "%s", saved_ssid);
            s_sta_ip[0] = '\0';
        }
        memset(saved_pass, 0, sizeof saved_pass);
    }

    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");
    err = esp_wifi_set_max_tx_power(cfg->tx_power);
    if (err != ESP_OK) ESP_LOGW(TAG, "esp_wifi_set_max_tx_power(%d) failed: %s", cfg->tx_power, esp_err_to_name(err));

    s_cb = cfg->on_event;
    s_ctx = cfg->ctx;
    snprintf(s_ip, sizeof s_ip, "%s", cfg->ip);
    snprintf(s_ssid, sizeof s_ssid, "%s", cfg->ssid);
    s_running = true;

    if (s_sta_configured) {
        ESP_LOGI(TAG, "access point up: ssid='%s' (%s) ch=%d, http://%s | connecting STA '%s'",
                 s_ssid, pass_len ? "WPA2" : "open", cfg->channel, s_ip, s_sta_ssid);
        (void)esp_wifi_connect();
    } else {
        ESP_LOGI(TAG, "access point up: ssid='%s' (%s) ch=%d, http://%s (no STA saved)",
                 s_ssid, pass_len ? "WPA2" : "open", cfg->channel, s_ip);
    }
    return ESP_OK;
}

esp_err_t wifi_link_set_sta(const char *ssid, const char *password)
{
    ESP_RETURN_ON_FALSE(s_running, ESP_ERR_INVALID_STATE, TAG, "wifi_link not started");
    ESP_RETURN_ON_FALSE(ssid != NULL, ESP_ERR_INVALID_ARG, TAG, "null SSID");
    const char *pass = password ? password : "";
    const size_t slen = strlen(ssid), plen = strlen(pass);
    ESP_RETURN_ON_FALSE(slen >= 1 && slen <= 32, ESP_ERR_INVALID_ARG, TAG, "STA SSID must be 1..32 characters");
    ESP_RETURN_ON_FALSE(plen == 0 || (plen >= 8 && plen <= 63), ESP_ERR_INVALID_ARG, TAG,
                        "STA password must be empty or 8..63 characters");

    ESP_RETURN_ON_ERROR(save_sta_nvs(ssid, pass), TAG, "failed to save STA credentials to NVS");

    if (s_retry_timer) (void)esp_timer_stop(s_retry_timer);
    bool was_scanning = false;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(200)) != pdTRUE) return ESP_ERR_TIMEOUT;
    was_scanning = s_scanning;
    s_scanning = false;
    s_sta_configured = true;
    s_sta_pending_start = true;
    s_sta_retries = 0;
    s_sta_state = WIFI_LINK_STA_CONNECTING;
    snprintf(s_sta_ssid, sizeof s_sta_ssid, "%s", ssid);
    s_sta_ip[0] = '\0';
    xSemaphoreGive(s_mtx);

    if (was_scanning) (void)esp_wifi_scan_stop();
    (void)esp_wifi_disconnect();
    esp_err_t err = configure_sta_if(ssid, pass);
    if (err != ESP_OK) {
        if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
            s_sta_pending_start = false;
            s_sta_state = WIFI_LINK_STA_FAILED;
            xSemaphoreGive(s_mtx);
        }
        return err;
    }
    ESP_LOGI(TAG, "STA credentials saved for '%s'; connecting...", ssid);
    return esp_timer_start_once(s_retry_timer, STA_START_US);
}

esp_err_t wifi_link_clear_sta(void)
{
    ESP_RETURN_ON_FALSE(s_running, ESP_ERR_INVALID_STATE, TAG, "wifi_link not started");
    if (s_retry_timer) (void)esp_timer_stop(s_retry_timer);
    ESP_RETURN_ON_ERROR(erase_sta_nvs(), TAG, "failed to erase STA NVS");
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
        s_sta_configured = false;
        s_sta_pending_start = false;
        s_sta_retries = 0;
        s_sta_state = WIFI_LINK_STA_OFF;
        s_sta_ssid[0] = '\0';
        s_sta_ip[0] = '\0';
        xSemaphoreGive(s_mtx);
    }
    (void)esp_wifi_disconnect();
    ESP_LOGI(TAG, "STA credentials cleared; SoftAP remains at http://%s", s_ip);
    return ESP_OK;
}

void wifi_link_get_sta(wifi_link_sta_info_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->state = WIFI_LINK_STA_OFF;
    if (!s_mtx) return;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        out->state = s_sta_state;
        snprintf(out->ssid, sizeof out->ssid, "%s", s_sta_ssid);
        snprintf(out->ip, sizeof out->ip, "%s", s_sta_ip);
        xSemaphoreGive(s_mtx);
    }
}

const char *wifi_link_sta_state_str(wifi_link_sta_state_t st)
{
    switch (st) {
        case WIFI_LINK_STA_CONNECTING: return "conn";
        case WIFI_LINK_STA_CONNECTED:  return "ok";
        case WIFI_LINK_STA_FAILED:     return "fail";
        default:                       return "off";
    }
}

esp_err_t wifi_link_scan_start(void)
{
    ESP_RETURN_ON_FALSE(s_running, ESP_ERR_INVALID_STATE, TAG, "wifi_link not started");
    if (!s_mtx || xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (s_scanning) {
        xSemaphoreGive(s_mtx);
        return ESP_OK;
    }
    if (s_sta_state == WIFI_LINK_STA_CONNECTING) {
        xSemaphoreGive(s_mtx);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_last_scan_done_us > 0 && s_scan_count > 0 &&
        (esp_timer_get_time() - s_last_scan_done_us) < SCAN_COOLDOWN_US) {
        xSemaphoreGive(s_mtx);
        return ESP_OK;
    }
    s_scanning = true;
    xSemaphoreGive(s_mtx);

    wifi_scan_config_t sc = { 0 };
    sc.show_hidden = false;
    sc.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    sc.scan_time.active.min = 40;
    sc.scan_time.active.max = 110;
    esp_err_t err = esp_wifi_scan_start(&sc, false);
    if (err != ESP_OK) {
        if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_scanning = false;
            xSemaphoreGive(s_mtx);
        }
        ESP_LOGW(TAG, "esp_wifi_scan_start failed: %s", esp_err_to_name(err));
    }
    return err;
}

void wifi_link_scan_get(wifi_link_scan_result_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!s_mtx) return;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        out->scanning = s_scanning;
        out->count = s_scan_count;
        if (s_scan_count > 0) memcpy(out->aps, s_scan_aps, s_scan_count * sizeof(s_scan_aps[0]));
        xSemaphoreGive(s_mtx);
    }
}

bool wifi_link_running(void) { return s_running; }
const char *wifi_link_ip(void) { return s_ip; }
const char *wifi_link_ssid(void) { return s_ssid; }
int wifi_link_clients(void) { return atomic_load(&s_clients); }

void wifi_link_log_status(void)
{
    if (!s_running) {
        ESP_LOGW(TAG, "access point not running");
        return;
    }
    wifi_link_sta_info_t sta;
    wifi_link_get_sta(&sta);
    if (sta.state == WIFI_LINK_STA_CONNECTED) {
        ESP_LOGI(TAG, "AP '%s' http://%s (clients=%d) | STA '%s' http://%s",
                 s_ssid, s_ip, wifi_link_clients(), sta.ssid, sta.ip);
    } else if (sta.ssid[0] != '\0') {
        ESP_LOGI(TAG, "AP '%s' http://%s (clients=%d) | STA '%s' (%s)",
                 s_ssid, s_ip, wifi_link_clients(), sta.ssid, wifi_link_sta_state_str(sta.state));
    } else {
        ESP_LOGI(TAG, "AP '%s' http://%s (clients=%d)", s_ssid, s_ip, wifi_link_clients());
    }
}
