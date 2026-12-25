/* Product I/O, glue between the application and the reusable components:
 *   audio_player  MAX98357A speaker: beeps and character clips from the microSD card (sd_audio)
 *   wifi_link     the board's own WiFi access point, fixed IP
 *   web_ui        the web page: text, commands, speech language and the live camera view
 * plus the BOOT button. Every init step reports its result to the self-test (app_selftest.h).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// ===== Configuration =====
#define APP_AP_SSID        "HandSign-ESP32"  // WiFi network created by the board
#define APP_AP_PASS        "doi-mat-khau"     // WPA2, 8..63 characters
#define APP_AP_IP          "192.168.4.1"     // web page: http://192.168.4.1
#define APP_AP_CHANNEL     6
#define APP_AP_MAX_CLIENTS 4
#define APP_VIDEO_PORT     81                // MJPEG camera stream: http://APP_AP_IP:81/stream
#define APP_WIFI_TXPWR     60                // units of 0.25 dBm: 60 = 15 dBm, limits supply droop while the camera and WiFi run

#define APP_I2S_BCLK    42              // MAX98357A BCLK
#define APP_I2S_WS      2               // MAX98357A LRC
#define APP_I2S_DOUT    41              // MAX98357A DIN
#define APP_VOLUME_PCT  50              // clip volume in percent (the clips are normalized loud)
#define APP_BUTTON_GPIO 0               // BOOT button (active low)
#define APP_SD_CLK      39              // on-board microSD slot, 1-bit mode
#define APP_SD_CMD      38
#define APP_SD_D0       40

// 1.8" ST7735S TFT: live camera view next to the web stream (values from test/st7735_hw)
#define APP_LCD_ENABLE    1             // 1: camera on the display, 0: no display
#define APP_LCD_SHOW_FPS  1             // 1: display frame rate in the top-left corner, 0: picture only
#define APP_LCD_SHOW_ROI  1             // 1: yellow box of the model input (as on the web page), 0: none
#define APP_LCD_MAX_FPS   0             // display refresh cap, 0 = every camera frame (decoding uses core 0)
#define APP_LCD_SCK       21            // module SCK
#define APP_LCD_SDA       47            // module SDA (MOSI)
#define APP_LCD_CS        14            // module CS
#define APP_LCD_A0        1             // module A0 (D/C)
#define APP_LCD_RST       -1            // module RESET, -1 = tied to 3.3V
#define APP_LCD_LED       -1            // module LED, -1 = tied to 3.3V
#define APP_LCD_PCLK_HZ   (26667 * 1000)  // SPI clock
#define APP_LCD_ROTATION  1             // 1/3 landscape 160x128, 0/2 portrait

typedef enum {
  IO_CMD_NONE = 0,
  IO_CMD_SPACE,     // web button: space
  IO_CMD_DELETE,    // delete one character
  IO_CMD_CONFIRM,   // confirm word
  IO_CMD_CLEAR,     // clear all
  IO_CMD_MODE_NUM,       // input mode buttons (text_mode_t): digits
  IO_CMD_MODE_VI_TELEX,  // Vietnamese, Telex
  IO_CMD_MODE_VI,        // Vietnamese letters as-is
  IO_CMD_MODE_EN,        // English letters
  IO_CMD_LANG_VI,   // number mode: speak the digits in Vietnamese (folder 01)
  IO_CMD_LANG_EN,   // number mode: speak the digits in English (folder 02)
  IO_CMD_VFLIP_ON,  // experiment: flip camera sensor vertically (serialized on app_task)
  IO_CMD_VFLIP_OFF,
  IO_CMD_HMIRROR_ON,
  IO_CMD_HMIRROR_OFF,
} io_cmd_t;

typedef enum {
  SND_BOOT = 0,       // power on: self-test running
  SND_READY,          // system ready (used when the "sẵn sàng" clip is not on the card)
  SND_KEY,            // sign accepted
  SND_SPACE,
  SND_DELETE,
  SND_CONFIRM,
  SND_MODE,           // arg = number of beeps (1..4 by mode)
  SND_CLIENT_JOIN,    // a phone joined the board's WiFi
  SND_CLIENT_LEAVE,
} io_sound_t;

// Step 1: the speaker, first so that the boot beep plays at once.
esp_err_t app_io_audio_init(void);
// Step 2: button, SD card clips, WiFi access point and web server. The subsystems fail
// independently; the first error is returned and the rest keeps running.
esp_err_t app_io_init(void);

io_cmd_t app_io_get_cmd(void);          // command from the web page, non-blocking
bool app_io_button_pressed(void);       // true when BOOT was just pressed
void app_io_sound(io_sound_t s, int arg);

// Queues clip `track` (audio_track_t, see audio_tracks.h) from folder 02 (english) or 01 (Vietnamese);
// a track missing from folder 02 falls back to folder 01. Non-blocking. Returns false when the clip
// cannot be played (no card, missing file, queue full): the caller should beep instead.
bool app_io_say(uint16_t track, bool english);

void app_io_log_link_status(void);      // logs the access point state for supervision

// State shown on the web page
typedef struct {
  const char *status;   // "boot", "camera", "ready" or "fault"
  const char *text;     // committed text (UTF-8)
  const char *word;     // word being typed
  const char *mode;     // input mode name
  int mode_id;          // input mode (text_mode_t), selects the web button
  const char *lang;     // speech language now: "vi" or "en"
  const char *last;     // label seen in the last frame, "" for none
  int last_pct;
  unsigned accepted;
  float cam_fps;        // frames per second delivered by the camera
  uint64_t seq;         // sequence of this inference, 0 if unavailable
  uint64_t gen;         // input generation of this state
} io_view_t;
void app_io_publish(const io_view_t *v);

#ifdef __cplusplus
}
#endif
