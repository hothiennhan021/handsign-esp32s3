#pragma once
/*
 * Driver DFPlayer Mini tối giản cho ESP-IDF v5.x (UART, 9600 8N1).
 * Có task nền + hàng đợi: dfplayer_say() trả về ngay, các track được phát
 * lần lượt, chờ chân BUSY (LOW = đang phát) để không cắt ngang nhau.
 */
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "audio_tracks.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uart_port_t uart_num;   /* ví dụ UART_NUM_1 (UART0 để cho log) */
    gpio_num_t  tx_pin;     /* ESP32-S3 TX -> DFPlayer RX (nên nối qua điện trở 1 kΩ) */
    gpio_num_t  rx_pin;     /* ESP32-S3 RX <- DFPlayer TX (GPIO_NUM_NC nếu không đọc phản hồi) */
    gpio_num_t  busy_pin;   /* DFPlayer BUSY (GPIO_NUM_NC -> chờ theo thời gian ước lượng) */
    uint8_t     volume;     /* 0..30 */
    uint8_t     folder;     /* AUDIO_FOLDER_VI hoặc AUDIO_FOLDER_EN */
    uint8_t     queue_len;  /* số track chờ tối đa, ví dụ 16 */
} dfplayer_config_t;

esp_err_t dfplayer_init(const dfplayer_config_t *cfg);

/* Xếp hàng phát một track (không chặn). Trả ESP_ERR_TIMEOUT nếu hàng đợi đầy. */
esp_err_t dfplayer_say(audio_track_t track);

/* Tiện ích: xếp hàng ký tự ASCII ('A'..'Y', '0'..'9', ' '). Bỏ qua ký tự không có track. */
esp_err_t dfplayer_say_char(char c);

/* Đổi ngôn ngữ = đổi thư mục (1 = vi, 2 = en). Có hiệu lực với track xếp hàng sau đó. */
void      dfplayer_set_folder(uint8_t folder);
esp_err_t dfplayer_set_volume(uint8_t volume);   /* 0..30 */
void      dfplayer_flush(void);                  /* bỏ các track đang chờ + dừng phát */
bool      dfplayer_is_busy(void);

/* Lệnh truy vấn (datasheet DFR0299), dùng với dfplayer_query() */
#define DFPLAYER_Q_STORAGE      0x3F   /* thiết bị đang online, bit 0x02 = thẻ TF */
#define DFPLAYER_Q_STATUS       0x42
#define DFPLAYER_Q_VOLUME       0x43
#define DFPLAYER_Q_TF_FILES     0x48   /* tổng số file trên thẻ TF */
#define DFPLAYER_Q_FOLDER_FILES 0x4E   /* param = số thư mục, trả số file trong thư mục đó */

/*
 * Gửi một lệnh truy vấn và chờ khung trả lời cùng mã lệnh (cần nối rx_pin).
 * ESP_OK: *result = tham số trả về. ESP_FAIL: module báo lỗi (0x40), *result = mã lỗi.
 * ESP_ERR_TIMEOUT: không có phản hồi. ESP_ERR_NOT_SUPPORTED: rx_pin = GPIO_NUM_NC.
 * Chỉ gọi khi không có track đang chờ phát (dùng để chẩn đoán phần cứng).
 */
esp_err_t dfplayer_query(uint8_t cmd, uint16_t param, uint16_t *result, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
