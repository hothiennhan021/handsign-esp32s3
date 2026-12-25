/* Product I/O (ESP-IDF v5.3): glue between the application and the components
 * audio_player, sd_audio, wifi_link and web_ui, plus the BOOT button.
 *  - Speaker: beeps and character clips are played by the audio_player task, never in the
 *    inference loop. Clips are /01/NNN_*.mp3 (Vietnamese) and /02/NNN_*.mp3 (English) on the card.
 *  - WiFi: AP+STA (SoftAP fallback at http://APP_AP_IP + optional NVS-persisted upstream STA).
 *  - Web: redesigned light/dark VI/EN UI, refreshes every 300 ms through /state, sends commands
 *    through POST /cmd and upstream Wi-Fi config through POST /wifi. Camera video is an MJPEG
 *    stream on port 81: sensor JPEGs are sent as they are, so the board does no encoding.
 */
#include "app_io.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "app_camera_esp.h"
#include "app_selftest.h"
#include "image_provider.h"
#include "lcd_view.h"
#include "audio_player.h"
#include "audio_tracks.h"
#include "eval_log.h"
#include "sd_audio.h"
#include "web_ui.h"
#include "wifi_link.h"

static const char *TAG = "app_io";

/* ================= Sounds ================= */
#define T(f, ms) {(f), (ms)}
#define TAIL     T(0, 60)  // trailing silence so a tone does not ring into the next one

typedef struct { const audio_tone_t *seq; uint8_t n; } sound_t;
#define SOUND(...) {(const audio_tone_t[]){__VA_ARGS__}, sizeof((audio_tone_t[]){__VA_ARGS__}) / sizeof(audio_tone_t)}

static const sound_t SOUNDS[] = {
    [SND_BOOT]         = SOUND(T(1000, 120), TAIL),
    [SND_READY]        = SOUND(T(1200, 90), T(0, 40), T(1600, 90), T(0, 40), T(2000, 140), TAIL),
    [SND_KEY]          = SOUND(T(2000, 70), TAIL),
    [SND_SPACE]        = SOUND(T(1200, 70), TAIL),
    [SND_DELETE]       = SOUND(T(600, 150), TAIL),
    [SND_CONFIRM]      = SOUND(T(1500, 90), T(0, 40), T(2500, 120), TAIL),
    [SND_MODE]         = SOUND(T(1000, 90), T(0, 90)),  // repeated `arg` times
    [SND_CLIENT_JOIN]  = SOUND(T(2400, 50), T(0, 40), T(2400, 50), TAIL),
    [SND_CLIENT_LEAVE] = SOUND(T(900, 120), TAIL),
};

void app_io_sound(io_sound_t s, int arg) {
  if (!audio_player_ready() || (unsigned)s >= sizeof(SOUNDS) / sizeof(SOUNDS[0])) return;
  const sound_t *snd = &SOUNDS[s];
  if (s != SND_MODE) {
    (void)audio_player_tones(snd->seq, snd->n);
    return;
  }
  audio_tone_t seq[AUDIO_PLAYER_MAX_TONES];  // SND_MODE: `arg` beeps in one request
  size_t n = 0;
  for (int i = 0; i < arg && n + snd->n <= AUDIO_PLAYER_MAX_TONES; i++, n += snd->n)
    memcpy(&seq[n], snd->seq, snd->n * sizeof(audio_tone_t));
  if (n) (void)audio_player_tones(seq, n);
}

esp_err_t app_io_audio_init(void) {
  audio_player_config_t cfg = AUDIO_PLAYER_DEFAULT_CONFIG(APP_I2S_BCLK, APP_I2S_WS, APP_I2S_DOUT);
  cfg.volume_pct = APP_VOLUME_PCT;
  // Core 0 with WiFi; inference and the camera run on core 1 (main.cc, CONFIG_CAMERA_CORE1).
  // Priority above the application task (8), so decoding is never held up for long.
  cfg.task_core = 0;
  cfg.task_priority = 10;
  esp_err_t err = audio_player_init(&cfg);
  if (err == ESP_OK) {
    selftest_report("audio", ST_PASS, "I2S BCLK=%d LRC=%d DIN=%d, clock ok (listen for the boot beep)",
                    APP_I2S_BCLK, APP_I2S_WS, APP_I2S_DOUT);
  } else {
    selftest_report("audio", ST_FAIL, "%s: no sound at all", esp_err_to_name(err));
  }
  return err;
}

/* ================= Character clips (microSD) ================= */
#define NUM_FOLDERS 2  // index 0 = folder 01 (vi), 1 = folder 02 (en)

typedef char clip_path_t[AUDIO_PLAYER_MAX_PATH];
static clip_path_t (*s_clips)[AUDIO_TRACK_COUNT + 1] = NULL;  // [folder][track], "" = no file

static esp_err_t clips_init(void) {
  const sd_audio_config_t sd = {.clk_pin = APP_SD_CLK, .cmd_pin = APP_SD_CMD, .d0_pin = APP_SD_D0};
  esp_err_t err = sd_audio_mount(&sd);
  if (err != ESP_OK) {
    selftest_report("sd card", ST_WARN, "%s (%s): beeps instead of speech", esp_err_to_name(err),
                    err == ESP_FAIL ? "not FAT32" : "no card");
    return err;
  }

  s_clips = heap_caps_calloc_prefer(NUM_FOLDERS, sizeof(*s_clips), 2,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
  if (s_clips == NULL) {
    selftest_report("sd card", ST_WARN, "no memory for the clip table: beeps instead of speech");
    sd_audio_unmount();
    return ESP_ERR_NO_MEM;
  }

  // Look every track up once, so playback never scans the directory
  int found[NUM_FOLDERS] = {0};
  for (int f = 0; f < NUM_FOLDERS; f++) {
    for (int t = 1; t <= AUDIO_TRACK_COUNT; t++) {
      if (sd_audio_find(AUDIO_FOLDER_VI + f, t, s_clips[f][t], AUDIO_PLAYER_MAX_PATH) == ESP_OK) found[f]++;
      else s_clips[f][t][0] = 0;
    }
  }
  if (found[0] == AUDIO_TRACK_COUNT) {
    selftest_report("sd card", found[1] == AUDIO_TRACK_COUNT ? ST_PASS : ST_WARN,
                    "clips: 01 (vi) %d/%d, 02 (en) %d/%d%s", found[0], AUDIO_TRACK_COUNT, found[1],
                    AUDIO_TRACK_COUNT, found[1] == AUDIO_TRACK_COUNT ? "" : ", EN mode uses the vi clips");
  } else {
    selftest_report("sd card", ST_WARN, "clips: 01 (vi) %d/%d, 02 (en) %d/%d: missing ones are beeped",
                    found[0], AUDIO_TRACK_COUNT, found[1], AUDIO_TRACK_COUNT);
  }
  return ESP_OK;
}

bool app_io_say(uint16_t track, bool english) {
  if (!audio_player_ready() || s_clips == NULL || track == 0 || track > AUDIO_TRACK_COUNT) return false;
  int f = (english && s_clips[1][track][0]) ? 1 : 0;  // English falls back to the Vietnamese clip
  if (s_clips[f][track][0] == 0) return false;
  return audio_player_file(s_clips[f][track]) == ESP_OK;
}

/* ================= BOOT button ================= */
static int s_btn_prev = 1;

static esp_err_t button_init(void) {
  const gpio_config_t cfg = {
      .pin_bit_mask = 1ULL << APP_BUTTON_GPIO,
      .mode = GPIO_MODE_INPUT,
      .pull_up_en = GPIO_PULLUP_ENABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  esp_err_t err = gpio_config(&cfg);
  if (err != ESP_OK) {
    selftest_report("button", ST_FAIL, "gpio_config GPIO%d: %s", APP_BUTTON_GPIO, esp_err_to_name(err));
    return err;
  }
  s_btn_prev = gpio_get_level(APP_BUTTON_GPIO);
  if (s_btn_prev == 0) {
    selftest_report("button", ST_WARN, "GPIO%d reads LOW at startup: held down or stuck", APP_BUTTON_GPIO);
  } else {
    selftest_report("button", ST_PASS, "GPIO%d released", APP_BUTTON_GPIO);
  }
  return ESP_OK;
}

bool app_io_button_pressed(void) {
  int now = gpio_get_level(APP_BUTTON_GPIO);
  bool pressed = (s_btn_prev == 1 && now == 0);  // the main loop runs every ~110 ms, so no extra debouncing is needed
  s_btn_prev = now;
  return pressed;
}

/* ================= WiFi access point ================= */
static void on_wifi_event(wifi_link_event_t ev, int clients, void *ctx) {
  (void)clients;
  (void)ctx;
  app_io_sound(ev == WIFI_LINK_EV_CLIENT_JOINED ? SND_CLIENT_JOIN : SND_CLIENT_LEAVE, 0);
}

void app_io_log_link_status(void) { wifi_link_log_status(); }

/* ================= Web ================= */
static QueueHandle_t s_cmd_q = NULL;
// "Camera off" on the page only stops the video in the browsers; the board keeps capturing and
// recognising. The flag is shared here so every open page shows the same state.
static volatile int s_web_cam = 1;

extern const uint8_t logo_ce_png_start[] asm("_binary_logo_ce_png_start");
extern const uint8_t logo_ce_png_end[] asm("_binary_logo_ce_png_end");

static const char PAGE[] =
"<!doctype html><html lang=\"vi\" data-fs=\"md\"><head><meta charset=\"utf-8\">\n"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,viewport-fit=cover\">\n"
"<meta name=\"color-scheme\" content=\"dark light\">\n"
"<title>Nhận diện ký hiệu tay</title>\n"
"<script>(function(){var r=document.documentElement,t,f;\n"
"try{t=localStorage.getItem('hsr-theme');f=localStorage.getItem('hsr-fs')}catch(e){}\n"
"if(t!='light'&&t!='dark')t='dark';\n"
"if(f!='md'&&f!='lg'&&f!='xl')f='md';\n"
"r.dataset.theme=t;r.dataset.fs=f})()</script><style>\n"
"html{font-size:16px}html[data-fs=lg]{font-size:18px}html[data-fs=xl]{font-size:20px}\n"
":root{--bg:#f4f6f8;--surface:#fff;--subtle:#eef1f4;--border:#d8dde6;--border-strong:#bcc4d0;\n"
" --text:#111827;--muted:#4b5563;--accent:#18181b;--accent-fg:#fff;--accent-soft:#e9edf2;\n"
" --ce:#0e6b3a;--ok:#15803d;--wait:#a16207;--err:#b91c1c;--r:.625rem}\n"
"[data-theme=dark]{color-scheme:dark;--bg:#0e1014;--surface:#16191f;--subtle:#1f242d;--border:#292f3b;\n"
" --border-strong:#3b4354;--text:#f3f4f6;--muted:#b4bcc9;--accent:#f3f4f6;--accent-fg:#0e1014;\n"
" --accent-soft:#262c37;--ce:#18874b;--ok:#4ade80;--wait:#facc15;--err:#f87171}\n"
"[data-theme=light]{color-scheme:light}\n"
"*{box-sizing:border-box}[hidden]{display:none!important}\n"
"body{margin:0;background:var(--bg);color:var(--text);font:1rem/1.5 \"Segoe UI\",system-ui,-apple-system,BlinkMacSystemFont,Roboto,Arial,sans-serif;-webkit-text-size-adjust:100%}\n"
"button{font:inherit;font-size:.9375rem;line-height:1.3;color:var(--text);background:var(--surface);border:1px solid var(--border-strong);border-radius:.5rem;padding:.45rem .85rem;min-height:2.35rem;cursor:pointer;display:inline-flex;align-items:center;justify-content:center;gap:.35rem;-webkit-tap-highlight-color:transparent}\n"
"button:hover:not(:disabled){background:var(--subtle);border-color:var(--text)}\n"
"button:active:not(:disabled),button.hit{transform:translateY(1px)}\n"
"button:focus-visible{outline:2px solid var(--accent);outline-offset:2px}\n"
"button:disabled{opacity:.42;cursor:default}\n"
"button.primary{background:var(--accent);border-color:var(--accent);color:var(--accent-fg);font-weight:600}\n"
"button.primary:hover:not(:disabled){opacity:.92;background:var(--accent);border-color:var(--accent)}\n"
"button.ghost{background:transparent;border-color:transparent;color:var(--text)}\n"
"button.ghost:hover:not(:disabled){background:var(--subtle);border-color:transparent}\n"
"button.sm{min-height:2.1rem;padding:.32rem .68rem;font-size:.875rem}\n"
"button.text-danger,button.text-err{color:var(--err);font-weight:600}\n"
"button.text-ok{color:var(--ok);font-weight:600}\n"
"select,input[type=text],input[type=password]{font:inherit;font-size:.9375rem;background:var(--surface);color:var(--text);border:1px solid var(--border-strong);border-radius:.5rem;padding:.42rem .68rem;min-height:2.35rem}\n"
"select:focus,input:focus{outline:2px solid var(--accent);outline-offset:-1px;border-color:var(--accent)}\n"
".muted{font-size:.875rem;color:var(--muted)}.num{font-variant-numeric:tabular-nums}\n"
".top{background:var(--surface);border-top:2px solid var(--ce);border-bottom:1px solid var(--border);position:sticky;top:0;z-index:5}\n"
".top-in{max-width:72rem;margin:0 auto;padding:.65rem 1.25rem;display:flex;align-items:center;justify-content:space-between;gap:.75rem}\n"
".brand{display:flex;align-items:center;gap:.68rem;min-width:0}\n"
".brand-logo{width:34px;height:34px;flex:none;display:block;border-radius:7px;object-fit:contain}\n"
"[data-theme=dark] .brand-logo{background:#f8fafc;padding:3px}\n"
".brand-txt{display:flex;flex-direction:column;gap:.05rem;min-width:0}\n"
".brand h1{margin:0;font-size:1.05rem;font-weight:700;letter-spacing:-.01em;line-height:1.2}\n"
".brand-sub{font-size:.8rem;color:var(--muted);line-height:1.25;display:flex;align-items:center;gap:.38rem;flex-wrap:wrap}\n"
".state-txt{font-weight:600;color:var(--muted)}\n"
".state-txt.ok{color:var(--ok)}.state-txt.wait{color:var(--wait)}.state-txt.err{color:var(--err)}\n"
".icon-cfg{width:2.35rem;height:2.35rem;min-height:0!important;padding:0!important;flex:none;border-radius:.5rem;background:var(--subtle);border-color:var(--border-strong);color:var(--text)}\n"
".icon-cfg:hover{background:var(--accent-soft);border-color:var(--text)}\n"
".icon-cfg svg{width:1.15rem;height:1.15rem;display:block}\n"
".wrap{max-width:72rem;margin:0 auto;padding:1.35rem 1.25rem 1.6rem;display:grid;grid-template-columns:minmax(0,1.08fr) minmax(22rem,1fr);gap:1.4rem;align-items:start}\n"
".cam-col{display:flex;flex-direction:column;gap:.7rem;min-width:0}\n"
".viewer{position:relative;background:#111317;border-radius:var(--r);overflow:hidden;line-height:0;border:1px solid var(--border)}\n"
"#cam{display:block;width:100%;aspect-ratio:4/3;object-fit:fill;background:#111317}\n"
"#box{position:absolute;pointer-events:none;border-left:1px solid rgba(255,255,255,.3);border-right:1px solid rgba(255,255,255,.3);--c:linear-gradient(rgba(255,255,255,.94),rgba(255,255,255,.94));\n"
" background:var(--c) 0 0/22px 2.5px,var(--c) 0 0/2.5px 22px,var(--c) 100% 0/22px 2.5px,var(--c) 100% 0/2.5px 22px,\n"
"  var(--c) 0 100%/22px 2.5px,var(--c) 0 100%/2.5px 22px,var(--c) 100% 100%/22px 2.5px,var(--c) 100% 100%/2.5px 22px;background-repeat:no-repeat}\n"
"#off{position:absolute;inset:0;display:grid;place-items:center;background:#111317;color:#d1d5db;font-size:.9375rem}\n"
".strip{display:flex;align-items:center;justify-content:space-between;gap:.85rem;flex-wrap:wrap;padding:.72rem .85rem;background:var(--surface);border:1px solid var(--border);border-radius:var(--r)}\n"
".strip-left{display:flex;align-items:center;gap:.85rem;min-width:0}\n"
".inpw{position:relative;flex:none;line-height:0}\n"
"#inp{width:96px;height:96px;image-rendering:pixelated;border-radius:.45rem;background:#000;filter:grayscale(1);display:block;cursor:pointer}\n"
".zoom{position:absolute;top:4px;right:4px;min-height:0!important;width:26px;height:26px;padding:0!important;border:1px solid rgba(255,255,255,.24)!important;border-radius:6px;background:rgba(14,16,20,.74)!important;color:#fff!important;font-size:14px;line-height:1}\n"
".zoom:hover{background:rgba(14,16,20,.95)!important;border-color:rgba(255,255,255,.55)!important}\n"
".strip-meta{display:flex;flex-direction:column;gap:.18rem;min-width:0}\n"
".strip-meta b{font-size:.9375rem;line-height:1.3}\n"
".strip-right{display:flex;align-items:center;gap:.55rem;margin-left:auto}\n"
".work-col{display:flex;flex-direction:column;gap:.85rem;min-width:0}\n"
".card{background:var(--surface);border:1px solid var(--border);border-radius:var(--r);overflow:hidden}\n"
".sec{padding:1rem 1.15rem}.sec+.sec{border-top:1px solid var(--border)}\n"
".sec-head{display:flex;justify-content:space-between;align-items:center;gap:.5rem;margin-bottom:.52rem;flex-wrap:wrap}\n"
".label{font-size:.875rem;font-weight:600;color:var(--muted)}\n"
".tabs{display:grid;grid-template-columns:.65fr .85fr 1.28fr 1.22fr;gap:.25rem;background:var(--subtle);padding:.25rem;border-radius:.5rem}\n"
".tabs.two{grid-template-columns:repeat(2,1fr);max-width:17rem;margin-top:.45rem}\n"
".tabs.eq3{grid-template-columns:repeat(3,1fr)}\n"
".tabs button{min-height:2.2rem;padding:.32rem .42rem;font-size:.875rem;border:0;background:transparent;color:var(--muted);border-radius:.375rem;white-space:nowrap}\n"
".tabs button:hover{color:var(--text);background:transparent}\n"
".tabs button.on{background:var(--surface);color:var(--text);font-weight:600;box-shadow:0 1px 2px rgba(0,0,0,.1)}\n"
"#lg{margin-top:.7rem}\n"
".txt{margin:0;max-height:12rem;overflow-y:auto;font-size:clamp(1.6rem,2.5vw,2.15rem);line-height:1.4;letter-spacing:-.01em;white-space:pre-wrap;overflow-wrap:anywhere;display:flex;flex-direction:column-reverse}\n"
".txt .in{flex:none;min-height:4.8rem}\n"
".sec-right{display:inline-flex;align-items:center;gap:.48rem}\n"
".icon-say{width:1.9rem;height:1.9rem;min-height:0!important;padding:0!important;flex:none;border-radius:.42rem;background:var(--subtle);border-color:var(--border-strong);color:var(--text)}\n"
".icon-say svg{width:1rem;height:1rem;display:block}\n"
".icon-say.on{border-color:var(--ce);color:var(--ok)}\n"
".fix-bar{margin-top:.55rem;padding:.36rem .62rem;background:var(--subtle);border:1px solid var(--border);border-radius:.45rem;font-size:.84rem;color:var(--muted);display:flex;align-items:center;justify-content:space-between;gap:.5rem;flex-wrap:wrap}\n"
".fix-bar b{color:var(--text);font-weight:600}\n"
".fix-undo{min-height:1.65rem!important;padding:.14rem .52rem!important;font-size:.8rem!important}\n"
"#w{background:var(--accent-soft);border-bottom:2px solid var(--accent);padding:0 .2rem;border-radius:.25rem .25rem 0 0}\n"
"#w:empty{padding:0;border-bottom:0}\n"
".caret{display:inline-block;width:2px;height:.95em;margin-left:2px;vertical-align:-.1em;background:var(--accent);animation:blink 1.1s steps(1) infinite}\n"
"@keyframes blink{50%{opacity:0}}\n"
"#ph{font-size:1rem;color:var(--muted);font-weight:400;margin-left:.25rem}\n"
".seen{display:flex;align-items:center;gap:.875rem}\n"
".sign-box{width:3.5rem;height:3.5rem;flex:none;border-radius:.5rem;background:var(--subtle);display:grid;place-items:center;font-size:1.75rem;font-weight:700;text-align:center;overflow:hidden}\n"
".sign-box.cmd{font-weight:500;box-shadow:inset 0 0 0 1.5px var(--border-strong)}\n"
".sign-box.long{font-size:.82rem;font-weight:600;line-height:1.15;padding:.25rem;overflow-wrap:anywhere}\n"
"#lk{color:var(--text);font-weight:600}\n"
".seen-info{flex:1;min-width:0}.seen-top{display:flex;justify-content:space-between;align-items:baseline;gap:.5rem;font-size:.9375rem}\n"
".bar{height:.375rem;margin-top:.5rem;background:var(--subtle);border-radius:99px;overflow:hidden}\n"
".bar i{display:block;height:100%;width:0;background:var(--accent);border-radius:99px;transition:width .18s}\n"
".actions{display:grid;grid-template-columns:1fr 1fr 1.25fr 1.15fr;gap:.5rem}\n"
".actions button{min-height:2.85rem;padding:.48rem .4rem;font-weight:500;white-space:nowrap}\n"
"html[data-fs=xl] .tabs:not(.eq3),html[data-fs=xl] .actions{grid-template-columns:repeat(2,1fr)}\n"
".test-wrap{max-width:72rem;margin:0 auto;padding:0 1.25rem 1.75rem}\n"
".test-card{background:var(--surface);border:1px solid var(--border);border-radius:var(--r);padding:1rem 1.15rem}\n"
".test-top{display:flex;flex-wrap:wrap;align-items:center;gap:.5rem .85rem;padding-bottom:.72rem;margin-bottom:.85rem;border-bottom:1px solid var(--border)}\n"
".test-top h2{margin:0;font-size:1rem;font-weight:700}\n"
".test-meta{display:flex;align-items:center;gap:.72rem;font-size:.875rem;color:var(--muted);flex-wrap:wrap}\n"
".test-meta b{color:var(--text);font-weight:600}\n"
".test-right{margin-left:auto;display:flex;align-items:center;gap:.38rem;flex-wrap:wrap}\n"
".dl-link{color:var(--text);background:var(--subtle);border:1px solid var(--border-strong);border-radius:.5rem;padding:.32rem .68rem;font-size:.875rem;text-decoration:none;font-weight:500}\n"
".picker{display:flex;flex-wrap:wrap;align-items:center;gap:.5rem}\n"
".picker span{font-size:.9375rem;color:var(--muted);margin-right:.2rem}\n"
".picker button.pick{min-width:5.4rem;font-weight:500}\n"
".custom-who{display:inline-flex;gap:.38rem;align-items:center;flex-wrap:wrap}\n"
"#ew{width:14ch}\n"
".rate-row{display:flex;flex-wrap:wrap;align-items:center;gap:.5rem}\n"
".rate-row button{min-width:5.2rem;white-space:nowrap}\n"
".eval-log{margin-top:.72rem;font-size:.9rem;color:var(--muted);white-space:pre-line;line-height:1.55}\n"
".shortcut-hint{margin-top:.45rem;font-size:.825rem;color:var(--muted)}\n"
".modal{position:fixed;inset:0;z-index:20;display:grid;place-items:center;padding:1rem;background:rgba(0,0,0,.72)}\n"
".mbox{background:var(--surface);border:1px solid var(--border);border-radius:.75rem;width:min(94vw,30rem);max-height:min(88vh,44rem);overflow-y:auto;padding:1.1rem 1.25rem;box-shadow:0 18px 42px rgba(0,0,0,.35)}\n"
".mhead{display:flex;align-items:flex-start;justify-content:space-between;gap:.65rem;padding-bottom:.72rem;margin-bottom:.85rem;border-bottom:1px solid var(--border)}\n"
".mhead h3{margin:0;font-size:1.0625rem;font-weight:700}\n"
".mclose{min-height:0!important;width:2rem;height:2rem;padding:0!important;font-size:1.25rem;line-height:1}\n"
".cfg-tabs{margin-bottom:.95rem}\n"
".cfg-row{display:grid;grid-template-columns:minmax(6.5rem,1fr) minmax(11.5rem,1.25fr);align-items:center;gap:.75rem;padding:.58rem 0}\n"
".cfg-row+.cfg-row{border-top:1px solid var(--border)}\n"
".cfg-seg{display:grid;grid-template-columns:repeat(2,1fr);gap:.2rem;background:var(--subtle);padding:.2rem;border-radius:.5rem}\n"
".cfg-seg.s3{grid-template-columns:repeat(3,1fr)}\n"
".cfg-seg button{min-height:2rem;padding:.25rem .4rem;font-size:.85rem;border:0;background:transparent;color:var(--muted);border-radius:.35rem;white-space:nowrap}\n"
".cfg-seg button:hover{color:var(--text);background:transparent}\n"
".cfg-seg button.on{background:var(--surface);color:var(--text);font-weight:600;box-shadow:0 1px 2px rgba(0,0,0,.12)}\n"
".cfg-full{width:100%;min-height:2.2rem}\n"
".wifi-top{display:flex;align-items:center;justify-content:space-between;gap:.5rem;margin-bottom:.6rem;flex-wrap:wrap}\n"
".wifi-cur{padding:.6rem .75rem;background:var(--subtle);border-radius:.5rem;display:flex;flex-wrap:wrap;align-items:center;gap:.45rem .65rem;font-size:.875rem}\n"
"#wlink{color:var(--ok);font-weight:600;text-decoration:none}\n"
".wifi-list{border:1px solid var(--border-strong);border-radius:.5rem;overflow:hidden;background:var(--surface);margin-top:.72rem}\n"
".wifi-item{border-bottom:1px solid var(--border)}.wifi-item:last-child{border-bottom:0}.wifi-item.open{background:var(--subtle)}\n"
".wifi-row{width:100%;text-align:left;padding:.62rem .78rem!important;display:flex;align-items:center;justify-content:space-between;gap:.6rem;background:transparent!important;border:0!important;border-radius:0!important;min-height:3.15rem!important}\n"
".wifi-row:hover{background:var(--subtle)!important}\n"
".wifi-name{font-size:.9375rem;font-weight:600;color:var(--text);display:block}\n"
".wifi-sub{font-size:.825rem;color:var(--muted);display:block;margin-top:.08rem}.wifi-sub.ok{color:var(--ok);font-weight:500}\n"
".wifi-sig{display:inline-flex;align-items:flex-end;gap:2px;height:14px;flex:none}\n"
".wifi-sig i{width:3.5px;border-radius:1px;background:var(--border-strong);display:block}\n"
".wifi-sig i:nth-child(1){height:5px}.wifi-sig i:nth-child(2){height:9px}.wifi-sig i:nth-child(3){height:14px}\n"
".wifi-sig.s1 i:nth-child(1),.wifi-sig.s2 i:nth-child(1),.wifi-sig.s2 i:nth-child(2),.wifi-sig.s3 i{background:var(--text)}\n"
".wifi-expand{padding:0 .78rem .78rem;display:flex;flex-direction:column;gap:.5rem}\n"
".wifi-pass-row{display:flex;gap:.38rem;align-items:center}.wifi-pass-row input{flex:1;min-width:0}\n"
".wifi-actions{display:flex;gap:.45rem;align-items:center;flex-wrap:wrap}\n"
".wifi-manual{margin-top:.62rem}\n"
".wifi-manual-box{margin-top:.48rem;padding:.72rem;background:var(--subtle);border-radius:.5rem;display:flex;flex-direction:column;gap:.5rem}\n"
".wifi-scan-msg{padding:.95rem .75rem;font-size:.9rem;color:var(--muted);text-align:center}\n"
".wifi-msg{margin-top:.6rem;font-size:.875rem;color:var(--muted)}.wifi-msg.err{color:var(--err);font-weight:500}\n"
"#big{display:block;width:100%;max-width:380px;aspect-ratio:1;margin:0 auto;image-rendering:pixelated;border-radius:.5rem;background:#000;filter:grayscale(1)}\n"
"#mf{margin-top:.65rem;font-size:.85rem;color:var(--muted);text-align:center}\n"
".warn{margin-top:.65rem;font-size:.85rem;color:var(--err);font-weight:500}\n"
"@media (prefers-reduced-motion:reduce){.caret{animation:none}.bar i{transition:none}}\n"
"@media (max-width:980px){\n"
" .tabs:not(.eq3),.actions{grid-template-columns:repeat(2,1fr)}\n"
"}\n"
"@media (max-width:840px){\n"
" .top-in{padding:.6rem .85rem}\n"
" .wrap{grid-template-columns:minmax(0,1fr);gap:.85rem;padding:.85rem}\n"
" .work-col{order:-1}\n"
" .test-wrap{padding:0 .85rem 1.25rem}.shortcut-hint{display:none}\n"
"}\n"
"@media (max-width:440px){\n"
" .cfg-row{grid-template-columns:1fr;gap:.4rem}\n"
"}\n"
"</style></head><body>\n"
"<header class=\"top\"><div class=\"top-in\">\n"
"<div class=\"brand\"><img class=\"brand-logo\" src=\"/logo.png\" width=\"34\" height=\"34\" alt=\"Logo Khoa KTMT\"><div class=\"brand-txt\"><h1 data-t=\"title\">Nhận diện ký hiệu tay</h1><div class=\"brand-sub\"><span data-t=\"dept\">Khoa KTMT · CE340</span><span>·</span><span class=\"state-txt\" id=\"st\"><span id=\"s\">Đang kết nối</span></span></div></div></div>\n"
"<button class=\"icon-cfg\" id=\"btnCfg\" type=\"button\" data-tt=\"settings\" title=\"Cài đặt\" data-ta=\"settings\" aria-label=\"Cài đặt\"><svg viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"1.8\" stroke-linecap=\"round\" stroke-linejoin=\"round\" aria-hidden=\"true\"><circle cx=\"12\" cy=\"12\" r=\"3\"/><path d=\"M19.4 15a1.65 1.65 0 0 0 .33 1.82l.06.06a2 2 0 1 1-2.83 2.83l-.06-.06a1.65 1.65 0 0 0-1.82-.33 1.65 1.65 0 0 0-1 1.51V21a2 2 0 1 1-4 0v-.09a1.65 1.65 0 0 0-1-1.51 1.65 1.65 0 0 0-1.82.33l-.06.06a2 2 0 1 1-2.83-2.83l.06-.06a1.65 1.65 0 0 0 .33-1.82 1.65 1.65 0 0 0-1.51-1H3a2 2 0 1 1 0-4h.09a1.65 1.65 0 0 0 1.51-1 1.65 1.65 0 0 0-.33-1.82l-.06-.06a2 2 0 1 1 2.83-2.83l.06.06a1.65 1.65 0 0 0 1.82.33h.08a1.65 1.65 0 0 0 1-1.51V3a2 2 0 1 1 4 0v.09a1.65 1.65 0 0 0 1 1.51 1.65 1.65 0 0 0 1.82-.33l.06-.06a2 2 0 1 1 2.83 2.83l-.06.06a1.65 1.65 0 0 0-.33 1.82v.08a1.65 1.65 0 0 0 1.51 1H21a2 2 0 1 1 0 4h-.09a1.65 1.65 0 0 0-1.51 1z\"/></svg></button>\n"
"</div></header>\n"
"<main class=\"wrap\">\n"
"<div class=\"cam-col\">\n"
"<div class=\"viewer\"><img id=\"cam\" data-talt=\"camAlt\" alt=\"Hình từ camera\"><div id=\"box\" style=\"left:12.5%;top:0;width:75%;height:100%\"></div><div id=\"off\">Đang kết nối camera…</div></div>\n"
"<div class=\"strip\" id=\"camStrip\"><div class=\"strip-left\" id=\"inpBlock\"><div class=\"inpw\"><canvas id=\"inp\" width=\"96\" height=\"96\"></canvas><button class=\"zoom\" id=\"zb\" type=\"button\" data-tt=\"zoom\" title=\"Phóng to ảnh input model\" data-ta=\"zoom\" aria-label=\"Phóng to ảnh input model\">⤢</button></div><div class=\"strip-meta\"><b data-t=\"mIn\">Input model (96×96)</b><span class=\"muted num\"><span id=\"f\">-</span> fps</span></div></div><div class=\"strip-right\"><button class=\"sm\" id=\"cb\" type=\"button\">Tắt camera</button></div></div>\n"
"</div>\n"
"<div class=\"work-col\">\n"
"<div class=\"card\">\n"
"<section class=\"sec\"><div class=\"sec-head\"><span class=\"label\" data-t=\"mode\">Kiểu gõ</span><span class=\"muted\"><span data-t=\"voice\">Đọc âm</span>: <b id=\"gv\">-</b></span></div>\n"
"<div class=\"tabs\" role=\"group\" data-ta=\"mode\" aria-label=\"Kiểu gõ\"><button id=\"mo0\" type=\"button\" data-c=\"m_num\" data-t=\"m0\">Số</button><button id=\"mo1\" type=\"button\" data-c=\"m_telex\" data-t=\"m1\">Telex</button><button id=\"mo2\" type=\"button\" data-c=\"m_vi\" data-t=\"m2\">Tiếng Việt</button><button id=\"mo3\" type=\"button\" data-c=\"m_en\" data-t=\"m3\">Tiếng Anh</button></div>\n"
"<div id=\"lg\" hidden><span class=\"label\" data-t=\"readNum\">Đọc số bằng</span><div class=\"tabs two\" role=\"group\" data-ta=\"readNum\" aria-label=\"Đọc số bằng\"><button id=\"lv\" type=\"button\" data-c=\"vi\" data-t=\"vi\">Tiếng Việt</button><button id=\"le\" type=\"button\" data-c=\"en\" data-t=\"en\">Tiếng Anh</button></div></div>\n"
"</section>\n"
"<section class=\"sec\" aria-live=\"polite\"><div class=\"sec-head\"><span class=\"label\" data-t=\"text\">Nội dung</span><span class=\"sec-right\"><span class=\"muted num\"><span id=\"n\">0</span> <span data-t=\"chars\">ký tự</span></span><button class=\"icon-say\" id=\"btnSay\" type=\"button\" disabled data-tt=\"sayAll\" title=\"Đọc nội dung\" data-ta=\"sayAll\" aria-label=\"Đọc nội dung\"><svg viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"1.8\" stroke-linecap=\"round\" stroke-linejoin=\"round\" aria-hidden=\"true\"><polygon points=\"11 5 6 9 2 9 2 15 6 15 11 19 11 5\"/><path d=\"M15.54 8.46a5 5 0 0 1 0 7.07\"/><path d=\"M19.07 4.93a10 10 0 0 1 0 14.14\"/></svg></button></span></div>\n"
"<p class=\"txt\"><span class=\"in\"><span id=\"t\"></span><span id=\"w\"></span><span class=\"caret\"></span><span id=\"ph\" data-t=\"ph\">Chưa có chữ</span></span></p>\n"
"<div class=\"fix-bar\" id=\"fixBar\" hidden><span id=\"fixMsg\"></span><button class=\"sm fix-undo\" id=\"btnUndoFix\" type=\"button\" data-t=\"undoFix\">Hoàn tác</button></div>\n"
"</section>\n"
"<section class=\"sec seen\"><b class=\"sign-box\" id=\"l\">–</b><div class=\"seen-info\"><div class=\"seen-top\"><span class=\"muted\"><span data-t=\"seeing\">Đang nhận</span><span id=\"lk\"></span></span><span class=\"num\" style=\"font-weight:700\" id=\"p\"></span></div><div class=\"bar\"><i id=\"pb\"></i></div></div></section>\n"
"</div>\n"
"<div class=\"actions\"><button type=\"button\" data-c=\"space\" data-t=\"space\">Cách</button><button type=\"button\" data-c=\"del\" data-t=\"del\">Xoá</button><button type=\"button\" data-c=\"ok\" class=\"primary\" data-t=\"ok\">Xác nhận</button><button type=\"button\" data-c=\"clear\" class=\"text-danger\" data-t=\"clear\">Xoá hết</button></div>\n"
"</div></main>\n"
"<div class=\"test-wrap\" id=\"testWrap\" hidden><section class=\"test-card\">\n"
"<div class=\"test-top\"><h2 data-t=\"testTitle\">Test nhận diện</h2>\n"
"<div class=\"test-meta\" id=\"testMeta\" hidden><span><span data-t=\"testerLbl\">Người test:</span> <b id=\"whoName\">-</b></span><button class=\"sm\" id=\"btnChangeWho\" type=\"button\" data-t=\"change\">Đổi</button><span class=\"num\"><span data-t=\"okLbl\">Đúng</span> <b id=\"nd\">0</b> · <span data-t=\"badLbl\">Sai</span> <b id=\"ns\">0</b> · <span id=\"ep\">0/0</span></span></div>\n"
"<div class=\"test-right\"><button class=\"sm\" id=\"ez\" type=\"button\" hidden disabled data-t=\"saveZip\">Tải file ZIP</button><a class=\"dl-link\" id=\"edl\" hidden>Tải ZIP</a><button class=\"ghost sm\" id=\"btnCloseTest\" type=\"button\" data-t=\"close\">Đóng</button></div>\n"
"</div>\n"
"<div class=\"picker\" id=\"whoPicker\"><span data-t=\"pickPrompt\">Ai đang test:</span><button class=\"pick\" type=\"button\" data-who=\"Nguyên\">Nguyên</button><button class=\"pick\" type=\"button\" data-who=\"An\">An</button><button class=\"pick\" type=\"button\" id=\"btnOtherWho\" data-t=\"otherWho\">Tên khác</button><span class=\"custom-who\" id=\"customWhoBox\" hidden><input id=\"ew\" type=\"text\" value=\"nguyen\" maxlength=\"48\" placeholder=\"Nhập tên…\" aria-label=\"Tên người test\"><button class=\"primary sm\" id=\"btnStartCustom\" type=\"button\" data-t=\"startBtn\">Bắt đầu</button></span></div>\n"
"<div id=\"rateBody\" hidden>\n"
"<div class=\"rate-row\"><select id=\"ex\" aria-label=\"Chữ đang thử\"><option value=\"\">-</option></select><button id=\"en\" type=\"button\" data-t=\"next\">Tiếp</button><button id=\"ed\" type=\"button\" class=\"text-ok\" disabled data-t=\"right\">Đúng</button><button id=\"es\" type=\"button\" class=\"text-err\" disabled data-t=\"wrong\">Sai</button><button id=\"eu\" type=\"button\" class=\"ghost\" disabled data-t=\"undo\">Bỏ câu vừa chấm</button></div>\n"
"<div class=\"eval-log\" id=\"em\">Chọn chữ muốn thử rồi bấm Đúng hoặc Sai. File ZIP tải về có sẵn trang tổng hợp lỗi.</div>\n"
"<div class=\"shortcut-hint\" data-t=\"shortcuts\">Phím nhanh trên máy tính: D Đúng, S Sai, N Tiếp, Z Bỏ câu vừa chấm</div>\n"
"</div></section></div>\n"
"<div class=\"modal\" id=\"mdl\" hidden><div class=\"mbox\" role=\"dialog\" aria-modal=\"true\" aria-labelledby=\"mt\">\n"
"<div class=\"mhead\"><div><h3 id=\"mt\" data-t=\"mTitle\">Input model (96×96)</h3><div class=\"muted\" data-t=\"mDesc\">Ảnh xám thật từ mạch</div></div><button class=\"ghost mclose\" id=\"mx\" type=\"button\" data-ta=\"close\" aria-label=\"Đóng\">×</button></div>\n"
"<canvas id=\"big\" width=\"96\" height=\"96\"></canvas><div id=\"mf\" class=\"num\">&nbsp;</div>\n"
"</div></div>\n"
"<div class=\"modal\" id=\"cfgModal\" hidden><div class=\"mbox\" role=\"dialog\" aria-modal=\"true\" aria-labelledby=\"cfgTitle\">\n"
"<div class=\"mhead\"><h3 id=\"cfgTitle\" data-t=\"cfgTitle\">Cài đặt</h3><button class=\"ghost mclose\" id=\"btnCfgClose\" type=\"button\" data-ta=\"close\" aria-label=\"Đóng\">×</button></div>\n"
"<div class=\"tabs eq3 cfg-tabs\" role=\"tablist\">\n"
"<button id=\"tabDisp\" class=\"on\" type=\"button\" data-t=\"appearance\">Hiển thị</button>\n"
"<button id=\"tabWifi\" type=\"button\" data-t=\"wifiTab\">Wi-Fi</button>\n"
"<button id=\"tabCam\" type=\"button\" data-t=\"camSec\">Camera</button>\n"
"</div>\n"
"<div id=\"paneDisp\">\n"
"<div class=\"cfg-row\"><span class=\"muted\" data-t=\"themeLbl\">Nền</span><div class=\"cfg-seg\"><button id=\"themeDark\" type=\"button\" data-t=\"dark\">Tối</button><button id=\"themeLight\" type=\"button\" data-t=\"light\">Sáng</button></div></div>\n"
"<div class=\"cfg-row\"><span class=\"muted\" data-t=\"fontLbl\">Cỡ chữ</span><div class=\"cfg-seg s3\"><button id=\"fsMd\" type=\"button\" data-t=\"fsMd\">Vừa</button><button id=\"fsLg\" type=\"button\" data-t=\"fsLg\">Lớn</button><button id=\"fsXl\" type=\"button\" data-t=\"fsXl\">Rất lớn</button></div></div>\n"
"<div class=\"cfg-row\"><span class=\"muted\" data-t=\"langLbl\">Ngôn ngữ</span><div class=\"cfg-seg\"><button id=\"uv\" type=\"button\" lang=\"vi\">Tiếng Việt</button><button id=\"ue\" type=\"button\" lang=\"en\">English</button></div></div>\n"
"<div class=\"cfg-row\"><span class=\"muted\" data-t=\"autoFixLbl\">Sửa từ khi xác nhận</span><div class=\"cfg-seg\"><button id=\"fxOff\" type=\"button\" data-t=\"offU\">Tắt</button><button id=\"fxOn\" type=\"button\" data-t=\"onU\">Bật</button></div></div>\n"
"<div class=\"cfg-row\"><span class=\"muted\" data-t=\"webTtsLbl\">Đọc từ khi xác nhận</span><div class=\"cfg-seg\"><button id=\"spOff\" type=\"button\" data-t=\"offU\">Tắt</button><button id=\"spOn\" type=\"button\" data-t=\"onU\">Bật</button></div></div>\n"
"<div class=\"cfg-row\"><span class=\"muted\" data-t=\"testMode\">Chế độ Test</span><button class=\"sm cfg-full\" id=\"btnTest\" type=\"button\" data-t=\"openTest\">Mở Test nhận diện</button></div>\n"
"</div>\n"
"<div id=\"paneWifi\" hidden>\n"
"<div class=\"wifi-top\"><span class=\"muted\" data-t=\"wifiHint\">Mạng Wi-Fi 2.4 GHz quanh đây</span><button class=\"sm\" id=\"btnScan\" type=\"button\" data-t=\"scan\">Tìm lại</button></div>\n"
"<div class=\"wifi-cur\"><span id=\"wst\">Chưa kết nối</span><a id=\"wlink\" hidden target=\"_blank\" rel=\"noopener\"></a><button class=\"ghost sm text-danger\" id=\"btnWifiForget\" type=\"button\" hidden data-t=\"forget\">Quên mạng này</button></div>\n"
"<div class=\"wifi-list\" id=\"wifiList\"></div>\n"
"<div class=\"wifi-msg\" id=\"wmsg\" hidden></div>\n"
"<div class=\"wifi-manual\"><button class=\"ghost sm\" id=\"btnManualToggle\" type=\"button\" data-t=\"manualWifi\">Nhập tên Wi-Fi khác</button>\n"
"<div class=\"wifi-manual-box\" id=\"manualBox\" hidden><input id=\"wssid\" type=\"text\" maxlength=\"32\" placeholder=\"Tên Wi-Fi (SSID)\" autocomplete=\"off\"><input id=\"wpass\" type=\"password\" maxlength=\"63\" placeholder=\"Mật khẩu (bỏ trống nếu không khoá)\" autocomplete=\"off\"><div class=\"wifi-actions\"><button class=\"primary sm\" id=\"btnManualConn\" type=\"button\" data-t=\"connect\">Kết nối</button><button class=\"ghost sm\" id=\"btnManualCancel\" type=\"button\" data-t=\"cancel\">Huỷ</button></div></div>\n"
"</div></div>\n"
"<div id=\"paneCam\" hidden>\n"
"<div class=\"cfg-row\"><span class=\"muted\" data-t=\"vflip\">Lật dọc</span><div class=\"cfg-seg\"><button id=\"vfOff\" type=\"button\" data-t=\"offU\">Tắt</button><button id=\"vfOn\" type=\"button\" data-t=\"onU\">Bật</button></div></div>\n"
"<div class=\"cfg-row\"><span class=\"muted\" data-t=\"hflip\">Lật ngang</span><div class=\"cfg-seg\"><button id=\"hmOff\" type=\"button\" data-t=\"offU\">Tắt</button><button id=\"hmOn\" type=\"button\" data-t=\"onU\">Bật</button></div></div>\n"
"<div class=\"cfg-row\"><span class=\"muted\" data-t=\"mIn\">Input model (96×96)</span><div class=\"cfg-seg\"><button id=\"stOff\" type=\"button\" data-t=\"hide\">Ẩn</button><button id=\"stOn\" type=\"button\" data-t=\"show\">Hiện</button></div></div>\n"
"<div class=\"cfg-row\"><span class=\"muted\" data-t=\"mDesc\">Ảnh xám thật từ mạch</span><button class=\"sm cfg-full\" id=\"btnOpenSnap\" type=\"button\" data-t=\"realSnap\">Phóng to ảnh từ mạch</button></div>\n"
"<div class=\"warn\" id=\"vw\" hidden data-t=\"flipWarn\">Đang lật khác mặc định, dễ nhận sai.</div>\n"
"</div></div></div>\n"
"<script>\n"
"const $=i=>document.getElementById(i),RT=document.documentElement,FS=['md','lg','xl'];\n"
"function set(id,v){const e=$(id);if(!e)return;v=String(v);if(e.textContent!==v)e.textContent=v}\n"
"function on_(id,v){const e=$(id);if(!e)return;e.classList.toggle('on',v);e.setAttribute('aria-pressed',v)}\n"
"const T={vi:{title:'Nhận diện ký hiệu tay',dept:'Khoa KTMT · CE340',settings:'Cài đặt',\n"
" testMode:'Chế độ Test',openTest:'Mở Test nhận diện',closeTest:'Đang bật · Đóng Test',\n"
" wifiTab:'Wi-Fi',wifiHint:'Mạng Wi-Fi 2.4 GHz quanh đây',\n"
" scan:'Tìm lại',scanning:'Đang tìm…',manualWifi:'Nhập tên Wi-Fi khác',connect:'Kết nối',cancel:'Huỷ',\n"
" forget:'Quên mạng này',show:'Hiện',hide:'Ẩn',secured:'Có mật khẩu',openNet:'Không mật khẩu',\n"
" sigStrong:'Sóng mạnh',sigMid:'Sóng vừa',sigWeak:'Sóng yếu',noNet:'Chưa tìm thấy mạng Wi-Fi 2.4 GHz nào.',\n"
" st_ready:'Đang chạy',st_boot:'Đang khởi động',st_camera:'Đang chờ camera',st_fault:'Lỗi model',conn:'Đang kết nối',lost:'Mất kết nối',\n"
" camAlt:'Hình từ camera',camWait:'Đang kết nối camera…',camIsOff:'Camera đang tắt',camOff:'Tắt camera',camOn:'Bật camera',\n"
" mIn:'Input model (96×96)',zoom:'Phóng to ảnh input model',mTitle:'Input model (96×96)',mDesc:'Ảnh xám thật từ mạch',realSnap:'Phóng to ảnh từ mạch',\n"
" vflip:'Lật dọc',hflip:'Lật ngang',onU:'Bật',offU:'Tắt',refresh:'làm mới',noSnap:'Chưa có ảnh từ mạch',flipWarn:'Đang lật khác mặc định, dễ nhận sai.',\n"
" mode:'Kiểu gõ',voice:'Đọc âm',m0:'Số',m1:'Telex',m2:'Tiếng Việt',m3:'Tiếng Anh',readNum:'Đọc số bằng',vi:'Tiếng Việt',en:'Tiếng Anh',\n"
" text:'Nội dung',chars:'ký tự',ph:'Chưa có chữ',seeing:'Đang nhận',space:'Cách',del:'Xoá',ok:'Xác nhận',clear:'Xoá hết',\n"
" testTitle:'Test nhận diện',testerLbl:'Người test:',change:'Đổi',okLbl:'Đúng',badLbl:'Sai',saveZip:'Tải file ZIP',close:'Đóng',\n"
" pickPrompt:'Ai đang test:',otherWho:'Tên khác',startBtn:'Bắt đầu',next:'Tiếp',right:'Đúng',wrong:'Sai',undo:'Bỏ câu vừa chấm',\n"
" shortcuts:'Phím nhanh trên máy tính: D Đúng, S Sai, N Tiếp, Z Bỏ câu vừa chấm',\n"
" cfgTitle:'Cài đặt',appearance:'Hiển thị',themeLbl:'Nền',light:'Sáng',dark:'Tối',fontLbl:'Cỡ chữ',fsMd:'Vừa',fsLg:'Lớn',fsXl:'Rất lớn',langLbl:'Ngôn ngữ',camSec:'Camera',\n"
" autoFixLbl:'Sửa từ khi xác nhận',webTtsLbl:'Đọc từ khi xác nhận',sayAll:'Đọc nội dung',fixedPre:'Đã sửa ',undoFix:'Hoàn tác'},\n"
"en:{title:'Hand sign recognition',dept:'CE Faculty · CE340',settings:'Settings',\n"
" testMode:'Test mode',openTest:'Open recognition test',closeTest:'Active · Close test',\n"
" wifiTab:'Wi-Fi',wifiHint:'Nearby 2.4 GHz Wi-Fi networks',\n"
" scan:'Rescan',scanning:'Scanning…',manualWifi:'Enter hidden network',connect:'Connect',cancel:'Cancel',\n"
" forget:'Forget network',show:'Show',hide:'Hide',secured:'Password',openNet:'Open',\n"
" sigStrong:'Strong',sigMid:'Medium',sigWeak:'Weak',noNet:'No 2.4 GHz Wi-Fi networks found.',\n"
" st_ready:'Running',st_boot:'Starting',st_camera:'Waiting for camera',st_fault:'Model error',conn:'Connecting',lost:'Disconnected',\n"
" camAlt:'Camera feed',camWait:'Connecting to camera…',camIsOff:'Camera is off',camOff:'Turn off',camOn:'Turn on',\n"
" mIn:'Model input (96×96)',zoom:'Enlarge model input',mTitle:'Model input (96×96)',mDesc:'Real grayscale frame from board',realSnap:'Enlarge board view',\n"
" vflip:'Flip',hflip:'Mirror',onU:'On',offU:'Off',refresh:'refresh',noSnap:'No image from board yet',flipWarn:'Orientation differs from default; accuracy may drop.',\n"
" mode:'Input mode',voice:'Speech',m0:'Numbers',m1:'Telex',m2:'Vietnamese',m3:'English',readNum:'Read numbers in',vi:'Vietnamese',en:'English',\n"
" text:'Text',chars:'chars',ph:'No text yet',seeing:'Seeing',space:'Space',del:'Delete',ok:'Confirm',clear:'Clear all',\n"
" testTitle:'Recognition test',testerLbl:'Tester:',change:'Switch',okLbl:'Pass',badLbl:'Fail',saveZip:'Download ZIP',close:'Close',\n"
" pickPrompt:'Who is testing:',otherWho:'Other',startBtn:'Start',next:'Next',right:'Pass',wrong:'Fail',undo:'Undo last',\n"
" shortcuts:'Keyboard: D Pass, S Fail, N Next, Z Undo last',\n"
" cfgTitle:'Settings',appearance:'Display',themeLbl:'Theme',light:'Light',dark:'Dark',fontLbl:'Text size',fsMd:'Medium',fsLg:'Large',fsXl:'Extra large',langLbl:'Language',camSec:'Camera',\n"
" autoFixLbl:'Auto-fix on confirm',webTtsLbl:'Speak on confirm',sayAll:'Read text aloud',fixedPre:'Fixed ',undoFix:'Undo'}};\n"
"let UL='vi';try{if(localStorage.getItem('hsr-ui')=='en')UL='en'}catch(e){}\n"
"const QP=new URLSearchParams(location.search),QL=QP.get('lang');if(QL=='vi'||QL=='en')UL=QL;\n"
"const L=k=>T[UL][k]||T.vi[k]||k;\n"
"function setTheme(t){RT.dataset.theme=t;try{localStorage.setItem('hsr-theme',t)}catch(e){}\n"
" on_('themeDark',t=='dark');on_('themeLight',t=='light')}\n"
"function setFS(f){if(!FS.includes(f))f='md';RT.dataset.fs=f;try{localStorage.setItem('hsr-fs',f)}catch(e){}\n"
" on_('fsMd',f=='md');on_('fsLg',f=='lg');on_('fsXl',f=='xl')}\n"
"let stripOn=true,autoFix=true,webTts=true;\n"
"try{if(localStorage.getItem('hsr-strip')=='0')stripOn=false;\n"
" if(localStorage.getItem('hsr-fix')=='0')autoFix=false;\n"
" if(localStorage.getItem('hsr-tts')=='0')webTts=false}catch(e){}\n"
"function setStrip(v){stripOn=!!v;$('inpBlock').hidden=!stripOn;on_('stOn',stripOn);on_('stOff',!stripOn);\n"
" try{localStorage.setItem('hsr-strip',stripOn?'1':'0')}catch(e){}}\n"
"function syncDefer(){if(S&&S.df!==undefined){const mute=!$('testWrap').hidden&&!$('rateBody').hidden,want=(autoFix||webTts)&&!mute;if(!!S.df!==want)c(want?'defer_on':'defer_off')}}\n"
"function setAutoFix(v){autoFix=!!v;on_('fxOn',autoFix);on_('fxOff',!autoFix);\n"
" try{localStorage.setItem('hsr-fix',autoFix?'1':'0')}catch(e){}\n"
" if(S&&wordHist.length){let pv='';lastFix=null;\n"
"  for(let i=0;i<wordHist.length;i++){const rw=wordHist[i].raw,fw=(autoFix&&S.mi!==0)?fixWord(rw,S.mi,pv,null):rw;\n"
"   wordHist[i].fixed=fw;if(fw!==rw)lastFix={idx:i,raw:rw,fixed:fw};pv=fw}\n"
"  const trailing=/\\s$/.test(S.text||'');dispText=wordHist.map(x=>x.fixed).join(' ')+(trailing&&wordHist.length?' ':'');\n"
"  set('t',dispText);renderFixBar()}syncDefer()}\n"
"function setWebTts(v){webTts=!!v;on_('spOn',webTts);on_('spOff',!webTts);\n"
" try{localStorage.setItem('hsr-tts',webTts?'1':'0')}catch(e){}if(!webTts)stopSpeak();syncDefer()}\n"
"function syncTestBtn(){const open=!$('testWrap').hidden;set('btnTest',L(open?'closeTest':'openTest'));$('btnTest').classList.toggle('primary',open);syncDefer()}\n"
"function applyLang(){\n"
" RT.lang=UL;document.title=L('title');\n"
" document.querySelectorAll('[data-t]').forEach(e=>{e.textContent=L(e.dataset.t)});\n"
" document.querySelectorAll('[data-tt]').forEach(e=>{e.title=L(e.dataset.tt)});\n"
" document.querySelectorAll('[data-ta]').forEach(e=>e.setAttribute('aria-label',L(e.dataset.ta)));\n"
" document.querySelectorAll('[data-talt]').forEach(e=>{e.alt=L(e.dataset.talt)});\n"
" on_('uv',UL=='vi');on_('ue',UL=='en');\n"
" setTheme(RT.dataset.theme||'dark');setFS(RT.dataset.fs||'md');setStrip(stripOn);setAutoFix(autoFix);setWebTts(webTts);syncTestBtn();renderFixBar();\n"
" $('btnScan').textContent=wScanning?L('scanning'):L('scan');camText();draw();renderWifiList()}\n"
"$('themeLight').onclick=()=>setTheme('light');$('themeDark').onclick=()=>setTheme('dark');\n"
"$('fsMd').onclick=()=>setFS('md');$('fsLg').onclick=()=>setFS('lg');$('fsXl').onclick=()=>setFS('xl');\n"
"$('stOn').onclick=()=>setStrip(true);$('stOff').onclick=()=>setStrip(false);\n"
"$('fxOn').onclick=()=>setAutoFix(true);$('fxOff').onclick=()=>setAutoFix(false);\n"
"$('spOn').onclick=()=>setWebTts(true);$('spOff').onclick=()=>setWebTts(false);\n"
"function setUL(x){UL=x;try{localStorage.setItem('hsr-ui',x)}catch(e){}applyLang()}\n"
"$('uv').onclick=()=>setUL('vi');$('ue').onclick=()=>setUL('en');\n"
"function c(x){fetch('/cmd?c='+x,{method:'POST'}).catch(()=>{})}\n"
"document.querySelectorAll('[data-c]').forEach(b=>b.onclick=()=>c(b.dataset.c));\n"
"document.addEventListener('pointerup',e=>{const b=e.target.closest('button');if(b&&e.pointerType=='mouse')b.blur()});\n"
"function anyModal(){return !$('mdl').hidden||!$('cfgModal').hidden}\n"
"const KEY={' ':'space','Backspace':'del','Enter':'ok'};\n"
"document.addEventListener('keydown',e=>{\n"
" if(e.key=='Escape'){closeM();closeCfg();return}\n"
" const k=KEY[e.key];if(!k||e.ctrlKey||e.metaKey||e.altKey||e.repeat)return;\n"
" if(anyModal())return;\n"
" if(e.target.closest('input,select,textarea')||(e.target.closest('button,a')&&!e.target.closest('.actions')))return;\n"
" e.preventDefault();c(k);\n"
" const b=document.querySelector('.actions [data-c=\"'+k+'\"]');if(b){b.classList.add('hit');setTimeout(()=>b.classList.remove('hit'),120)}});\n"
"$('vfOn').onclick=()=>c('vflip_on');$('vfOff').onclick=()=>c('vflip_off');\n"
"$('hmOn').onclick=()=>c('hmirror_on');$('hmOff').onclick=()=>c('hmirror_off');\n"
"function setTestOpen(v){$('testWrap').hidden=!v;syncTestBtn()}\n"
"function selectTester(name){const clean=(name||'').trim();if(!clean)return;\n"
" $('ew').value=clean;if($('ew').oninput)$('ew').oninput();\n"
" set('whoName',clean);$('whoPicker').hidden=true;$('customWhoBox').hidden=true;\n"
" $('testMeta').hidden=false;$('rateBody').hidden=false;$('ez').hidden=false}\n"
"$('btnTest').onclick=()=>{const v=$('testWrap').hidden;setTestOpen(v);if(v)closeCfg()};\n"
"$('btnCloseTest').onclick=()=>setTestOpen(false);\n"
"$('btnChangeWho').onclick=()=>{$('whoPicker').hidden=false;$('testMeta').hidden=true;$('rateBody').hidden=true;$('ez').hidden=true};\n"
"document.querySelectorAll('.pick[data-who]').forEach(b=>b.onclick=()=>selectTester(b.dataset.who));\n"
"$('btnOtherWho').onclick=()=>{$('customWhoBox').hidden=false;$('ew').focus();$('ew').select()};\n"
"$('btnStartCustom').onclick=()=>selectTester($('ew').value);\n"
"$('ew').addEventListener('keydown',e=>{if(e.key=='Enter'){e.preventDefault();selectTester($('ew').value)}});\n"
"const CMD={KHOANG_TRANG:['␣','space'],XOA:['⌫','del'],XAC_NHAN:['⏎','ok']};\n"
"const ST={ready:'ok',boot:'wait',camera:'wait',fault:'err'};\n"
"const VW=['AÁÀẢÃẠ','ĂẮẰẲẴẶ','ÂẤẦẨẪẬ','EÉÈẺẼẸ','ÊẾỀỂỄỆ','IÍÌỈĨỊ','OÓÒỎÕỌ','ÔỐỒỔỖỘ','ƠỚỜỞỠỢ','UÚÙỦŨỤ','ƯỨỪỬỮỰ','YÝỲỶỸỴ'];\n"
"const VBASE=['A','A','A','E','E','I','O','O','O','U','U','Y'],VMOD=['','W','A','','E','','','O','W','','W',''],TONEK=['','S','F','R','X','5'];\n"
"const VMAP=new Map();for(let r=0;r<12;r++)for(let t=0;t<6;t++)VMAP.set(VW[r][t],[r,t]);\n"
"const ASL_NB={A:'ESMNTO',B:'FWV',C:'OQE',D:'XTLK',E:'ASMNTO',F:'BW',G:'HT',H:'GU',I:'YLX',K:'RUVD',L:'IXYD',M:'NSATE',N:'MSATE',O:'CQA',P:'QKG',Q:'PGO',R:'UVK',S:'ATNME',T:'ASNMDE',U:'RVKH',V:'RUKB',W:'BFV',X:'DLIS',Y:'IL'};\n"
"const VI_ONS=new Set(['','B','C','CH','D','G','GH','GI','H','K','KH','L','M','N','NG','NGH','NH','P','PH','QU','R','S','T','TH','TR','V','X']);\n"
"const VI_COD=new Set(['','C','CH','M','N','NG','NH','P','T']);\n"
"const VI_RAW='XIN CHÀO CẢM ƠN LỖI TẠM BIỆT VÂNG DẠ ĐÚNG SAI KHÔNG CÓ ĐƯỢC TỐT RẤT ĐẸP XẤU KHỎE MỆT VUI BUỒN ĐÓI KHÁT ĐAU BỆNH THẦY CÔ BẠN ANH CHỊ EM TÔI MÌNH TA NHÓM NGƯỜI BÁC SĨ SINH VIÊN AN NHÂN THIÊN HOÀNG NGUYÊN TRANG QUÂN MINH CẦN GIÚP ĐỠ HỖ TRỢ NƯỚC ĂN UỐNG CƠM PHỞ BÁNH SỮA TRÀ THUỐC ĐI VỀ ĐẾN Ở LẠI NHÀ PHÒNG TRƯỜNG LỚP HỌC THI ĐỌC VIẾT NGHE NÓI NHÌN XEM HỎI TRẢ LỜI HIỂU BIẾT MUỐN THÍCH YÊU GẶP CHỜ ĐỢI GỌI MỞ ĐÓNG BẬT TẮT LẤY ĐƯA CHO MUA BÁN LÀM NGHỈ NGỦ DẬY CHẠY NGỒI ĐỨNG HÔM NAY MAI QUA SÁNG TRƯA CHIỀU TỐI ĐÊM GIỜ PHÚT NGÀY THÁNG NĂM BÂY SỚM MUỘN NHANH CHẬM ĐÂY ĐÓ KIA TRÊN DƯỚI TRONG NGOÀI TRƯỚC SAU TRÁI PHẢI GẦN XA ĐƯỜNG XE HỆ THỐNG NHẬN DIỆN KÝ HIỆU TAY NGÔN NGỮ TIẾNG VIỆT NAM CHỮ SỐ CÂU TỪ ĐỒ ÁN BÁO CÁO MÔN KHOA MÁY TÍNH NHÚNG MẠCH MÔ HÌNH DỮ LIỆU MẠNG ĐIỆN ĐÈN BÀN GHẾ SÁCH BÚT QUẠT CỬA KẾT QUẢ CHÍNH XÁC THÀNH CÔNG XOÁ CÁCH THỬ MỚI CŨ LỚN NHỎ CAO THẤP DÀI NGẮN NHIỀU ÍT ĐỦ THIẾU NÓNG LẠNH SẠCH MƯA NẮNG GIÓ TRỜI ĐẤT HOA CÂY LÀ VÀ HOẶC NHƯNG VÌ NÊN NẾU THÌ ĐÃ ĐANG SẼ CŨNG RỒI NỮA NHÉ Ạ ƠI GÌ SAO ĐÂU NÀO AI KHI BAO MỘT HAI BA BỐN NĂM SÁU BẢY TÁM CHÍN MƯỜI TRĂM NGHÌN CẢ ĐỀU QUÁ LẮM HƠN NHẤT MỖI TỪNG CỦA VỚI BẰNG THEO TẠI ĐẦU MẮT TAI MŨI MIỆNG CHÂN TIM BỤNG LƯNG CỔ TÓC ÁO QUẦN GIÀY MŨ TÚI TIỀN TÊN TUỔI QUÊ PHÁT LOA BẢNG PHÍM ĐIỂM ĐẠT GIỎI KHÁ CHÀO MỪNG KÍNH CHÚC SỨC BÌNH YÊN HẠNH PHÚC GIA ĐÌNH CHA MẸ CON BẠN BÈ UIT KTMT OK';\n"
"const VI_WORDS=new Set(VI_RAW.split(' '));\n"
"function stripDia(w){let o='';for(const ch of (w||'').toUpperCase()){if(ch=='Đ')o+='D';else{const m=VMAP.get(ch);o+=m?VBASE[m[0]]:ch}}return o}\n"
"const VI_PLAIN=new Set();for(const w of VI_WORDS)VI_PLAIN.add(stripDia(w));\n"
"const EN_WORDS=new Set('HELLO HI HEY THANK THANKS YOU PLEASE SORRY GOOD MORNING AFTERNOON EVENING NIGHT BYE GOODBYE YES NO OKAY OK HELP NEED WANT WATER FOOD DRINK EAT HOME HOUSE SCHOOL CLASS TEST DEMO HAND SIGN LANGUAGE SYSTEM MODEL SMART BOARD TEAM FRIEND TEACHER STUDENT NAME FINE GREAT WELCOME WORK TIME TODAY TOMORROW LOVE HAPPY SORRY STOP START WAIT COME GO READ WRITE SPEAK HEAR SEE LOOK BOOK PEN TABLE CHAIR ROOM DOOR LIGHT PHONE COMPUTER EMBEDDED TINYML FINAL PROJECT REPORT RESULT PASS FAIL RIGHT WRONG ONE TWO THREE FOUR FIVE SIX SEVEN EIGHT NINE TEN'.split(' '));\n"
"const VI_BI={XIN:['CHÀO','LỖI'],CẢM:['ƠN'],TẠM:['BIỆT'],CHÀO:['THẦY','CÔ','BẠN','ANH','CHỊ','EM','MỪNG'],ĐỒ:['ÁN'],BÁO:['CÁO'],HỆ:['THỐNG'],NHẬN:['DIỆN'],KÝ:['HIỆU'],NGÔN:['NGỮ'],TIẾNG:['VIỆT','ANH'],MÁY:['TÍNH'],KHOA:['KTMT'],THIÊN:['NHÂN'],HOÀNG:['AN'],MINH:['QUÂN'],HỖ:['TRỢ'],GIÚP:['ĐỠ'],THÀNH:['CÔNG'],XÁC:['NHẬN'],KẾT:['QUẢ'],CHÍNH:['XÁC'],BÁC:['SĨ'],SINH:['VIÊN'],MÔ:['HÌNH'],DỮ:['LIỆU'],TRẢ:['LỜI'],HÔM:['NAY','QUA'],SỨC:['KHỎE'],HẠNH:['PHÚC'],GIA:['ĐÌNH'],KÍNH:['CHÀO']};\n"
"const VI_BI_P={};for(const k in VI_BI)VI_BI_P[stripDia(k)]=VI_BI[k].map(stripDia);\n"
"const EN_BI={THANK:['YOU'],GOOD:['MORNING','NIGHT','AFTERNOON','EVENING'],HAND:['SIGN'],SIGN:['LANGUAGE'],FINAL:['PROJECT'],TINYML:['MODEL']};\n"
"function isVow(c){return c=='A'||c=='E'||c=='I'||c=='O'||c=='U'||c=='Y'}\n"
"function renderTelex(keys){\n"
" const u=[];let tone=0;\n"
" const vIdx=()=>{const idx=[];for(let i=0;i<u.length;i++){if(!isVow(u[i].b))continue;if(i>0&&u[i].b=='U'&&u[i-1].b=='Q')continue;if(i>0&&u[i].b=='I'&&u[i-1].b=='G'&&i+1<u.length&&isVow(u[i+1].b))continue;idx.push(i)}return idx};\n"
" for(let i=0;i<keys.length;i++){\n"
"  const k=keys[i],t=k=='S'?1:k=='F'?2:k=='R'?3:k=='X'?4:(k=='5'||k=='J')?5:0;\n"
"  if(t&&vIdx().length){if(t==tone){tone=0;if(k!='5')u.push({b:k,m:0})}else tone=t;continue}\n"
"  if(k=='5')continue;\n"
"  if(k=='W'){const idx=vIdx();let d=0;\n"
"   for(let j=idx.length-1;j>0&&!d;j--)if(u[idx[j-1]].b=='U'&&u[idx[j]].b=='O'&&idx[j]==idx[j-1]+1&&!u[idx[j-1]].m&&!u[idx[j]].m){u[idx[j-1]].m=3;u[idx[j]].m=3;d=1}\n"
"   for(let j=idx.length-1;j>=0&&!d;j--){const v=u[idx[j]];if(v.m){d=2;break}if(v.b=='A'){v.m=2;d=1}else if(v.b=='O'||v.b=='U'){v.m=3;d=1}}\n"
"   if(!d)u.push({b:'U',m:3});continue}\n"
"  if((k=='A'||k=='E'||k=='O')&&u.length&&u[u.length-1].b==k&&!u[u.length-1].m){u[u.length-1].m=1;continue}\n"
"  if(k=='D'&&u.length&&u[u.length-1].b=='D'&&!u[u.length-1].m){u[u.length-1].m=4;continue}\n"
"  u.push({b:k,m:0})}\n"
" const idx=vIdx();let tp=-1;\n"
" if(tone&&idx.length){for(const j of idx)if(u[j].m==1||u[j].m==2||u[j].m==3)tp=j;\n"
"  if(tp<0)tp=idx.length==1?idx[0]:idx.length>=3?idx[1]:(idx[1]+1<u.length?idx[1]:idx[0])}\n"
" const rowOf=x=>x.b=='A'?(x.m==2?1:x.m==1?2:0):x.b=='E'?(x.m==1?4:3):x.b=='I'?5:x.b=='O'?(x.m==1?7:x.m==3?8:6):x.b=='U'?(x.m==3?10:9):x.b=='Y'?11:-1;\n"
" let out='';for(let i=0;i<u.length;i++){const r=rowOf(u[i]);if(r>=0)out+=VW[r][i==tp?tone:0];else if(u[i].b=='D'&&u[i].m==4)out+='Đ';else out+=u[i].b}return out}\n"
"function toTelex(w){\n"
" const s=(w||'').toUpperCase();let out='',tone=0;\n"
" for(let i=0;i<s.length;i++){\n"
"  const ch=s[i];if(ch=='Đ'){out+='DD';continue}\n"
"  const m=VMAP.get(ch);if(!m){out+=ch;continue}\n"
"  const [r,t]=m;if(t)tone=t;\n"
"  if(r==10&&i+1<s.length){const m2=VMAP.get(s[i+1]);if(m2&&m2[0]==8){if(m2[1])tone=m2[1];out+='UOW';i++;continue}}\n"
"  out+=VBASE[r]+VMOD[r]}\n"
" return out+(tone?TONEK[tone]:'')}\n"
"function viValid(w){\n"
" const p=stripDia(w);if(!p||!/^[A-Z]+$/.test(p))return false;\n"
" let i=0;if(p.startsWith('QU')&&p.length>2&&isVow(p[2]))i=2;\n"
" else if(p.startsWith('GI')&&p.length>2&&isVow(p[2]))i=2;\n"
" else{while(i<p.length&&!isVow(p[i]))i++;if(!VI_ONS.has(p.slice(0,i)))return false}\n"
" const rest=p.slice(i);let j=0;while(j<rest.length&&isVow(rest[j]))j++;\n"
" return j>0&&j<=3&&VI_COD.has(rest.slice(j))}\n"
"function ed1(a,b){if(a==b)return true;const la=a.length,lb=b.length;if(Math.abs(la-lb)>1)return false;\n"
" if(la==lb){let d=0;for(let i=0;i<la;i++)if(a[i]!=b[i]&&++d>1)return false;return d==1}\n"
" const [s,l]=la<lb?[a,b]:[b,a];let i=0,j=0,d=0;while(i<s.length&&j<l.length){if(s[i]==l[j]){i++;j++}else{if(++d>1)return false;j++}}return true}\n"
"function fixWord(raw,mi,prevFixed,hints){\n"
" const u=(raw||'').toUpperCase();if(!u||u.length<2||mi===0||/\\d/.test(u))return u;\n"
" const dict=mi==3?EN_WORDS:(mi==2?VI_PLAIN:VI_WORDS);\n"
" const biMap=mi==3?EN_BI:(mi==2?VI_BI_P:VI_BI);\n"
" const pv=(prevFixed||'').toUpperCase(),biList=biMap[pv]||[];\n"
" if(biList.includes(u))return u;\n"
" const uKey=mi==1?toTelex(u):u;\n"
" for(const bw of biList){const bk=mi==1?toTelex(bw):bw;if(ed1(u,bw)||ed1(uKey,bk))return bw}\n"
" if(dict.has(u))return u;\n"
" const hSet=new Set(hints||[]),cands=new Map();\n"
" const addC=(w,sc)=>{if(!w||w==u||!dict.has(w))return;if(biList.includes(w))sc+=8;const old=cands.get(w);if(old===undefined||sc>old)cands.set(w,sc)};\n"
" const tryStr=(str,asTelex,baseSc)=>{\n"
"  for(let i=0;i<str.length;i++){\n"
"   const ch=str[i],nb=(ASL_NB[ch]||'')+[...hSet].filter(x=>x!=ch&&x.length==1).join('');\n"
"   for(let k=0;k<nb.length;k++){const r=nb[k],s2=str.slice(0,i)+r+str.slice(i+1);\n"
"    const w=asTelex?renderTelex(s2):s2;\n"
"    addC(w,baseSc-(k<6?k*0.15:1.2)+(hSet.has(r)?1.5:0))}}};\n"
" tryStr(u,false,10);\n"
" if(mi==1)tryStr(uKey,true,9.8);\n"
" if(u.length>=3){\n"
"  addC(u.slice(0,-1),9.4);\n"
"  if(mi==1&&uKey.length>=3)addC(renderTelex(uKey.slice(0,-1)),9.3);\n"
"  for(let i=0;i<u.length-1;i++)addC(u.slice(0,i)+u.slice(i+1),8.8);\n"
"  if(mi==1)for(let i=0;i<uKey.length-1;i++)addC(renderTelex(uKey.slice(0,i)+uKey.slice(i+1)),8.7)}\n"
" if(!cands.size&&mi!=3&&!viValid(u)){\n"
"  const reps=[];\n"
"  if(u[0]=='F')reps.push('B'+u.slice(1));\n"
"  const lc=u[u.length-1];if(lc=='Q')reps.push(u.slice(0,-1)+'P');else if(lc=='S')reps.push(u.slice(0,-1)+'T');else if(lc=='B')reps.push(u.slice(0,-1)+'F');\n"
"  for(const rp of reps){addC(rp,8.5);tryStr(rp,false,7.5);if(mi==1)tryStr(toTelex(rp),true,7.2)}}\n"
" if(cands.size){let best=u,bs=-1;for(const [w,sc] of cands)if(sc>bs){bs=sc;best=w}return best}\n"
" if(mi!=3&&u[0]=='F'&&viValid('B'+u.slice(1)))return 'B'+u.slice(1);\n"
" return u}\n"
"let ttsPrimed=false,ttsBusy=false;\n"
"function primeTts(){if(ttsPrimed||!('speechSynthesis' in window))return;ttsPrimed=true;try{speechSynthesis.getVoices()}catch(e){}}\n"
"document.addEventListener('pointerdown',primeTts,{once:true});document.addEventListener('keydown',primeTts,{once:true});\n"
"function stopSpeak(){ttsBusy=false;on_('btnSay',false);if('speechSynthesis' in window){try{speechSynthesis.cancel()}catch(e){}}}\n"
"function speakText(txt,isEn){\n"
" const clean=(txt||'').trim();if(!clean||!('speechSynthesis' in window))return;\n"
" try{speechSynthesis.cancel();const ut=new SpeechSynthesisUtterance(clean);\n"
"  const pref=isEn?'en':'vi';ut.lang=isEn?'en-US':'vi-VN';ut.rate=0.98;\n"
"  const vs=speechSynthesis.getVoices()||[],v=vs.find(x=>x.lang&&x.lang.toLowerCase().startsWith(pref));\n"
"  if(v)ut.voice=v;\n"
"  ut.onstart=()=>{ttsBusy=true;on_('btnSay',true)};\n"
"  ut.onend=ut.onerror=()=>{ttsBusy=false;on_('btnSay',false)};\n"
"  speechSynthesis.speak(ut)}catch(e){ttsBusy=false;on_('btnSay',false)}}\n"
"let wordHist=[],histBoot='',histSeeded=false,lastFix=null,curHints=new Set(),lastWordLen=0,prevMi=1,dispText='';\n"
"function renderFixBar(){\n"
" const bar=$('fixBar'),msg=$('fixMsg');if(!bar||!msg)return;\n"
" if(!lastFix){bar.hidden=true;return}\n"
" msg.textContent='';msg.append(document.createTextNode(L('fixedPre')+lastFix.raw+' → '));\n"
" const b=document.createElement('b');b.textContent=lastFix.fixed;msg.append(b);bar.hidden=false}\n"
"function isEnSpeech(s){return !!(s&&(s.mi==3||(s.mi==0&&s.lang=='en')))}\n"
"function syncCommitted(s){\n"
" const rawText=s.text||'',rawWord=s.word||'',boot=s.boot||'';\n"
" const effMi=lastWordLen>0?prevMi:s.mi;\n"
" if(rawWord){if(s.last&&s.last.length==1&&s.pct>=30)curHints.add(s.last.toUpperCase());\n"
"  if(s.l2&&s.l2.length==1)curHints.add(s.l2.toUpperCase());lastWordLen=rawWord.length;prevMi=s.mi}\n"
" const tokens=rawText.trim()?rawText.trim().split(/\\s+/):[],trailing=/\\s$/.test(rawText);\n"
" if(!histSeeded||boot!==histBoot){\n"
"  wordHist=[];lastFix=null;\n"
"  for(let i=0;i<tokens.length;i++){\n"
"   const rw=tokens[i],fin=trailing||i<tokens.length-1,pv=wordHist.length?wordHist[wordHist.length-1].fixed:'';\n"
"   const fw=(fin&&autoFix&&s.mi!==0)?fixWord(rw,s.mi,pv,null):rw;\n"
"   wordHist.push({raw:rw,fixed:fw});if(fin&&fw!==rw)lastFix={idx:i,raw:rw,fixed:fw}}\n"
"  histBoot=boot;histSeeded=true;renderFixBar();\n"
"  dispText=wordHist.map(x=>x.fixed).join(' ')+(trailing&&wordHist.length?' ':'');return []}\n"
" if(!tokens.length){if(wordHist.length)stopSpeak();wordHist=[];lastFix=null;renderFixBar();dispText='';if(!rawWord){curHints.clear();lastWordLen=0}return []}\n"
" let shift=0;\n"
" while(shift<wordHist.length&&!(wordHist[shift].raw===tokens[0]||(tokens.length==1&&!trailing&&wordHist[shift].raw.startsWith(tokens[0]))))shift++;\n"
" if(shift>0&&shift<wordHist.length){wordHist=wordHist.slice(shift);if(lastFix){lastFix.idx-=shift;if(lastFix.idx<0){lastFix=null;renderFixBar()}}}\n"
" let same=0;while(same<wordHist.length&&same<tokens.length&&wordHist[same].raw===tokens[same])same++;\n"
" const muteForEval=!$('testWrap').hidden&&!$('rateBody').hidden,spoken=[];\n"
" if(tokens.length<=wordHist.length&&same<tokens.length&&!trailing&&wordHist[same].raw.startsWith(tokens[same])){\n"
"  wordHist=wordHist.slice(0,same);wordHist.push({raw:tokens[same],fixed:tokens[same]});\n"
"  if(lastFix&&lastFix.idx>=same){lastFix=null;renderFixBar()}\n"
" }else{\n"
"  if(same<wordHist.length){wordHist=wordHist.slice(0,same);if(lastFix&&lastFix.idx>=same){lastFix=null;renderFixBar()}}\n"
"  for(let i=same;i<tokens.length;i++){\n"
"   const rw=tokens[i],finalized=trailing||i<tokens.length-1;\n"
"   const pv=wordHist.length?wordHist[wordHist.length-1].fixed:'';\n"
"   const fw=(finalized&&autoFix&&effMi!==0)?fixWord(rw,effMi,pv,curHints):rw;\n"
"   wordHist.push({raw:rw,fixed:fw});\n"
"   if(finalized){\n"
"    if(fw!==rw){lastFix={idx:wordHist.length-1,raw:rw,fixed:fw};renderFixBar()}\n"
"    if(webTts&&!muteForEval)spoken.push(fw);curHints.clear();lastWordLen=0}}}\n"
" if(!rawWord&&lastWordLen>0){curHints.clear();lastWordLen=0}\n"
" dispText=wordHist.map(x=>x.fixed).join(' ')+(trailing&&wordHist.length?' ':'');\n"
" return spoken}\n"
"$('btnUndoFix').onclick=()=>{if(!lastFix||!wordHist[lastFix.idx]||wordHist[lastFix.idx].raw!==lastFix.raw){lastFix=null;renderFixBar();return}\n"
" const orig=lastFix.raw;wordHist[lastFix.idx].fixed=orig;lastFix=null;renderFixBar();\n"
" const trailing=S&&/\\s$/.test(S.text||'');dispText=wordHist.map(x=>x.fixed).join(' ')+(trailing&&wordHist.length?' ':'');\n"
" set('t',dispText);if(webTts)speakText(orig,isEnSpeech(S))};\n"
"$('btnSay').onclick=()=>{if(ttsBusy){stopSpeak();return}const full=(dispText+(S&&S.word?S.word:'')).trim();if(full)speakText(full,isEnSpeech(S))};\n"
"globalThis._hsr={fixWord,toTelex,renderTelex,viValid};\n"
"let S=null,lost=false,evalState=()=>{};\n"
"function draw(){\n"
" if(lost||!S){set('s',L(lost?'lost':'conn'));$('st').className='state-txt '+(lost?'err':'')}\n"
" else{set('s',ST[S.st]?L('st_'+S.st):(S.st||'-'));$('st').className='state-txt '+(ST[S.st]||'')}\n"
" if(!S)return;const s=S;\n"
" const toSpeak=syncCommitted(s);syncDefer();\n"
" set('f',s.fps);on_('vfOn',!!s.vf);on_('vfOff',!s.vf);on_('hmOn',!!s.hm);on_('hmOff',!s.hm);\n"
" $('vw').hidden=s.vf==s.vf0&&s.hm==s.hm0;\n"
" for(let i=0;i<4;i++)on_('mo'+i,s.mi==i);\n"
" set('gv',L(s.lang=='en'?'en':'vi'));$('lg').hidden=s.mi!=0;\n"
" on_('lv',s.lang=='vi');on_('le',s.lang=='en');\n"
" set('t',dispText);set('w',s.word);$('ph').hidden=!!(dispText||s.word);\n"
" $('btnSay').disabled=!(dispText.trim()||(s.word||'').trim());\n"
" if(toSpeak.length)speakText(toSpeak.join(' '),isEnSpeech(s));\n"
" const g=CMD[s.last],x=g?g[0]:(s.last&&s.last!='NONE'?s.last:'–');\n"
" set('l',x);$('l').classList.toggle('cmd',!!g);$('l').classList.toggle('long',!g&&x.length>2);\n"
" set('lk',g?' · '+L(g[1]):'');set('p',s.last&&s.last!='NONE'?s.pct+'%':'');$('pb').style.width=(s.last&&s.last!='NONE'?s.pct:0)+'%';set('n',s.n);\n"
" const wl=$('wlink'),ws=$('wst'),wf=$('btnWifiForget');\n"
" if(s.wi==='ok'&&s.wip){ws.textContent=(UL=='vi'?'Đang kết nối: ':'Connected: ')+s.ws;wl.textContent='http://'+s.wip;wl.href='http://'+s.wip;wl.hidden=false;wf.hidden=false}\n"
" else if(s.wi==='conn'){ws.textContent=(UL=='vi'?'Đang nối vào ':'Connecting to ')+s.ws+'…';wl.hidden=true;wf.hidden=false}\n"
" else if(s.wi==='fail'){ws.textContent=(UL=='vi'?'Không nối được ':'Failed: ')+s.ws;wl.hidden=true;wf.hidden=false}\n"
" else{ws.textContent=UL=='vi'?'Chưa kết nối mạng ngoài (192.168.4.1)':'Not connected (AP 192.168.4.1)';wl.hidden=true;wf.hidden=true}}\n"
"async function u(){try{const r=await fetch('/state');S=await r.json();lost=false}catch(e){S=null;lost=true}\n"
" if(S&&S.cam!==undefined)setCam(!!S.cam);draw();evalState();setTimeout(u,300)}\n"
"let wNets=[],wScanning=false,wOpen='',wPoll=0,wScannedOnce=false;\n"
"function wMsg(m,err){const e=$('wmsg');e.textContent=m||'';e.className='wifi-msg'+(err?' err':'');e.hidden=!m}\n"
"function rssiLv(r){return r>=-62?3:r>=-75?2:1}\n"
"function rssiTxt(r){const v=rssiLv(r);return v==3?L('sigStrong'):v==2?L('sigMid'):L('sigWeak')}\n"
"async function wpost(body,okMsg){wMsg(UL=='vi'?'Đang gửi…':'Sending…',false);try{\n"
" const r=await fetch('/wifi',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});\n"
" const j=await r.json();wMsg(j.ok?okMsg:((UL=='vi'?'Lỗi: ':'Error: ')+(j.err||'không hợp lệ')),!j.ok);return !!j.ok\n"
"}catch(e){wMsg(UL=='vi'?'Không gửi được tới mạch.':'Cannot reach board.',true);return false}}\n"
"async function wconnect(s,p){if(!s){wMsg(UL=='vi'?'Chưa nhập tên Wi-Fi.':'Enter Wi-Fi name.',true);return}\n"
" if(p.length>0&&p.length<8){wMsg(UL=='vi'?'Mật khẩu Wi-Fi cần ít nhất 8 ký tự.':'Password needs 8-63 chars.',true);return}\n"
" wOpen='';renderWifiList();\n"
" await wpost('s='+encodeURIComponent(s)+'&p='+encodeURIComponent(p),(UL=='vi'?'Đã lưu ':'Saved ')+s+(UL=='vi'?'. Đang kết nối…':'. Connecting…'))}\n"
"function wsave(){const s=$('wssid').value.trim(),p=$('wpass').value;$('wpass').value='';$('manualBox').hidden=true;wconnect(s,p)}\n"
"function wclr(){$('wpass').value='';wpost('clear=1',UL=='vi'?'Đã quên mạng Wi-Fi.':'Wi-Fi forgotten.')}\n"
"function renderWifiList(){const box=$('wifiList');box.innerHTML='';\n"
" if(wScanning){const d=document.createElement('div');d.className='wifi-scan-msg';d.textContent=UL=='vi'?'Đang tìm Wi-Fi quanh đây…':'Scanning nearby 2.4 GHz Wi-Fi…';box.appendChild(d);return}\n"
" if(!wNets.length){const d=document.createElement('div');d.className='wifi-scan-msg';d.textContent=L('noNet');box.appendChild(d);return}\n"
" const cur=(S&&S.wi==='ok')?S.ws:'';\n"
" const list=[...wNets].sort((a,b)=>((b.s===cur)-(a.s===cur))||(b.r-a.r));\n"
" for(const n of list){\n"
"  const isC=cur&&n.s===cur,isO=wOpen===n.s;\n"
"  const it=document.createElement('div');it.className='wifi-item'+(isO?' open':'');\n"
"  const row=document.createElement('button');row.type='button';row.className='wifi-row';\n"
"  const lf=document.createElement('span'),nm=document.createElement('span'),sb=document.createElement('span');\n"
"  nm.className='wifi-name';nm.textContent=n.s;\n"
"  sb.className='wifi-sub'+(isC?' ok':'');\n"
"  sb.textContent=isC?(UL=='vi'?'Đang kết nối':'Connected'):(rssiTxt(n.r)+' · '+(n.a?L('secured'):L('openNet')));\n"
"  lf.append(nm,sb);\n"
"  const sg=document.createElement('span');sg.className='wifi-sig s'+rssiLv(n.r);sg.title=n.r+' dBm';\n"
"  for(let k=0;k<3;k++)sg.appendChild(document.createElement('i'));\n"
"  row.append(lf,sg);\n"
"  row.onclick=()=>{wOpen=isO?'':n.s;renderWifiList();if(!isO&&n.a&&!isC){const pw=box.querySelector('.wifi-pw');if(pw)pw.focus()}};\n"
"  it.appendChild(row);\n"
"  if(isO){\n"
"   const ex=document.createElement('div');ex.className='wifi-expand';\n"
"   if(isC){\n"
"    const ac=document.createElement('div');ac.className='wifi-actions';\n"
"    const bf=document.createElement('button');bf.type='button';bf.className='sm text-danger';bf.textContent=L('forget');\n"
"    bf.onclick=()=>{wOpen='';wclr()};ac.appendChild(bf);ex.appendChild(ac)\n"
"   }else{\n"
"    let pw=null;\n"
"    if(n.a){\n"
"     const pr=document.createElement('div');pr.className='wifi-pass-row';\n"
"     pw=document.createElement('input');pw.type='password';pw.className='wifi-pw';pw.maxLength=63;pw.placeholder=UL=='vi'?'Nhập mật khẩu':'Enter password';\n"
"     const sh=document.createElement('button');sh.type='button';sh.className='ghost sm';sh.textContent=L('show');\n"
"     sh.onclick=()=>{const v=pw.type=='password';pw.type=v?'text':'password';sh.textContent=v?L('hide'):L('show')};\n"
"     pr.append(pw,sh);ex.appendChild(pr)\n"
"    }\n"
"    const ac=document.createElement('div');ac.className='wifi-actions';\n"
"    const bc=document.createElement('button');bc.type='button';bc.className='primary sm';bc.textContent=L('connect');\n"
"    const goC=()=>{const v=pw?pw.value:'';if(pw)pw.value='';wconnect(n.s,v)};\n"
"    bc.onclick=goC;if(pw)pw.onkeydown=e=>{if(e.key=='Enter'){e.preventDefault();goC()}};\n"
"    const bk=document.createElement('button');bk.type='button';bk.className='ghost sm';bk.textContent=L('cancel');\n"
"    bk.onclick=()=>{wOpen='';renderWifiList()};ac.append(bc,bk);ex.appendChild(ac)\n"
"   }\n"
"   it.appendChild(ex)\n"
"  }\n"
"  box.appendChild(it)\n"
" }}\n"
"async function pollScan(left){try{const r=await fetch('/wifi_scan',{cache:'no-store'});if(!r.ok)throw 0;\n"
" const j=await r.json();wNets=Array.isArray(j.aps)?j.aps:[];wScanning=!!j.scanning;\n"
" $('btnScan').disabled=wScanning;$('btnScan').textContent=wScanning?L('scanning'):L('scan');renderWifiList();\n"
" if(wScanning&&left>0){clearTimeout(wPoll);wPoll=setTimeout(()=>pollScan(left-1),500)}\n"
"}catch(e){wScanning=false;$('btnScan').disabled=false;$('btnScan').textContent=L('scan');renderWifiList()}}\n"
"async function wscan(){if(wScanning)return;wScannedOnce=true;wScanning=true;wOpen='';wMsg('',false);\n"
" $('btnScan').disabled=true;$('btnScan').textContent=L('scanning');renderWifiList();\n"
" try{const r=await fetch('/wifi',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'scan=1'});\n"
"  const j=await r.json();if(!j.ok){wScanning=false;$('btnScan').disabled=false;$('btnScan').textContent=L('scan');\n"
"   wMsg(j.err==='busy_connecting'?(UL=='vi'?'Đang kết nối Wi-Fi, thử tìm lại sau vài giây.':'Connecting to Wi-Fi, retry shortly.'):(UL=='vi'?'Không tìm được Wi-Fi.':'Scan failed.'),true);await pollScan(0);return}\n"
"  clearTimeout(wPoll);wPoll=setTimeout(()=>pollScan(10),500)\n"
" }catch(e){wScanning=false;$('btnScan').disabled=false;$('btnScan').textContent=L('scan');wMsg(UL=='vi'?'Không gọi được mạch.':'Cannot reach board.',true);renderWifiList()}}\n"
"function setCfgTab(t){\n"
" on_('tabDisp',t=='disp');on_('tabWifi',t=='wifi');on_('tabCam',t=='cam');\n"
" $('paneDisp').hidden=t!='disp';$('paneWifi').hidden=t!='wifi';$('paneCam').hidden=t!='cam';\n"
" if(t=='wifi'){renderWifiList();if(!wScannedOnce&&(!S||S.wi!=='conn'))wscan();else pollScan(0)}}\n"
"$('tabDisp').onclick=()=>setCfgTab('disp');$('tabWifi').onclick=()=>setCfgTab('wifi');$('tabCam').onclick=()=>setCfgTab('cam');\n"
"$('btnScan').onclick=wscan;$('btnWifiForget').onclick=wclr;\n"
"$('btnManualToggle').onclick=()=>{$('manualBox').hidden=!$('manualBox').hidden;if(!$('manualBox').hidden)$('wssid').focus()};\n"
"$('btnManualCancel').onclick=()=>{$('manualBox').hidden=true};\n"
"$('btnManualConn').onclick=wsave;\n"
"let on=true;const im=$('cam'),cx=$('inp').getContext('2d');\n"
"const SRC=location.protocol+'//'+location.hostname+':81/stream';\n"
"function go(){im.src=SRC+'?t='+Date.now()}\n"
"function camText(){set('cb',L(on?'camOff':'camOn'));set('off',L(on?'camWait':'camIsOff'))}\n"
"im.onerror=()=>{if(on)setTimeout(go,1000)};\n"
"function setCam(v){if(v==on)return;on=v;camText();if(on)go();else im.src='data:,'}\n"
"$('cb').onclick=()=>{const v=!on;if(S&&S.cam!==undefined)c(v?'cam_on':'cam_off');setCam(v)};\n"
"const mdl=$('mdl'),cfgM=$('cfgModal'),bx=$('big').getContext('2d');let sBusy=false,sOk=0,sT0=0,back=null;\n"
"async function snap(){if(mdl.hidden||sBusy)return;sBusy=true;\n"
" try{const r=await fetch('/snap_model?t='+Date.now(),{cache:'no-store'});if(!r.ok)throw 0;\n"
"  const bm=await createImageBitmap(await r.blob()),w=bm.width,h=bm.height,q=Math.min(w,h);\n"
"  bx.drawImage(bm,(w-q)/2,(h-q)/2,q,q,0,0,96,96);bm.close();\n"
"  sOk++;const dt=Math.max(0.1,(performance.now()-sT0)/1000);set('mf',w+'×'+h+' · '+L('refresh')+' '+(sOk/dt).toFixed(1)+' fps')}\n"
" catch(e){set('mf',L('noSnap'))}sBusy=false}\n"
"function openM(){closeCfg();mdl.hidden=false;sOk=0;sT0=performance.now();set('mf','\\u00a0');back=document.activeElement;$('mx').focus();snap()}\n"
"function closeM(){if(mdl.hidden)return;mdl.hidden=true;if(back)back.focus()}\n"
"$('zb').onclick=openM;$('inp').onclick=openM;$('btnOpenSnap').onclick=openM;$('mx').onclick=closeM;\n"
"mdl.onclick=e=>{if(e.target==mdl)closeM()};\n"
"function openCfg(){cfgM.hidden=false}\n"
"function closeCfg(){cfgM.hidden=true}\n"
"$('btnCfg').onclick=openCfg;$('btnCfgClose').onclick=closeCfg;\n"
"cfgM.onclick=e=>{if(e.target==cfgM)closeCfg()};\n"
"setInterval(snap,250);\n"
"setInterval(()=>{const w=im.naturalWidth,h=im.naturalHeight;$('off').hidden=!!(on&&w);if(!on||!w)return;\n"
" const q=Math.min(w,h),b=$('box').style;\n"
" b.left=(w-q)/2/w*100+'%';b.width=q/w*100+'%';b.top=(h-q)/2/h*100+'%';b.height=q/h*100+'%';\n"
" if(stripOn){try{cx.drawImage(im,(w-q)/2,(h-q)/2,q,q,0,0,96,96)}catch(e){}}},150);\n"
"if(QP.get('test')=='1')setTestOpen(true);\n"
"applyLang();u();go();\n"
"</script><script src=\"/eval.js\"></script></body></html>";

static esp_err_t logo_handler(httpd_req_t *req) {
  const size_t len = (size_t)(logo_ce_png_end - logo_ce_png_start);
  esp_err_t err = httpd_resp_set_type(req, "image/png");
  if (err == ESP_OK) err = httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
  if (err == ESP_OK) err = httpd_resp_send(req, (const char *)logo_ce_png_start, (ssize_t)len);
  return err;
}

static esp_err_t snap_model_handler(httpd_req_t *req) {
  enum { W = 96, H = 96, HDR = 14 + 40 + 256 * 4, IMG = W * H, TOTAL = HDR + IMG };
  uint8_t *bmp = heap_caps_malloc(TOTAL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (bmp == NULL) {
    httpd_resp_send_500(req);
    return ESP_OK;
  }
  if (!image_provider_copy_last_gray(bmp + HDR, IMG, NULL)) {
    heap_caps_free(bmp);
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "no model frame yet");
  }
  // Flip 96x96 rows in-place to BMP bottom-up order (row width 96 is already 4-byte aligned)
  uint8_t row_tmp[W];
  uint8_t *px = bmp + HDR;
  for (int y = 0; y < H / 2; y++) {
    uint8_t *top = px + (size_t)y * W;
    uint8_t *bot = px + (size_t)(H - 1 - y) * W;
    memcpy(row_tmp, top, W);
    memcpy(top, bot, W);
    memcpy(bot, row_tmp, W);
  }
  memset(bmp, 0, HDR);
  // BITMAPFILEHEADER (14 bytes)
  bmp[0] = 'B'; bmp[1] = 'M';
  bmp[2] = (uint8_t)(TOTAL & 0xFF); bmp[3] = (uint8_t)((TOTAL >> 8) & 0xFF);
  bmp[4] = (uint8_t)((TOTAL >> 16) & 0xFF); bmp[5] = (uint8_t)((TOTAL >> 24) & 0xFF);
  bmp[10] = (uint8_t)(HDR & 0xFF); bmp[11] = (uint8_t)((HDR >> 8) & 0xFF);
  // BITMAPINFOHEADER (40 bytes)
  bmp[14] = 40;
  bmp[18] = W;
  bmp[22] = H;
  bmp[26] = 1;   // planes
  bmp[28] = 8;   // 8 bpp grayscale
  bmp[34] = (uint8_t)(IMG & 0xFF); bmp[35] = (uint8_t)((IMG >> 8) & 0xFF);
  bmp[46] = 0; bmp[47] = 1;  // biClrUsed = 256
  bmp[50] = 0; bmp[51] = 1;  // biClrImportant = 256
  // 256-entry grayscale BGRA palette (1024 bytes)
  for (int i = 0; i < 256; i++) {
    uint8_t *e = bmp + 54 + i * 4;
    e[0] = (uint8_t)i; e[1] = (uint8_t)i; e[2] = (uint8_t)i; e[3] = 0;
  }
  esp_err_t err = httpd_resp_set_type(req, "image/bmp");
  if (err == ESP_OK) err = httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  if (err == ESP_OK) err = httpd_resp_send(req, (const char *)bmp, TOTAL);
  heap_caps_free(bmp);
  return err;
}

static bool on_web_cmd(const char *cmd, void *ctx) {
  (void)ctx;
  if (strcmp(cmd, "cam_on") == 0 || strcmp(cmd, "cam_off") == 0) {
    s_web_cam = (cmd[5] == 'n');  // "cam_o[n]" or "cam_o[f]f"
    return true;
  }
  static const struct { const char *name; io_cmd_t cmd; } MAP[] = {
      {"space", IO_CMD_SPACE}, {"del", IO_CMD_DELETE}, {"ok", IO_CMD_CONFIRM},
      {"clear", IO_CMD_CLEAR}, {"vi", IO_CMD_LANG_VI},  {"en", IO_CMD_LANG_EN},
      {"m_num", IO_CMD_MODE_NUM}, {"m_telex", IO_CMD_MODE_VI_TELEX}, {"m_vi", IO_CMD_MODE_VI},
      {"m_en", IO_CMD_MODE_EN}, {"vflip_on", IO_CMD_VFLIP_ON}, {"vflip_off", IO_CMD_VFLIP_OFF},
      {"hmirror_on", IO_CMD_HMIRROR_ON}, {"hmirror_off", IO_CMD_HMIRROR_OFF},
  };
  for (size_t i = 0; i < sizeof(MAP) / sizeof(MAP[0]); i++) {
    if (strcmp(cmd, MAP[i].name) == 0) {
      uint8_t c = (uint8_t)MAP[i].cmd;
      if (xQueueSend(s_cmd_q, &c, 0) == pdTRUE) return true;
      ESP_LOGW(TAG, "command queue full, dropping '%s'", cmd);
      return false;
    }
  }
  return false;
}

io_cmd_t app_io_get_cmd(void) {
  uint8_t c;
  if (s_cmd_q && xQueueReceive(s_cmd_q, &c, 0) == pdTRUE) return (io_cmd_t)c;
  return IO_CMD_NONE;
}

static int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static bool form_decode_field(const char *src, size_t len, char *dst, size_t cap) {
  if (!dst || cap == 0) return false;
  size_t out = 0;
  for (size_t i = 0; i < len; i++) {
    char ch = src[i];
    if (ch == '+') {
      ch = ' ';
    } else if (ch == '%') {
      if (i + 2 >= len) return false;
      int hi = hex_val(src[i + 1]), lo = hex_val(src[i + 2]);
      if (hi < 0 || lo < 0) return false;
      int v = (hi << 4) | lo;
      if (v == 0) return false;  // reject embedded NUL
      ch = (char)v;
      i += 2;
    }
    if (out + 1 >= cap) return false;
    dst[out++] = ch;
  }
  dst[out] = '\0';
  return true;
}

static esp_err_t wifi_json_resp(httpd_req_t *req, const char *status, const char *body) {
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "application/json; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t wifi_handler(httpd_req_t *req) {
  if (!web_ui_check_same_origin(req)) return ESP_OK;
  if (req->content_len == 0 || req->content_len > 320) {
    (void)wifi_json_resp(req, "400 Bad Request", "{\"ok\":false,\"err\":\"body size\"}");
    return ESP_FAIL;  // close socket so unread body cannot desync keep-alive
  }
  char body[321];
  size_t got = 0;
  int timeouts = 0;
  while (got < req->content_len) {
    int r = httpd_req_recv(req, body + got, req->content_len - got);
    if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 3) continue;
    if (r <= 0) {
      memset(body, 0, sizeof body);
      return ESP_FAIL;
    }
    got += (size_t)r;
  }
  body[got] = '\0';

  bool do_clear = false;
  bool do_scan = false;
  bool has_s = false;
  char ssid[33] = "";
  char pass[64] = "";
  bool parse_ok = true;

  const char *p = body;
  while (*p && parse_ok) {
    const char *amp = strchr(p, '&');
    size_t seg = amp ? (size_t)(amp - p) : strlen(p);
    const char *eq = memchr(p, '=', seg);
    if (eq) {
      size_t klen = (size_t)(eq - p);
      const char *val = eq + 1;
      size_t vlen = seg - klen - 1;
      if (klen == 5 && memcmp(p, "clear", 5) == 0 && vlen == 1 && val[0] == '1') {
        do_clear = true;
      } else if (klen == 4 && memcmp(p, "scan", 4) == 0 && vlen == 1 && val[0] == '1') {
        do_scan = true;
      } else if (klen == 1 && p[0] == 's') {
        has_s = true;
        parse_ok = form_decode_field(val, vlen, ssid, sizeof ssid);
      } else if (klen == 1 && p[0] == 'p') {
        parse_ok = form_decode_field(val, vlen, pass, sizeof pass);
      }
    }
    p = amp ? amp + 1 : p + seg;
  }
  memset(body, 0, sizeof body);

  esp_err_t ret = ESP_OK;
  if (!parse_ok) {
    ret = wifi_json_resp(req, "400 Bad Request", "{\"ok\":false,\"err\":\"invalid encoding or length\"}");
  } else if (do_scan) {
    esp_err_t err = wifi_link_scan_start();
    if (err == ESP_OK) {
      ret = wifi_json_resp(req, "200 OK", "{\"ok\":true}");
    } else if (err == ESP_ERR_INVALID_STATE) {
      ret = wifi_json_resp(req, "409 Conflict", "{\"ok\":false,\"err\":\"busy_connecting\"}");
    } else {
      ret = wifi_json_resp(req, "500 Internal Server Error", "{\"ok\":false,\"err\":\"scan_failed\"}");
    }
  } else if (do_clear) {
    esp_err_t err = wifi_link_clear_sta();
    ret = (err == ESP_OK)
        ? wifi_json_resp(req, "200 OK", "{\"ok\":true}")
        : wifi_json_resp(req, "500 Internal Server Error", "{\"ok\":false,\"err\":\"clear failed\"}");
  } else if (!has_s || ssid[0] == '\0') {
    ret = wifi_json_resp(req, "400 Bad Request", "{\"ok\":false,\"err\":\"missing ssid\"}");
  } else {
    esp_err_t err = wifi_link_set_sta(ssid, pass);
    ret = (err == ESP_OK)
        ? wifi_json_resp(req, "200 OK", "{\"ok\":true}")
        : wifi_json_resp(req, "400 Bad Request", "{\"ok\":false,\"err\":\"invalid ssid or password\"}");
  }
  memset(pass, 0, sizeof pass);
  return ret;
}

static esp_err_t wifi_scan_handler(httpd_req_t *req) {
  wifi_link_scan_result_t sr;
  wifi_link_scan_get(&sr);

  const size_t cap = 1536;
  char *buf = calloc(1, cap);
  if (buf == NULL) {
    return httpd_resp_send_500(req);
  }
  size_t off = (size_t)snprintf(buf, cap, "{\"scanning\":%s,\"aps\":[", sr.scanning ? "true" : "false");
  for (size_t i = 0; i < sr.count && off + 96 < cap; i++) {
    char s_json[72];
    web_ui_json_str(s_json, sizeof s_json, sr.aps[i].ssid);
    int w = snprintf(buf + off, cap - off, "%s{\"s\":%s,\"r\":%d,\"a\":%d}",
                     i ? "," : "", s_json, (int)sr.aps[i].rssi, sr.aps[i].auth ? 1 : 0);
    if (w < 0 || (size_t)w >= cap - off) break;
    off += (size_t)w;
  }
  if (off + 3 <= cap) {
    memcpy(buf + off, "]}", 3);
  }
  esp_err_t err = wifi_json_resp(req, "200 OK", buf);
  free(buf);
  return err;
}

void app_io_publish(const io_view_t *v) {
  static char t[820], w[210], buf[1400];  // only the application task publishes
  char m[40], l[32], s[24], g[8], ws[72], wip[24];
  if (!web_ui_running()) return;
  wifi_link_sta_info_t sta;
  wifi_link_get_sta(&sta);
  web_ui_json_str(s, sizeof(s), v->status);
  web_ui_json_str(t, sizeof(t), v->text);
  web_ui_json_str(w, sizeof(w), v->word);
  web_ui_json_str(m, sizeof(m), v->mode);
  web_ui_json_str(g, sizeof(g), v->lang);
  web_ui_json_str(l, sizeof(l), v->last);
  web_ui_json_str(ws, sizeof(ws), sta.ssid);
  web_ui_json_str(wip, sizeof(wip), sta.ip);
  int len = snprintf(buf, sizeof(buf),
                     "{\"st\":%s,\"text\":%s,\"word\":%s,\"mode\":%s,\"mi\":%d,\"lang\":%s,\"last\":%s,\"pct\":%d,"
                     "\"n\":%u,\"fps\":%.1f,\"vf\":%d,\"vf0\":%d,\"hm\":%d,\"hm0\":%d,\"cam\":%d,"
                     "\"sq\":%" PRIu64 ",\"gen\":%" PRIu64 ",\"boot\":\"%08x\",\"wi\":\"%s\",\"ws\":%s,\"wip\":%s}",
                     s, t, w, m, v->mode_id, g, l, v->last_pct, v->accepted, (double)v->cam_fps,
                     (int)app_camera_get_vflip(), APP_CAMERA_VFLIP, (int)app_camera_get_hmirror(), APP_CAMERA_HMIRROR,
                     s_web_cam, v->seq, v->gen, (unsigned)eval_log_boot_id(),
                     wifi_link_sta_state_str(sta.state), ws, wip);
  if (len < 0 || (size_t)len >= sizeof(buf)) {
    ESP_LOGW(TAG, "web state truncated (len=%d)", len);
    return;
  }
  esp_err_t err = web_ui_set_state(buf);
  // A busy /state read may skip a normal frame. Retry invalidation so the old sequence cannot persist.
  while (v->seq == 0 && err == ESP_ERR_TIMEOUT) {
    vTaskDelay(1);
    err = web_ui_set_state(buf);
  }
}

/* ================= Display ================= */
// The TFT shows the same camera frames as the web stream. It is optional: a failure is a warning.
static void lcd_init(void) {
#if APP_LCD_ENABLE
  lcd_view_config_t lc = LCD_VIEW_DEFAULT_CONFIG(image_provider_get_jpeg);
  lc.panel.pin_sck = APP_LCD_SCK;
  lc.panel.pin_mosi = APP_LCD_SDA;
  lc.panel.pin_cs = APP_LCD_CS;
  lc.panel.pin_dc = APP_LCD_A0;
  lc.panel.pin_rst = APP_LCD_RST;
  lc.panel.pin_bl = APP_LCD_LED;
  lc.panel.pclk_hz = APP_LCD_PCLK_HZ;
  lc.panel.rotation = APP_LCD_ROTATION;
  lc.show_fps = APP_LCD_SHOW_FPS;
  lc.show_roi = APP_LCD_SHOW_ROI;
  lc.max_fps = APP_LCD_MAX_FPS;
  esp_err_t err = lcd_view_start(&lc);
  if (err == ESP_OK) {
    selftest_report("display", ST_PASS, "ST7735 on SPI (SCK=%d SDA=%d CS=%d A0=%d)%s%s", APP_LCD_SCK,
                    APP_LCD_SDA, APP_LCD_CS, APP_LCD_A0, APP_LCD_SHOW_FPS ? ", fps shown" : "",
                    APP_LCD_SHOW_ROI ? ", model box" : "");
  } else {
    selftest_report("display", ST_WARN, "%s: no camera view on the display", esp_err_to_name(err));
  }
#endif
}

/* ================= Init ================= */
esp_err_t app_io_init(void) {
  esp_err_t first_err = ESP_OK;
  esp_err_t err;
#define KEEP_FIRST(e) do { if ((e) != ESP_OK && first_err == ESP_OK) first_err = (e); } while (0)

  s_cmd_q = xQueueCreate(8, sizeof(uint8_t));
  if (s_cmd_q == NULL) return ESP_ERR_NO_MEM;

  KEEP_FIRST(button_init());
  lcd_init();  // shows "no cam" until the camera starts

  if (audio_player_ready()) {
    (void)clips_init();  // not an error: without clips the firmware beeps
  } else {
    selftest_report("sd card", ST_WARN, "skipped: no speaker");
  }

  wifi_link_config_t wc = WIFI_LINK_DEFAULT_CONFIG(APP_AP_SSID, APP_AP_PASS);
  wc.ip = APP_AP_IP;
  wc.channel = APP_AP_CHANNEL;
  wc.max_clients = APP_AP_MAX_CLIENTS;
  wc.tx_power = APP_WIFI_TXPWR;
  wc.on_event = on_wifi_event;
  err = wifi_link_start(&wc);
  if (err == ESP_OK) {
    selftest_report("wifi", ST_PASS, "access point '%s', channel %d", APP_AP_SSID, APP_AP_CHANNEL);
  } else {
    selftest_report("wifi", ST_FAIL, "%s: no web page", esp_err_to_name(err));
    KEEP_FIRST(err);
  }

  if (err == ESP_OK) {
    web_ui_config_t uc = WEB_UI_DEFAULT_CONFIG(PAGE);
    uc.state_max = 1400;
    uc.on_cmd = on_web_cmd;
    err = web_ui_start(&uc);
    if (err == ESP_OK) {
      const httpd_uri_t logo_uri = {.uri = "/logo.png", .method = HTTP_GET, .handler = logo_handler};
      esp_err_t logo_err = web_ui_add_handler(&logo_uri);
      if (logo_err != ESP_OK) {
        ESP_LOGW(TAG, "failed to register /logo.png (%s)", esp_err_to_name(logo_err));
      }
      const httpd_uri_t snap_uri = {.uri = "/snap_model", .method = HTTP_GET, .handler = snap_model_handler};
      esp_err_t snap_err = web_ui_add_handler(&snap_uri);
      if (snap_err != ESP_OK) {
        ESP_LOGW(TAG, "failed to register /snap_model (%s): continuing without model snapshot",
                 esp_err_to_name(snap_err));
      }
      const httpd_uri_t wifi_uri = {.uri = "/wifi", .method = HTTP_POST, .handler = wifi_handler};
      esp_err_t wifi_err = web_ui_add_handler(&wifi_uri);
      if (wifi_err != ESP_OK) {
        ESP_LOGW(TAG, "failed to register /wifi (%s): STA web setup unavailable", esp_err_to_name(wifi_err));
      }
      const httpd_uri_t wifi_scan_uri = {.uri = "/wifi_scan", .method = HTTP_GET, .handler = wifi_scan_handler};
      esp_err_t scan_err = web_ui_add_handler(&wifi_scan_uri);
      if (scan_err != ESP_OK) {
        ESP_LOGW(TAG, "failed to register /wifi_scan (%s): Wi-Fi auto-scan unavailable", esp_err_to_name(scan_err));
      }
      const esp_err_t eval_err = eval_log_register_web();
      if (eval_err != ESP_OK) ESP_LOGW(TAG, "rating endpoints: %s", esp_err_to_name(eval_err));
      // Video viewers run on core 0 below the audio task, so speech is never starved
      web_ui_stream_config_t sc = WEB_UI_STREAM_DEFAULT_CONFIG(image_provider_get_jpeg);
      sc.port = APP_VIDEO_PORT;
      err = web_ui_stream_start(&sc);
    }
    if (err == ESP_OK) selftest_report("web", ST_PASS, "http://%s, video on port %d", APP_AP_IP, APP_VIDEO_PORT);
    else selftest_report("web", ST_FAIL, "%s", esp_err_to_name(err));
    KEEP_FIRST(err);
  } else {
    selftest_report("web", ST_FAIL, "skipped: no WiFi");
  }
#undef KEEP_FIRST
  return first_err;
}
