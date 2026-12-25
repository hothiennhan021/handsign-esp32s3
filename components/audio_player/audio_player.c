#include "audio_player.h"

#include <stdatomic.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "driver/i2s_std.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sd_audio.h"

static const char *TAG = "audio_player";

#define TONE_RATE        16000   /* sample rate used for tones */
#define CHUNK            256     /* samples per I2S write for tones and silence */
#define FILE_BUF         1152    /* one MP3 frame */
#define WRITE_TIMEOUT_MS 1000
#define CLOCK_CHECK_MS   300

typedef enum { REQ_TONES, REQ_FILE } req_kind_t;

typedef struct {
    uint8_t kind;
    uint8_t n;
    union {
        audio_tone_t tones[AUDIO_PLAYER_MAX_TONES];
        char path[AUDIO_PLAYER_MAX_PATH];
    };
} req_t;

static i2s_chan_handle_t s_tx;
static QueueHandle_t s_q;
static int s_rate;
static int s_amp;
static volatile int s_volume;
static volatile uint16_t s_file_gap = 120;
static atomic_int s_pending;   /* queued + playing requests */
static atomic_uint s_ovf;      /* "DMA had no data" events, counted by the I2S ISR */
static atomic_uint s_underruns;   /* such events in the middle of a file */
static bool s_file_started;    /* first frame of the current file is queued */
static unsigned s_ovf_base;    /* s_ovf when the current file's first frame was queued */

#define TRY(expr)                        \
    do {                                 \
        esp_err_t err_ = (expr);         \
        if (err_ != ESP_OK) return err_; \
    } while (0)

/* ===================== I2S ===================== */

static esp_err_t set_rate(int rate)
{
    if (rate == s_rate) return ESP_OK;
    i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    TRY(i2s_channel_disable(s_tx));
    esp_err_t err = i2s_channel_reconfig_std_clock(s_tx, &clk);
    esp_err_t en = i2s_channel_enable(s_tx);
    if (err == ESP_OK) s_rate = rate;
    return err != ESP_OK ? err : en;
}

static esp_err_t write_samples(const int16_t *buf, size_t n)
{
    size_t written;
    return i2s_channel_write(s_tx, buf, n * sizeof(int16_t), &written, pdMS_TO_TICKS(WRITE_TIMEOUT_MS));
}

static esp_err_t silence(uint32_t ms)
{
    static const int16_t zero[CHUNK] = { 0 };
    uint32_t n = (uint32_t)s_rate * ms / 1000;
    while (n > 0) {
        size_t k = n < CHUNK ? n : CHUNK;
        TRY(write_samples(zero, k));
        n -= k;
    }
    return ESP_OK;
}

static esp_err_t tone(uint16_t freq, uint16_t ms)
{
    if (freq == 0) return silence(ms);
    const uint32_t half = TONE_RATE / (2u * freq);
    if (half == 0) return ESP_ERR_INVALID_ARG;
    int16_t buf[CHUNK];
    const uint32_t total = (uint32_t)TONE_RATE * ms / 1000;
    for (uint32_t n = 0; n < total;) {
        size_t k = 0;
        for (; k < CHUNK && n < total; k++, n++) buf[k] = ((n / half) & 1) ? s_amp : -s_amp;
        TRY(write_samples(buf, k));
    }
    return ESP_OK;
}

/* sd_audio sink: mono 16-bit PCM at the file's own rate */
static esp_err_t file_sink(const int16_t *pcm, size_t samples, int rate, void *ctx)
{
    static int16_t buf[FILE_BUF];   /* only the playback task uses it */
    (void)ctx;
    TRY(set_rate(rate));
    const int vol = s_volume;
    while (samples > 0) {
        size_t k = samples < FILE_BUF ? samples : FILE_BUF;
        for (size_t i = 0; i < k; i++) buf[i] = (int16_t)((int32_t)pcm[i] * vol / 100);
        TRY(write_samples(buf, k));
        if (!s_file_started) {   /* from now on the DMA must never run dry until the file ends */
            s_file_started = true;
            s_ovf_base = atomic_load(&s_ovf);
        }
        pcm += k;
        samples -= k;
    }
    return ESP_OK;
}

/* With auto_clear the DMA sends zeros when no data is queued and raises this event. Between
 * sounds that is normal; while a file plays it is an audible gap. */
static IRAM_ATTR bool on_send_q_ovf(i2s_chan_handle_t h, i2s_event_data_t *e, void *ctx)
{
    atomic_fetch_add(&s_ovf, 1);
    return false;
}

/* ===================== task ===================== */

static esp_err_t play(const req_t *r)
{
    if (r->kind == REQ_FILE) {
        s_file_started = false;
        esp_err_t err = sd_audio_play_file(r->path, file_sink, NULL);
        /* The DMA still holds the last buffers here, so a dry run counted now happened mid-file */
        unsigned gaps = s_file_started ? atomic_load(&s_ovf) - s_ovf_base : 0;
        if (gaps > 0) {
            unsigned total = atomic_fetch_add(&s_underruns, gaps) + gaps;
            ESP_LOGW(TAG, "%s: %u underrun(s), sound stuttered: playback task starved (total %u)",
                     r->path, gaps, total);
        }
        TRY(err);
        return silence(s_file_gap);
    }
    TRY(set_rate(TONE_RATE));
    for (int i = 0; i < r->n; i++) TRY(tone(r->tones[i].freq_hz, r->tones[i].ms));
    return ESP_OK;
}

static void player_task(void *arg)
{
    req_t r;
    for (;;) {
        if (xQueueReceive(s_q, &r, portMAX_DELAY) != pdTRUE) continue;
        esp_err_t err = play(&r);
        if (err != ESP_OK) {
            if (r.kind == REQ_FILE) ESP_LOGW(TAG, "%s: %s", r.path, esp_err_to_name(err));
            else ESP_LOGW(TAG, "tone sequence failed: %s", esp_err_to_name(err));
        }
        atomic_fetch_sub(&s_pending, 1);
    }
}

/* ===================== API ===================== */

/* 300 ms of silence must take ~300 ms: proves that BCLK runs and DMA drains. The DMA buffers
 * absorb the first ~90 ms, so the accepted window is wide. */
static esp_err_t check_clock(void)
{
    int64_t t0 = esp_timer_get_time();
    TRY(silence(CLOCK_CHECK_MS));
    int ms = (int)((esp_timer_get_time() - t0) / 1000);
    if (ms < CLOCK_CHECK_MS / 2 || ms > CLOCK_CHECK_MS * 2) {
        ESP_LOGE(TAG, "I2S clock check: %d ms of audio took %d ms", CLOCK_CHECK_MS, ms);
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "I2S clock check: %d ms of audio took %d ms", CLOCK_CHECK_MS, ms);
    return ESP_OK;
}

esp_err_t audio_player_init(const audio_player_config_t *cfg)
{
    ESP_RETURN_ON_FALSE(cfg && cfg->queue_len > 0 && cfg->task_stack >= 4096, ESP_ERR_INVALID_ARG, TAG,
                        "invalid config");
    ESP_RETURN_ON_FALSE(s_tx == NULL, ESP_ERR_INVALID_STATE, TAG, "already initialized");

    s_amp = cfg->tone_amplitude < 1 ? 1 : (cfg->tone_amplitude > 32767 ? 32767 : cfg->tone_amplitude);
    audio_player_set_volume(cfg->volume_pct);

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;   /* silence when nothing is queued */
    if (cfg->dma_desc_num >= 2) chan_cfg.dma_desc_num = cfg->dma_desc_num;
    if (cfg->dma_frame_num >= 8) chan_cfg.dma_frame_num = cfg->dma_frame_num;
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(TONE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = cfg->bclk_pin,
            .ws = cfg->ws_pin,
            .dout = cfg->dout_pin,
            .din = I2S_GPIO_UNUSED,
        },
    };
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel failed: %s", esp_err_to_name(err));
        s_tx = NULL;
        return err;
    }
    err = i2s_channel_init_std_mode(s_tx, &std_cfg);
    const i2s_event_callbacks_t cbs = { .on_send_q_ovf = on_send_q_ovf };
    if (err == ESP_OK) err = i2s_channel_register_event_callback(s_tx, &cbs, NULL);
    if (err == ESP_OK) err = i2s_channel_enable(s_tx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S start failed on BCLK=%d WS=%d DOUT=%d: %s",
                 cfg->bclk_pin, cfg->ws_pin, cfg->dout_pin, esp_err_to_name(err));
        goto fail;
    }
    s_rate = TONE_RATE;

    err = check_clock();
    if (err != ESP_OK) goto fail_disable;

    s_q = xQueueCreate(cfg->queue_len, sizeof(req_t));
    if (s_q == NULL ||
        xTaskCreatePinnedToCore(player_task, "audio", cfg->task_stack, NULL, cfg->task_priority, NULL,
                                cfg->task_core) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the playback queue or task");
        if (s_q) vQueueDelete(s_q);
        s_q = NULL;
        err = ESP_ERR_NO_MEM;
        goto fail_disable;
    }
    ESP_LOGI(TAG, "ready: I2S BCLK=%d WS=%d DOUT=%d, volume %d %%, DMA %ux%u samples, task core %d prio %d",
             cfg->bclk_pin, cfg->ws_pin, cfg->dout_pin, s_volume, (unsigned)chan_cfg.dma_desc_num,
             (unsigned)chan_cfg.dma_frame_num, cfg->task_core, cfg->task_priority);
    return ESP_OK;

fail_disable:
    i2s_channel_disable(s_tx);
fail:
    i2s_del_channel(s_tx);
    s_tx = NULL;
    return err;
}

bool audio_player_ready(void) { return s_q != NULL; }

static esp_err_t enqueue(const req_t *r)
{
    if (s_q == NULL) return ESP_ERR_INVALID_STATE;
    atomic_fetch_add(&s_pending, 1);
    if (xQueueSend(s_q, r, 0) != pdTRUE) {   /* never block the caller */
        atomic_fetch_sub(&s_pending, 1);
        ESP_LOGW(TAG, "queue full, request dropped");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t audio_player_tones(const audio_tone_t *seq, size_t n)
{
    if (seq == NULL || n == 0 || n > AUDIO_PLAYER_MAX_TONES) return ESP_ERR_INVALID_ARG;
    req_t r = { .kind = REQ_TONES, .n = (uint8_t)n };
    memcpy(r.tones, seq, n * sizeof(audio_tone_t));
    return enqueue(&r);
}

esp_err_t audio_player_file(const char *path)
{
    if (path == NULL || strlen(path) >= AUDIO_PLAYER_MAX_PATH) return ESP_ERR_INVALID_ARG;
    req_t r = { .kind = REQ_FILE };
    strcpy(r.path, path);
    return enqueue(&r);
}

void audio_player_set_file_gap(uint16_t ms) { s_file_gap = ms; }

void audio_player_set_volume(int pct) { s_volume = pct < 1 ? 1 : (pct > 100 ? 100 : pct); }

uint32_t audio_player_underruns(void) { return (uint32_t)atomic_load(&s_underruns); }

esp_err_t audio_player_wait_idle(uint32_t timeout_ms)
{
    const int64_t end = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (atomic_load(&s_pending) > 0) {
        if (esp_timer_get_time() >= end) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}
