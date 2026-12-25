#include "dfplayer.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"

static const char *TAG = "dfplayer";

/* Lệnh DFPlayer (datasheet DFR0299) */
#define CMD_PLAY_FOLDER  0x0F   /* param: [folder 01..99][file 001..255] -> SD:/FF/NNN.mp3 */
#define CMD_VOLUME       0x06
#define CMD_SET_SOURCE   0x09   /* param 0x0002 = TF card */
#define CMD_RESET        0x0C
#define CMD_STOP         0x16
#define RSP_ERROR        0x40

typedef struct { uint8_t folder; uint8_t track; } job_t;

static dfplayer_config_t s_cfg;
static QueueHandle_t     s_q;
static volatile uint8_t  s_folder;
static SemaphoreHandle_t s_lock;    /* tránh task phát và dfplayer_query() ghi UART cùng lúc */

static void send_frame(uint8_t cmd, uint16_t param)
{
    uint8_t f[10] = {0x7E, 0xFF, 0x06, cmd, 0x00, (uint8_t)(param >> 8), (uint8_t)param, 0, 0, 0xEF};
    uint16_t sum = 0;
    for (int i = 1; i <= 6; i++) sum += f[i];
    sum = (uint16_t)(0 - sum);
    f[7] = (uint8_t)(sum >> 8);
    f[8] = (uint8_t)sum;
    uart_write_bytes(s_cfg.uart_num, (const char *)f, sizeof f);
    uart_wait_tx_done(s_cfg.uart_num, pdMS_TO_TICKS(50));
}

static void send_cmd(uint8_t cmd, uint16_t param)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    send_frame(cmd, param);
    xSemaphoreGive(s_lock);
}

/* Đọc một khung 10 byte hợp lệ (7E FF 06 CMD FB PH PL CKH CKL EF). */
static bool read_frame(uint8_t f[10], TickType_t deadline)
{
    int n = 0;
    while ((int32_t)(deadline - xTaskGetTickCount()) > 0) {
        uint8_t b;
        if (uart_read_bytes(s_cfg.uart_num, &b, 1, pdMS_TO_TICKS(10)) != 1) continue;
        if (n == 0 && b != 0x7E) continue;            /* đồng bộ theo byte đầu khung */
        f[n++] = b;
        if (n == 10) {
            if (f[1] == 0xFF && f[2] == 0x06 && f[9] == 0xEF) return true;
            n = 0;                                    /* khung hỏng: bỏ, đồng bộ lại */
        }
    }
    return false;
}

esp_err_t dfplayer_query(uint8_t cmd, uint16_t param, uint16_t *result, uint32_t timeout_ms)
{
    if (s_cfg.rx_pin == GPIO_NUM_NC) return ESP_ERR_NOT_SUPPORTED;
    if (!s_lock) return ESP_ERR_INVALID_STATE;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    uart_flush_input(s_cfg.uart_num);                 /* bỏ các khung tự phát cũ (0x3D, 0x3F...) */
    send_frame(cmd, param);

    esp_err_t err = ESP_ERR_TIMEOUT;
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    uint8_t f[10];
    while (read_frame(f, deadline)) {
        const uint16_t value = ((uint16_t)f[5] << 8) | f[6];
        if (f[3] == cmd)       { if (result) *result = value; err = ESP_OK;   break; }
        if (f[3] == RSP_ERROR) { if (result) *result = value; err = ESP_FAIL; break; }
        ESP_LOGD(TAG, "skip frame cmd 0x%02X param 0x%04X", f[3], value);
    }
    xSemaphoreGive(s_lock);
    return err;
}

bool dfplayer_is_busy(void)
{
    if (s_cfg.busy_pin == GPIO_NUM_NC) return false;
    return gpio_get_level(s_cfg.busy_pin) == 0;   /* BUSY = LOW khi đang phát */
}

static void wait_done(void)
{
    if (s_cfg.busy_pin == GPIO_NUM_NC) {          /* không có BUSY: clip dài nhất ~1,5 s */
        vTaskDelay(pdMS_TO_TICKS(1500));
        return;
    }
    /* BUSY xuống LOW trễ ~100 ms sau lệnh; chờ nó xuống rồi chờ nó lên lại. */
    for (int i = 0; i < 30 && !dfplayer_is_busy(); i++) vTaskDelay(pdMS_TO_TICKS(10));
    for (int i = 0; i < 300 && dfplayer_is_busy(); i++) vTaskDelay(pdMS_TO_TICKS(10));
    vTaskDelay(pdMS_TO_TICKS(60));                /* khoảng nghỉ giữa hai chữ */
}

static void player_task(void *arg)
{
    job_t j;
    for (;;) {
        if (xQueueReceive(s_q, &j, portMAX_DELAY) == pdTRUE) {
            send_cmd(CMD_PLAY_FOLDER, ((uint16_t)j.folder << 8) | j.track);
            wait_done();
        }
    }
}

esp_err_t dfplayer_init(const dfplayer_config_t *cfg)
{
    s_cfg = *cfg;
    s_folder = cfg->folder ? cfg->folder : AUDIO_FOLDER_VI;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    const uart_config_t uc = {
        .baud_rate = 9600, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(cfg->uart_num, 256, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(cfg->uart_num, &uc));
    ESP_ERROR_CHECK(uart_set_pin(cfg->uart_num, cfg->tx_pin, cfg->rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    if (cfg->busy_pin != GPIO_NUM_NC) {
        const gpio_config_t g = { .pin_bit_mask = 1ULL << cfg->busy_pin, .mode = GPIO_MODE_INPUT,
                                  .pull_up_en = GPIO_PULLUP_ENABLE };
        ESP_ERROR_CHECK(gpio_config(&g));
    }

    vTaskDelay(pdMS_TO_TICKS(1000));              /* module cần ~1 s sau cấp nguồn để đọc thẻ */
    send_cmd(CMD_RESET, 0);
    vTaskDelay(pdMS_TO_TICKS(1500));
    send_cmd(CMD_SET_SOURCE, 0x0002);
    vTaskDelay(pdMS_TO_TICKS(200));
    dfplayer_set_volume(cfg->volume);

    s_q = xQueueCreate(cfg->queue_len ? cfg->queue_len : 16, sizeof(job_t));
    if (!s_q) return ESP_ERR_NO_MEM;
    if (xTaskCreatePinnedToCore(player_task, "dfplayer", 3072, NULL, 4, NULL, 0) != pdPASS)
        return ESP_ERR_NO_MEM;                    /* core 0: để core 1 cho suy luận TFLM */
    ESP_LOGI(TAG, "ready, folder %02u, volume %u", s_folder, cfg->volume);
    return ESP_OK;
}

esp_err_t dfplayer_say(audio_track_t track)
{
    if (!s_q) return ESP_ERR_INVALID_STATE;
    if (track <= AUDIO_NONE || track >= 256) return ESP_ERR_INVALID_ARG;
    job_t j = { .folder = s_folder, .track = (uint8_t)track };
    return xQueueSend(s_q, &j, pdMS_TO_TICKS(10)) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t dfplayer_say_char(char c)
{
    audio_track_t t = audio_track_from_char(c);
    return t == AUDIO_NONE ? ESP_OK : dfplayer_say(t);
}

void dfplayer_set_folder(uint8_t folder) { s_folder = folder; }

esp_err_t dfplayer_set_volume(uint8_t volume)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    if (volume > 30) volume = 30;
    send_cmd(CMD_VOLUME, volume);
    return ESP_OK;
}

void dfplayer_flush(void)
{
    if (!s_q || !s_lock) return;
    xQueueReset(s_q);
    send_cmd(CMD_STOP, 0);
}
