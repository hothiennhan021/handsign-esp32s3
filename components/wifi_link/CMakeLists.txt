# WiFi link (AP+STA with NVS-persisted STA credentials and SoftAP fallback).
idf_component_register(SRCS "wifi_link.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_common
                       PRIV_REQUIRES esp_wifi esp_netif esp_event esp_timer nvs_flash)
