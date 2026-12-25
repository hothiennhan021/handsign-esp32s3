#include "sd_audio.h"
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "mp3dec.h"

static const char *TAG = "sd_audio";

static sdmmc_card_t *s_card;

/* ===================== mount ===================== */

esp_err_t sd_audio_mount(const sd_audio_config_t *cfg)
{
    if (s_card) return ESP_OK;

    const esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,          /* never erase the user's card */
        .max_files = 4,
        .allocation_unit_size = 16 * 1024,
    };
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;       /* 20 MHz: reliable with on-board wiring */

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = cfg->clk_pin;
    slot.cmd = cfg->cmd_pin;
    slot.d0 = cfg->d0_pin;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_err_t err = esp_vfs_fat_sdmmc_mount(SD_AUDIO_MOUNT_POINT, &host, &slot, &mount_cfg, &s_card);
    if (err != ESP_OK) {
        s_card = NULL;
        if (err == ESP_FAIL)
            ESP_LOGE(TAG, "card found but FAT mount failed: format the card as FAT32");
        else
            ESP_LOGE(TAG, "no card or no answer on CLK=%d CMD=%d D0=%d: %s",
                     cfg->clk_pin, cfg->cmd_pin, cfg->d0_pin, esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "card mounted at %s", SD_AUDIO_MOUNT_POINT);
    return ESP_OK;
}

void sd_audio_unmount(void)
{
    if (!s_card) return;
    esp_vfs_fat_sdcard_unmount(SD_AUDIO_MOUNT_POINT, s_card);
    s_card = NULL;
}

bool sd_audio_mounted(void) { return s_card != NULL; }

void sd_audio_print_card_info(void)
{
    if (s_card) sdmmc_card_print_info(stdout, s_card);
}

/* ===================== file lookup ===================== */

static bool is_audio_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    return strcasecmp(dot, ".mp3") == 0 || strcasecmp(dot, ".wav") == 0;
}

int sd_audio_count(uint8_t folder)
{
    char dir_path[24];
    snprintf(dir_path, sizeof dir_path, SD_AUDIO_MOUNT_POINT "/%02u", folder);
    DIR *d = opendir(dir_path);
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (e->d_type != DT_DIR && e->d_name[0] != '.' && is_audio_name(e->d_name)) n++;
    closedir(d);
    return n;
}

esp_err_t sd_audio_find(uint8_t folder, uint16_t track, char *path, size_t len)
{
    if (track == 0 || track > 999) return ESP_ERR_INVALID_ARG;
    char dir_path[24], prefix[8];
    snprintf(dir_path, sizeof dir_path, SD_AUDIO_MOUNT_POINT "/%02u", folder);
    snprintf(prefix, sizeof prefix, "%03u", track);

    DIR *d = opendir(dir_path);
    if (!d) return ESP_ERR_NOT_FOUND;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_type == DT_DIR || e->d_name[0] == '.' || !is_audio_name(e->d_name)) continue;
        /* "001_A.mp3" or "001.mp3": three digits, then a non-digit */
        if (strncmp(e->d_name, prefix, 3) == 0 && !isdigit((unsigned char)e->d_name[3])) {
            int n = snprintf(path, len, "%s/%s", dir_path, e->d_name);
            if (n < 0 || (size_t)n >= len) {
                ESP_LOGW(TAG, "clip path too long for buffer (%u bytes): %s/%s", (unsigned)len, dir_path, e->d_name);
                err = ESP_ERR_INVALID_SIZE;
            } else {
                err = ESP_OK;
            }
            break;
        }
    }
    closedir(d);
    return err;
}

/* ===================== MP3 ===================== */

#define MP3_IN_BUF   (4 * 1024)
#define MP3_PCM_MAX  (MAX_NCHAN * MAX_NGRAN * MAX_NSAMP)

static void skip_id3v2(FILE *f)
{
    uint8_t h[10];
    if (fread(h, 1, sizeof h, f) == sizeof h && memcmp(h, "ID3", 3) == 0) {
        long size = ((long)(h[6] & 0x7F) << 21) | ((h[7] & 0x7F) << 14) | ((h[8] & 0x7F) << 7) | (h[9] & 0x7F);
        fseek(f, 10 + size + ((h[5] & 0x10) ? 10 : 0), SEEK_SET);
    } else {
        fseek(f, 0, SEEK_SET);
    }
}

static esp_err_t play_mp3(FILE *f, sd_audio_sink_t sink, void *ctx)
{
    HMP3Decoder dec = MP3InitDecoder();
    uint8_t *in = malloc(MP3_IN_BUF);
    int16_t *pcm = malloc(MP3_PCM_MAX * sizeof(int16_t));
    if (!dec || !in || !pcm) {
        if (dec) MP3FreeDecoder(dec);
        free(in);
        free(pcm);
        return ESP_ERR_NO_MEM;
    }

    skip_id3v2(f);
    esp_err_t ret = ESP_OK;
    uint8_t *rp = in;
    int left = 0, frames = 0, bad = 0;
    bool eof = false;

    for (;;) {
        if (left < MAINBUF_SIZE && !eof) {            /* refill */
            memmove(in, rp, left);
            size_t n = fread(in + left, 1, MP3_IN_BUF - left, f);
            if (n == 0) eof = true;
            left += (int)n;
            rp = in;
        }
        if (left <= 0) break;

        int off = MP3FindSyncWord(rp, left);
        if (off < 0) {                                /* no frame start in the buffer */
            if (eof) break;
            rp += left > 3 ? left - 3 : 0;            /* keep 3 bytes: a sync word may straddle */
            left = left > 3 ? 3 : left;
            continue;
        }
        rp += off;
        left -= off;

        int err = MP3Decode(dec, &rp, &left, pcm, 0);
        if (err == ERR_MP3_INDATA_UNDERFLOW) {
            if (eof) break;
            if (left >= MAINBUF_SIZE) { rp++; left--; }   /* buffer full but frame broken */
            continue;
        }
        if (err == ERR_MP3_MAINDATA_UNDERFLOW) continue;   /* bit reservoir warms up: normal */
        if (err != ERR_MP3_NONE) {
            if (++bad > 30) { ret = ESP_ERR_INVALID_RESPONSE; break; }
            rp++; left--;                              /* skip the false sync byte */
            continue;
        }

        MP3FrameInfo fi;
        MP3GetLastFrameInfo(dec, &fi);
        if (fi.nChans <= 0 || fi.outputSamps <= 0 || fi.samprate <= 0) continue;
        int samples = fi.outputSamps / fi.nChans;
        if (fi.nChans == 2)                            /* stereo -> mono */
            for (int i = 0; i < samples; i++)
                pcm[i] = (int16_t)(((int)pcm[2 * i] + pcm[2 * i + 1]) / 2);
        frames++;
        ret = sink(pcm, samples, fi.samprate, ctx);
        if (ret != ESP_OK) break;
    }

    if (ret == ESP_OK && frames == 0) ret = ESP_ERR_INVALID_RESPONSE;
    MP3FreeDecoder(dec);
    free(in);
    free(pcm);
    return ret;
}

/* ===================== WAV ===================== */

static esp_err_t play_wav(FILE *f, sd_audio_sink_t sink, void *ctx)
{
    uint8_t h[12];
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4))
        return ESP_ERR_INVALID_RESPONSE;

    int channels = 0, rate = 0, bits = 0;
    uint32_t data_len = 0;
    for (;;) {                                         /* walk the chunks up to "data" */
        uint8_t c[8];
        if (fread(c, 1, 8, f) != 8) return ESP_ERR_INVALID_RESPONSE;
        uint32_t len = c[4] | ((uint32_t)c[5] << 8) | ((uint32_t)c[6] << 16) | ((uint32_t)c[7] << 24);
        if (len > 0x7FFFFFFEu) return ESP_ERR_INVALID_RESPONSE;
        if (!memcmp(c, "fmt ", 4)) {
            uint8_t fmt[16];
            if (len < 16 || fread(fmt, 1, 16, f) != 16) return ESP_ERR_INVALID_RESPONSE;
            if ((fmt[0] | (fmt[1] << 8)) != 1) return ESP_ERR_NOT_SUPPORTED;   /* PCM only */
            channels = fmt[2] | (fmt[3] << 8);
            rate = (int)(fmt[4] | ((uint32_t)fmt[5] << 8) | ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24));
            bits = fmt[14] | (fmt[15] << 8);
            fseek(f, (long)(len - 16 + (len & 1)), SEEK_CUR);
        } else if (!memcmp(c, "data", 4)) {
            data_len = len;
            break;
        } else {
            fseek(f, (long)(len + (len & 1)), SEEK_CUR);
        }
    }
    if (bits != 16 || channels < 1 || channels > 2 || rate <= 0) return ESP_ERR_NOT_SUPPORTED;

    int16_t buf[512];
    esp_err_t ret = ESP_OK;
    while (data_len > 0 && ret == ESP_OK) {
        size_t want = data_len < sizeof buf ? data_len : sizeof buf;
        size_t n = fread(buf, 1, want, f);
        if (n == 0) break;
        data_len -= n;
        int samples = (int)(n / 2 / channels);
        if (channels == 2)
            for (int i = 0; i < samples; i++)
                buf[i] = (int16_t)(((int)buf[2 * i] + buf[2 * i + 1]) / 2);
        ret = sink(buf, samples, rate, ctx);
    }
    return ret;
}

/* ===================== play ===================== */

esp_err_t sd_audio_play_file(const char *path, sd_audio_sink_t sink, void *ctx)
{
    if (!s_card) return ESP_ERR_INVALID_STATE;
    FILE *f = fopen(path, "rb");
    if (!f) return ESP_ERR_NOT_FOUND;
    const char *dot = strrchr(path, '.');
    esp_err_t err = (dot && strcasecmp(dot, ".wav") == 0) ? play_wav(f, sink, ctx)
                                                          : play_mp3(f, sink, ctx);
    fclose(f);
    if (err != ESP_OK) ESP_LOGW(TAG, "%s: %s", path, esp_err_to_name(err));
    return err;
}

esp_err_t sd_audio_play(uint8_t folder, uint16_t track, sd_audio_sink_t sink, void *ctx)
{
    char path[300];
    esp_err_t err = sd_audio_find(folder, track, path, sizeof path);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no file %02u/%03u_*.mp3|wav on the card", folder, track);
        return err;
    }
    return sd_audio_play_file(path, sink, ctx);
}
