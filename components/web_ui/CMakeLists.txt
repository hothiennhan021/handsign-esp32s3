# Minimal web UI: one HTML page, a JSON state document and a command endpoint.
idf_component_register(SRCS "web_ui.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_http_server
                       PRIV_REQUIRES esp_timer)
