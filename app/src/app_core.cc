/* Application core: runs the hand sign model on camera frames and turns the predictions
 * into text.
 *
 * The model is a MobileNetV1 from model_data.h on the 96x96 center crop of the camera frame, grayscale or,
 * when model_data.h sets MODEL_CHANNELS 3, RGB (same crop and bins, see image_provider_get_frame). Four input modes (digits,
 * Vietnamese Telex, Vietnamese letters, English letters) are chosen on the web page or cycled with
 * the BOOT button. Letters and digits never mix: the mode removes the other kind from the model
 * output, merging 1-to-1 pairs (D/1, W/6, O/0, F/9) by mode, merging V and U into 2 in number
 * mode, and distributing 2 proportionally across {V, U, R, K} (fallback V) in letter modes.
 * Predictions are debounced, every
 * accepted sign is spoken on a MAX98357A speaker from the clips on the microSD card (a beep when
 * the clip is missing), and the text is shown on a web page (see app_io.c).
 *
 * Startup: boot beep -> self-test of every module (audio, button, SD card, WiFi, web, model,
 * camera) -> summary table -> READY ("sẵn sàng"). READY needs the model and a first camera frame;
 * a missing camera is retried every few seconds, a model failure stops the system (FAULT).
 * Once READY, recognition runs continuously.
 *
 * Adapted from the esp-tflite-micro examples (Apache-2.0).
 */
#include "app_core.h"

#include <atomic>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_camera_esp.h"
#include "app_io.h"
#include "app_selftest.h"
#include "app_text.h"
#include "audio_player.h"
#include "audio_tracks.h"
#include "eval_log.h"
#include "image_provider.h"
#include "model_data.h"
#include "sign_filter.h"
#ifndef MODEL_CHANNELS
#define MODEL_CHANNELS 1  // headers from older notebooks (v7 and before) are grayscale
#endif
static_assert(MODEL_CHANNELS == 1 || MODEL_CHANNELS == 3, "MODEL_CHANNELS must be 1 (gray) or 3 (RGB)");
static_assert(MODEL_NUM_CLASSES <= SF_MAX_CLASSES, "model exceeds sign_filter capacity");
static_assert((int)TEXT_MODE_NUM == SF_MODE_NUM &&
              (int)TEXT_MODE_VI_TELEX == SF_MODE_VI_TELEX &&
              (int)TEXT_MODE_VI == SF_MODE_VI &&
              (int)TEXT_MODE_EN == SF_MODE_EN &&
              (int)TEXT_MODE_COUNT == SF_MODE_COUNT,
              "text_mode_t enum out of sync with sf_mode_map_t");
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/schema/schema_generated.h"
#if CONFIG_IDF_TARGET_ESP32S3 && CONFIG_NN_OPTIMIZED
extern "C" {
#include "esp_nn_esp32s3.h"
}
#endif

#ifndef APP_LOG_EVERY_FRAME
#define APP_LOG_EVERY_FRAME 0
#endif

// Opt-in internal-RAM preferred scratch for ESP-NN conv/depthwise layers (0 = disabled until
// on-device soak confirms steady-state internal + DMA headroom; model panel convs need 19520/22592 B).
#ifndef APP_NN_PREFERRED_SCRATCH_BYTES
#define APP_NN_PREFERRED_SCRATCH_BYTES 0
#endif

namespace {

const char *const TAG = "app_core";

constexpr size_t TENSOR_ARENA_BYTES = 600 * 1024;  // allocated in PSRAM
constexpr size_t WORD_BUF_BYTES = 100;
constexpr int MAX_OPS = 20;

constexpr int64_t STATUS_PERIOD_US = 15 * 1000 * 1000;  // link and heap status interval
constexpr int64_t IDLE_YIELD_PERIOD_US = 500 * 1000;    // Core 1 idle yield deadline (500 ms << 5 s TWDT)
constexpr TickType_t IDLE_YIELD_TICKS = 2;              // real sleep (>= 10..20 ms @ 100 Hz) so IDLE1 runs
constexpr uint32_t FRAME_LOG_STRIDE = 5;                // sample verbose frame: line when !APP_LOG_EVERY_FRAME
constexpr int MAX_CMDS_PER_LOOP = 8;                    // bound command drain per loop to protect Core 1 idle
#if CONFIG_IDF_TARGET_ESP32S3 && CONFIG_NN_OPTIMIZED && (APP_NN_PREFERRED_SCRATCH_BYTES > 0)
constexpr size_t INTERNAL_RAM_FLOOR_BYTES = 70 * 1024;  // preserve steady-state internal 8-bit RAM headroom
constexpr size_t INTERNAL_DMA_BLOCK_FLOOR_BYTES = 32 * 1024;  // preserve largest internal DMA block headroom
#endif
constexpr TickType_t RETRY_DELAY_TICKS = pdMS_TO_TICKS(100);
constexpr int64_t CAMERA_RETRY_US = 3 * 1000 * 1000;     // camera re-check interval while not ready
constexpr int CAMERA_CHECK_FRAMES = 5;                   // capture attempts per camera check

enum sys_state_t {
  SYS_BOOT,         // self-test running
  SYS_WAIT_CAMERA,  // everything else is fine, the camera gives no frame yet: retried
  SYS_READY,        // recognition running
  SYS_FAULT,        // the model cannot run: recognition disabled
};
sys_state_t s_state = SYS_BOOT;
int64_t s_next_camera_check = 0;

const tflite::Model *s_model = nullptr;
tflite::MicroInterpreter *s_interp = nullptr;
TfLiteTensor *s_input = nullptr;
TfLiteTensor *s_output = nullptr;
uint8_t *s_arena = nullptr;
uint8_t *s_gray = nullptr;  // grayscale frame, MODEL_IMG x MODEL_IMG (web preview, rating log, gray models)
uint8_t *s_rgb = nullptr;   // RGB frame, MODEL_IMG x MODEL_IMG x 3 (color models only)
int8_t s_qlut[256];         // pixel -> int8 quantization lookup table
constexpr size_t MODEL_INPUT_BYTES = (size_t)MODEL_IMG * MODEL_IMG * MODEL_CHANNELS;
#if CONFIG_IDF_TARGET_ESP32S3 && CONFIG_NN_OPTIMIZED && (APP_NN_PREFERRED_SCRATCH_BYTES > 0)
void *s_nn_scratch = nullptr;
size_t s_nn_scratch_bytes = 0;
#endif
int64_t s_last_idle_yield_us = 0;
uint32_t s_frame_log_count = 0;

sign_filter_t s_filt;
float s_last_mass = 1.0f;
std::atomic<bool> s_input_changed{false};
uint64_t s_input_gen = 0;  // advanced by the application task on each input reset
int s_skip_frames = 0;  // frames to discard after a camera orientation change (flushes 2-deep FB pipeline)

// Indices of the special classes (looked up by label, -1 if the model lacks them)
int s_idx_none = -1, s_idx_ok = -1, s_idx_del = -1, s_idx_space = -1;
sf_mode_map_t s_mode_map;
float s_prob[MODEL_NUM_CLASSES];

unsigned s_accepted = 0;
bool s_num_voice_en = false;  // number mode only: digits spoken in English (web VIE / ENG buttons)
int64_t s_last_status = 0;
uint32_t s_invoke_failures = 0;

// True for the first occurrence and then every 50th, to keep repeating errors from flooding the log
bool should_log(uint32_t occurrence) { return occurrence == 1 || occurrence % 50 == 0; }

const char *mode_tag(text_mode_t m) {
  switch (m) {
    case TEXT_MODE_NUM: return "NUM";
    case TEXT_MODE_VI_TELEX: return "TELEX";
    case TEXT_MODE_VI: return "VI";
    case TEXT_MODE_EN: return "EN";
    default: return "?";
  }
}

// Speech language: English mode speaks English, the Vietnamese modes Vietnamese, the number mode
// the language chosen with the web VIE / ENG buttons
bool voice_en() {
  switch (text_get_mode()) {
    case TEXT_MODE_EN: return true;
    case TEXT_MODE_NUM: return s_num_voice_en;
    default: return false;
  }
}

int find_label(const char *name) {
  for (int c = 0; c < MODEL_NUM_CLASSES; c++)
    if (!strcmp(MODEL_LABELS[c], name)) return c;
  return -1;
}

void build_tables() {
  static const char *const PAIR_NAMES[SF_NUM_1TO1_PAIRS][2] = {
      {"D", "1"}, {"W", "6"}, {"O", "0"}, {"F", "9"}
  };
  static const char *const TWO_NAMES[SF_TWO_FINGER_N] = {"V", "U", "R", "K"};

  s_idx_none = find_label("NONE");
  s_idx_ok = find_label("XAC_NHAN");
  s_idx_del = find_label("XOA");
  s_idx_space = find_label("KHOANG_TRANG");
  if (s_idx_none < 0) ESP_LOGW(TAG, "label NONE not found in model: idle frames cannot be told apart from signs");
  if (s_idx_ok < 0) ESP_LOGW(TAG, "label XAC_NHAN not found in model: confirm sign disabled");
  if (s_idx_del < 0) ESP_LOGW(TAG, "label XOA not found in model: delete sign disabled");
  if (s_idx_space < 0) ESP_LOGW(TAG, "label KHOANG_TRANG not found in model: space sign disabled");

  uint64_t cmd_mask = 0;
  if (s_idx_ok >= 0 && s_idx_ok < 64) cmd_mask |= (1ULL << (unsigned)s_idx_ok);
  if (s_idx_space >= 0 && s_idx_space < 64) cmd_mask |= (1ULL << (unsigned)s_idx_space);
  if (s_idx_del >= 0 && s_idx_del < 64) cmd_mask |= (1ULL << (unsigned)s_idx_del);

  if (!sf_mode_map_init(&s_mode_map, MODEL_LABELS, MODEL_NUM_CLASSES, cmd_mask)) {
    ESP_LOGE(TAG, "sf_mode_map_init failed for %d classes", MODEL_NUM_CLASSES);
  } else {
    for (int i = 0; i < SF_NUM_1TO1_PAIRS; i++) {
      for (int j = 0; j < 2; j++) {
        if (s_mode_map.pair_idx[i][j] < 0) {
          ESP_LOGW(TAG, "label %s not found in model: pair %s/%s is not merged by mode",
                   PAIR_NAMES[i][j], PAIR_NAMES[i][0], PAIR_NAMES[i][1]);
        }
      }
    }
    if (s_mode_map.idx_2 < 0) {
      ESP_LOGW(TAG, "label 2 not found in model: 2-finger mode routing disabled");
    }
    for (int k = 0; k < SF_TWO_FINGER_N; k++) {
      if (s_mode_map.two_let[k] < 0) {
        ESP_LOGW(TAG, "label %s not found in model: 2-finger routing skips %s", TWO_NAMES[k], TWO_NAMES[k]);
      }
    }
  }

  sign_filter_cfg_t fcfg;
  sign_filter_default_cfg(&fcfg);
  if (!sign_filter_init(&s_filt, &fcfg, MODEL_NUM_CLASSES, s_idx_none, cmd_mask)) {
    ESP_LOGE(TAG, "sign_filter_init failed for %d classes", MODEL_NUM_CLASSES);
  }
  ESP_LOGI(TAG, "label tables built: none=%d confirm=%d delete=%d space=%d",
           s_idx_none, s_idx_ok, s_idx_del, s_idx_space);
}

// Merge look-alike letter/digit probabilities for active mode, zero disallowed classes, and
// gate-renormalize while keeping raw command probabilities un-inflated.
void apply_mode(text_mode_t m) {
  s_last_mass = sf_mode_apply(&s_mode_map, (int)m, s_prob);
}

// Clip for an accepted sign that was typed: what the key did in Telex (W -> "ư", S -> "dấu sắc",
// AA -> "ớ"...), otherwise the character itself (W in the other modes -> "vê kép" / "double-u").
audio_track_t track_for_key(char k, text_fx_t fx) {
  static const audio_track_t FX_TRACK[] = {
      AUDIO_NONE,      AUDIO_TONE_SAC, AUDIO_TONE_HUYEN, AUDIO_TONE_HOI, AUDIO_TONE_NGA, AUDIO_TONE_NANG,
      AUDIO_A_BREVE,   AUDIO_A_CIRC,   AUDIO_E_CIRC,     AUDIO_O_CIRC,   AUDIO_O_HORN,   AUDIO_U_HORN,
      AUDIO_D_STROKE,
  };
  if (fx == TEXT_FX_IGNORED || fx == TEXT_FX_TONE_CLEARED) return AUDIO_NONE;
  if (fx != TEXT_FX_KEY && (unsigned)fx < sizeof(FX_TRACK) / sizeof(FX_TRACK[0])) return FX_TRACK[fx];
  return audio_track_from_char(k);
}

// Speaks the clip in the language of the current mode, or plays the beep when there is no clip
void say_or_beep(audio_track_t t, io_sound_t beep) {
  if (t == AUDIO_NONE || !app_io_say(t, voice_en())) app_io_sound(beep, 0);
}

const char *state_tag(sys_state_t s) {  // keys understood by the web page
  switch (s) {
    case SYS_BOOT: return "boot";
    case SYS_WAIT_CAMERA: return "camera";
    case SYS_READY: return "ready";
    default: return "fault";
  }
}

void publish(uint64_t seq, uint64_t gen, const char *last = "", int pct = 0) {
  char word[WORD_BUF_BYTES];
  text_current_word(word, sizeof(word));
  const io_view_t v = {state_tag(s_state), text_committed(), word, text_mode_name(text_get_mode()),
                       (int)text_get_mode(), voice_en() ? "en" : "vi", last, pct, s_accepted,
                       image_provider_fps(), seq, gen};
  app_io_publish(&v);
}

void reset_input_filter() {
  sign_filter_reset(&s_filt);
  ++s_input_gen;
  ESP_LOGI(TAG, "FILT ev=RST");
  publish(0, s_input_gen);
}

void log_text(const char *event) {
  char word[WORD_BUF_BYTES];
  text_current_word(word, sizeof(word));
  ESP_LOGI(TAG, "%s | mode=%s | text=\"%s%s\"", event, mode_tag(text_get_mode()), text_committed(), word);
}

// Switches the input mode (web buttons or BOOT); a sign being held starts over in the new mode
void set_mode(text_mode_t m) {
  text_set_mode(m);
  app_core_notify_input_changed();
  app_io_sound(SND_MODE, (int)m + 1);  // 1..4 beeps: Số, Telex, Tiếng Việt, Tiếng Anh
  log_text("mode changed");
}

void next_mode() { set_mode((text_mode_t)((text_get_mode() + 1) % TEXT_MODE_COUNT)); }

// Number mode: switches the language of the digits and says "sẵn sàng" / "ready" in it
void set_language(bool en) {
  s_num_voice_en = en;
  if (text_get_mode() != TEXT_MODE_NUM) set_mode(TEXT_MODE_NUM);  // the buttons only exist in number mode
  say_or_beep(AUDIO_SYS_READY, SND_KEY);
  ESP_LOGI(TAG, "number voice: %s", en ? "English (folder 02)" : "Vietnamese (folder 01)");
}

void do_camera_command(io_cmd_t c) {
  if (c == IO_CMD_VFLIP_ON || c == IO_CMD_VFLIP_OFF) {
    const bool on = (c == IO_CMD_VFLIP_ON);
    if (on != app_camera_get_vflip() && app_camera_set_vflip(on) == ESP_OK) {
      s_skip_frames = 2;
      app_core_notify_input_changed();
    }
  } else if (c == IO_CMD_HMIRROR_ON || c == IO_CMD_HMIRROR_OFF) {
    const bool on = (c == IO_CMD_HMIRROR_ON);
    if (on != app_camera_get_hmirror() && app_camera_set_hmirror(on) == ESP_OK) {
      s_skip_frames = 2;
      app_core_notify_input_changed();
    }
  }
}

void do_command(io_cmd_t c) {
  char word[WORD_BUF_BYTES];
  switch (c) {
    case IO_CMD_SPACE:
      text_space();
      say_or_beep(AUDIO_SPACE, SND_SPACE);
      log_text("web command: space");
      break;
    case IO_CMD_DELETE:
      text_delete();
      say_or_beep(AUDIO_DELETE, SND_DELETE);
      log_text("web command: delete");
      break;
    case IO_CMD_CONFIRM:
      text_confirm(word, sizeof(word));
      say_or_beep(AUDIO_CONFIRM, SND_CONFIRM);
      log_text("web command: confirm word");
      break;
    case IO_CMD_CLEAR:
      text_reset();
      app_io_sound(SND_DELETE, 0);
      log_text("web command: clear all");
      break;
    case IO_CMD_MODE_NUM:      set_mode(TEXT_MODE_NUM); break;
    case IO_CMD_MODE_VI_TELEX: set_mode(TEXT_MODE_VI_TELEX); break;
    case IO_CMD_MODE_VI:       set_mode(TEXT_MODE_VI); break;
    case IO_CMD_MODE_EN:       set_mode(TEXT_MODE_EN); break;
    case IO_CMD_LANG_VI:
    case IO_CMD_LANG_EN:
      set_language(c == IO_CMD_LANG_EN);
      break;
    case IO_CMD_VFLIP_ON:
    case IO_CMD_VFLIP_OFF:
    case IO_CMD_HMIRROR_ON:
    case IO_CMD_HMIRROR_OFF:
      do_camera_command(c);
      break;

    default:
      break;
  }
}

void on_accept(int c) {
  char word[WORD_BUF_BYTES];
  char event[40];
  if (c == s_idx_space) {
    s_accepted++;
    text_space();
    say_or_beep(AUDIO_SPACE, SND_SPACE);
  } else if (c == s_idx_del) {
    s_accepted++;
    text_delete();
    say_or_beep(AUDIO_DELETE, SND_DELETE);
  } else if (c == s_idx_ok) {
    s_accepted++;
    text_confirm(word, sizeof(word));
    say_or_beep(AUDIO_CONFIRM, SND_CONFIRM);
  } else if (MODEL_LABELS[c][1] == 0) {  // a letter or a digit
    const char k = MODEL_LABELS[c][0];
    const text_fx_t fx = text_key(k);
    if (fx == TEXT_FX_IGNORED) return;  // no-op key (e.g. '5' without vowel): skip count & feedback
    s_accepted++;
    say_or_beep(track_for_key(k, fx), fx == TEXT_FX_TONE_CLEARED ? SND_DELETE : SND_KEY);
  } else {
    s_accepted++;
  }
  snprintf(event, sizeof(event), "sign accepted: %s", MODEL_LABELS[c]);
  log_text(event);
}

void quantize_input(const uint8_t *img) {
  for (size_t i = 0; i < MODEL_INPUT_BYTES; i++) s_input->data.int8[i] = s_qlut[img[i]];
}

// Takes the next camera frame: gray always (preview, rating log), RGB too for color models
esp_err_t capture_frame() {
  return image_provider_get_frame(MODEL_IMG, MODEL_IMG, s_gray, MODEL_CHANNELS == 3 ? s_rgb : nullptr);
}

// Dequantize the int8 outputs to probabilities (0..1)
void read_probs() {
  const float sc = s_output->params.scale;
  const int zp = s_output->params.zero_point;
  for (int c = 0; c < MODEL_NUM_CLASSES; c++) s_prob[c] = (s_output->data.int8[c] - zp) * sc;
}

// Returns the most probable class; fills in the top-1 percentage and the runner-up class and percentage
int top2(int *top1_pct, int *second_cls, int *second_pct) {
  int b1 = 0, b2 = -1;
  for (int c = 1; c < MODEL_NUM_CLASSES; c++) {
    if (s_prob[c] > s_prob[b1]) { b2 = b1; b1 = c; }
    else if (b2 < 0 || s_prob[c] > s_prob[b2]) { b2 = c; }
  }
  if (b2 < 0) b2 = (b1 == 0) ? 1 : 0;
  *top1_pct = (int)lroundf(s_prob[b1] * 100.0f);
  *second_cls = b2;
  *second_pct = (int)lroundf(s_prob[b2] * 100.0f);
  return b1;
}

// Starts the log behind the Đúng / Sai ratings of the web page (optional: a failure is only logged)
void start_eval_log() {
  eval_info_t info = {};
  info.labels = MODEL_LABELS;
  info.num_classes = MODEL_NUM_CLASSES;
  info.raw_scale = s_output->params.scale;
  info.model_bytes = (uint32_t)g_model_len;
  info.model_crc32 = esp_rom_crc32_le(0, g_model, (uint32_t)g_model_len);
  info.filter = s_filt.cfg;
  const esp_err_t err = eval_log_init(&info);
  if (err != ESP_OK) ESP_LOGW(TAG, "rating log unavailable: %s", esp_err_to_name(err));
}

// Keeps the frame that was just recognized for the ratings. Only reads the results.
uint64_t record_frame(int64_t t0, int64_t t1, int64_t t2, int c1, int p1, int c2, int p2, sf_event_t ev,
                      const sf_status_t &st, uint64_t gen) {
  static eval_frame_t f;  // only the application task records
  for (int c = 0; c < MODEL_NUM_CLASSES; c++) {
    const float ema = s_filt.ema[c];
    f.raw[c] = (uint8_t)(s_output->data.int8[c] - s_output->params.zero_point);
    f.ema[c] = (uint16_t)lroundf(ema * 10000.0f);
    f.ema_rounded[c] = (uint8_t)(ema >= 1.0f ? 100 : (int)(ema * 100.0f + 0.5f));
  }
  f.gen = gen;
  f.t_ms = (uint32_t)(t2 / 1000);
  f.capture_ms = (uint16_t)((t1 - t0) / 1000);
  f.infer_ms = (uint16_t)((t2 - t1) / 1000);
  f.mode = (uint8_t)text_get_mode();
  f.mass = (uint16_t)lroundf(s_last_mass * 10000.0f);
  f.top_cls[0] = (int8_t)c1;
  f.top_cls[1] = (int8_t)c2;
  f.top_pct[0] = (uint8_t)p1;
  f.top_pct[1] = (uint8_t)p2;
  f.event = (uint8_t)ev;
  f.cls = (int8_t)st.cls;
  f.ema_pct[0] = st.p1_pct;
  f.ema_pct[1] = st.p2_pct;
  f.held_ms = st.held_us / 1000U;
  f.miss = st.miss;
  f.latched = (int8_t)(s_filt.latched ? s_filt.last_accepted : -1);
  const uint8_t *jpeg = nullptr;
  size_t jpeg_len = 0;
  (void)image_provider_last_jpeg(&jpeg, &jpeg_len);
  return eval_log_push(&f, s_gray, jpeg, jpeg_len);
}

// Registers one op and fails the enclosing function if the registration is rejected
#define ADD_OP(call)                                       \
  do {                                                     \
    if ((call) != kTfLiteOk) {                             \
      ESP_LOGE(TAG, "op registration failed: %s", #call);  \
      return ESP_FAIL;                                     \
    }                                                      \
  } while (0)

// Ops required by the model (covers Keras MobileNetV1 and small CNNs)
esp_err_t register_ops(tflite::MicroMutableOpResolver<MAX_OPS> &r) {
  ADD_OP(r.AddConv2D());
  ADD_OP(r.AddDepthwiseConv2D());
  ADD_OP(r.AddAveragePool2D());
  ADD_OP(r.AddMaxPool2D());
  ADD_OP(r.AddFullyConnected());
  ADD_OP(r.AddSoftmax());
  ADD_OP(r.AddReshape());
  ADD_OP(r.AddMean());
  ADD_OP(r.AddConcatenation());
  ADD_OP(r.AddPad());
  ADD_OP(r.AddQuantize());
  ADD_OP(r.AddDequantize());
  ADD_OP(r.AddRelu());
  ADD_OP(r.AddRelu6());
  ADD_OP(r.AddAdd());
  ADD_OP(r.AddMul());
  ADD_OP(r.AddSub());
  return ESP_OK;
}

// Loads the model and prepares the interpreter. Any failure here is fatal.
esp_err_t init_model() {
  s_model = tflite::GetModel(g_model);
  ESP_RETURN_ON_FALSE(s_model != nullptr, ESP_FAIL, TAG, "model data is invalid");
  ESP_RETURN_ON_FALSE(s_model->version() == TFLITE_SCHEMA_VERSION, ESP_ERR_INVALID_VERSION, TAG,
                      "model schema version %d does not match supported version %d",
                      (int)s_model->version(), TFLITE_SCHEMA_VERSION);

  s_arena = (uint8_t *)heap_caps_malloc_prefer(TENSOR_ARENA_BYTES, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                               MALLOC_CAP_8BIT);
  ESP_RETURN_ON_FALSE(s_arena != nullptr, ESP_ERR_NO_MEM, TAG, "tensor arena allocation failed (%u bytes)",
                      (unsigned)TENSOR_ARENA_BYTES);

  static tflite::MicroMutableOpResolver<MAX_OPS> resolver;
  ESP_RETURN_ON_ERROR(register_ops(resolver), TAG, "failed to register model ops");

  static tflite::MicroInterpreter static_interpreter(s_model, resolver, s_arena, TENSOR_ARENA_BYTES);
  s_interp = &static_interpreter;
  ESP_RETURN_ON_FALSE(s_interp->AllocateTensors() == kTfLiteOk, ESP_ERR_NO_MEM, TAG,
                      "AllocateTensors failed: missing op or tensor arena too small (see TFLM log above)");

  s_input = s_interp->input(0);
  s_output = s_interp->output(0);
  ESP_RETURN_ON_FALSE(s_input != nullptr && s_output != nullptr, ESP_FAIL, TAG,
                      "model has no input or output tensor");
  ESP_RETURN_ON_FALSE(s_input->type == kTfLiteInt8 && s_input->bytes == MODEL_INPUT_BYTES,
                      ESP_ERR_INVALID_SIZE, TAG,
                      "unexpected input tensor: type=%d bytes=%u, expected int8 %dx%dx%d (MODEL_CHANNELS in model_data.h)",
                      (int)s_input->type, (unsigned)s_input->bytes, MODEL_IMG, MODEL_IMG, MODEL_CHANNELS);
  ESP_RETURN_ON_FALSE(s_output->type == kTfLiteInt8 && s_output->bytes >= (size_t)MODEL_NUM_CLASSES,
                      ESP_ERR_INVALID_SIZE, TAG,
                      "unexpected output tensor: type=%d bytes=%u, expected int8 x %d",
                      (int)s_output->type, (unsigned)s_output->bytes, MODEL_NUM_CLASSES);

  for (int p = 0; p < 256; p++) {
    long q = lroundf(p / MODEL_INPUT_SCALE) + MODEL_INPUT_ZERO_POINT;
    s_qlut[p] = (int8_t)(q < -128 ? -128 : (q > 127 ? 127 : q));
  }

  ESP_LOGI(TAG, "model ready: classes=%d, input=%dx%d %s, size=%u bytes (~%u KB)",
           MODEL_NUM_CLASSES, MODEL_IMG, MODEL_IMG, MODEL_CHANNELS == 3 ? "RGB" : "gray", (unsigned)g_model_len,
           (unsigned)((g_model_len + 512) / 1024));
  ESP_LOGI(TAG, "tensor arena used=%u bytes (~%u KB)",
           (unsigned)s_interp->arena_used_bytes(), (unsigned)((s_interp->arena_used_bytes() + 512) / 1024));
  ESP_LOGI(TAG, "heap free: internal=%u bytes, psram=%u bytes",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  return ESP_OK;
}

// Self-test of the model: load it, then run one inference on a blank frame.
esp_err_t check_model() {
  esp_err_t err = init_model();
  if (err != ESP_OK) {
    selftest_report("model", ST_FAIL, "%s: recognition disabled", esp_err_to_name(err));
    return err;
  }
  memset(s_input->data.int8, MODEL_INPUT_ZERO_POINT, MODEL_INPUT_BYTES);
  const int64_t t0 = esp_timer_get_time();
  if (s_interp->Invoke() != kTfLiteOk) {
    selftest_report("model", ST_FAIL, "test inference failed: recognition disabled");
    return ESP_FAIL;
  }
  const int ms = (int)((esp_timer_get_time() - t0) / 1000);
  build_tables();
  start_eval_log();
  selftest_report("model", ST_PASS, "%d classes, arena %u KB, test inference %d ms", MODEL_NUM_CLASSES,
                  (unsigned)((s_interp->arena_used_bytes() + 512) / 1024), ms);
  return ESP_OK;
}

// Self-test of the camera: (re)initialize it and capture a frame. The first frames after an
// init can fail while the sensor settles, so a few attempts are made.
esp_err_t check_camera(bool reinit) {
  if (reinit) image_provider_deinit();
  esp_err_t err = image_provider_init();
  if (err != ESP_OK) {
    selftest_report("camera", ST_FAIL, "init %s: waiting for the camera", esp_err_to_name(err));
    return err;
  }
  for (int i = 0; i < CAMERA_CHECK_FRAMES; i++) {
    err = capture_frame();
    if (err == ESP_OK) {
      selftest_report("camera", ST_PASS, "frame captured (%d attempt%s)", i + 1, i ? "s" : "");
      return ESP_OK;
    }
    vTaskDelay(RETRY_DELAY_TICKS);
  }
  selftest_report("camera", ST_FAIL, "no frame after %d attempts: waiting for the camera", CAMERA_CHECK_FRAMES);
  return err;
}

// Stage an opt-in 16-byte-aligned internal-RAM scratch buffer for ESP-NN conv/depthwise layers
// after camera, LCD, Wi-Fi, audio, and model init. Verifies post-allocation internal 8-bit free
// RAM and largest internal DMA block floors; frees and skips if either floor is breached.
void configure_nn_scratch() {
#if CONFIG_IDF_TARGET_ESP32S3 && CONFIG_NN_OPTIMIZED && (APP_NN_PREFERRED_SCRATCH_BYTES > 0)
  if (s_nn_scratch != nullptr) return;
  const size_t want = (size_t)APP_NN_PREFERRED_SCRATCH_BYTES;
  void *buf = heap_caps_aligned_alloc(16, want, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (buf == nullptr) {
    ESP_LOGW(TAG, "esp-nn preferred internal scratch alloc failed (%u B); using PSRAM arena", (unsigned)want);
    return;
  }
  const size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const size_t dma_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
  if (free_int < INTERNAL_RAM_FLOOR_BYTES || dma_largest < INTERNAL_DMA_BLOCK_FLOOR_BYTES) {
    heap_caps_free(buf);
    ESP_LOGW(TAG, "esp-nn preferred scratch (%u B) rejected: internal_free=%u (<%u) dma_largest=%u (<%u)",
             (unsigned)want, (unsigned)free_int, (unsigned)INTERNAL_RAM_FLOOR_BYTES,
             (unsigned)dma_largest, (unsigned)INTERNAL_DMA_BLOCK_FLOOR_BYTES);
    return;
  }
  s_nn_scratch = buf;
  s_nn_scratch_bytes = want;
  esp_nn_set_conv_preferred_scratch_buf_esp32s3(s_nn_scratch, s_nn_scratch_bytes);
  esp_nn_set_depthwise_conv_preferred_scratch_buf_esp32s3(s_nn_scratch, s_nn_scratch_bytes);
  ESP_LOGI(TAG, "esp-nn preferred internal scratch enabled: %u B (internal_free=%u, dma_largest=%u)",
           (unsigned)s_nn_scratch_bytes, (unsigned)free_int, (unsigned)dma_largest);
#endif
}

// Yields Core 1 on a bounded deadline so IDLE1 runs and feeds the 5 s task watchdog without
// burning a 10 ms tick on every single inference frame.
void maybe_yield_core1(int64_t now_us) {
  if (s_last_idle_yield_us == 0) {
    s_last_idle_yield_us = now_us;
    return;
  }
  if (now_us - s_last_idle_yield_us >= IDLE_YIELD_PERIOD_US) {
    vTaskDelay(IDLE_YIELD_TICKS);
    s_last_idle_yield_us = esp_timer_get_time();
  }
}

// Every check passed: start recognition and tell the user.
void become_ready() {
  configure_nn_scratch();
  s_state = SYS_READY;
  s_last_idle_yield_us = esp_timer_get_time();
  app_core_notify_input_changed();
  say_or_beep(AUDIO_SYS_READY, SND_READY);  // "sẵn sàng"
  ESP_LOGI(TAG, "===== SYSTEM READY (%d warnings) ===== web page: http://%s  wifi: %s",
           selftest_count(ST_WARN), APP_AP_IP, APP_AP_SSID);
  ESP_LOGI(TAG, "BOOT button switches mode (1 beep NUM, 2 TELEX, 3 VI, 4 EN), mode=%s",
           mode_tag(text_get_mode()));
  publish(0, s_input_gen);
}

}  // namespace

extern "C" void app_core_notify_input_changed(void) {
  s_input_changed.store(true, std::memory_order_release);
}

esp_err_t app_init(void) {
  ESP_LOGI(TAG, "===== SELF-TEST =====");
  s_state = SYS_BOOT;
  text_reset();
  text_set_mode(TEXT_MODE_VI_TELEX);

  // 1. Speaker first, so the user hears at once that the board is starting
  esp_err_t first_err = app_io_audio_init();
  app_io_sound(SND_BOOT, 0);

  // 2. Button, SD card, WiFi, web (each reports its own result)
  esp_err_t err = app_io_init();
  if (err != ESP_OK && first_err == ESP_OK) first_err = err;
  publish(0, s_input_gen);  // the page shows "starting" while the model and the camera are checked

  // 3. Model and camera: both are needed to recognize signs
  const esp_err_t model_err = check_model();
  s_gray = (uint8_t *)heap_caps_malloc(MODEL_IMG * MODEL_IMG, MALLOC_CAP_8BIT);
  if (MODEL_CHANNELS == 3) {  // 27 KB, read once per frame: PSRAM preferred
    s_rgb = (uint8_t *)heap_caps_malloc_prefer(MODEL_INPUT_BYTES, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
  }
  const bool frame_mem = s_gray != nullptr && (MODEL_CHANNELS == 1 || s_rgb != nullptr);
  const esp_err_t cam_err = frame_mem ? check_camera(false) : ESP_ERR_NO_MEM;
  if (!frame_mem) selftest_report("camera", ST_FAIL, "no memory for the frame buffer");

  selftest_print();

  if (model_err != ESP_OK || !frame_mem) {
    s_state = SYS_FAULT;
    ESP_LOGE(TAG, "===== SYSTEM FAULT ===== recognition disabled, see the self-test above");
    publish(0, s_input_gen);
    return model_err != ESP_OK ? model_err : ESP_ERR_NO_MEM;
  }
  if (cam_err != ESP_OK) {
    s_state = SYS_WAIT_CAMERA;
    s_next_camera_check = esp_timer_get_time() + CAMERA_RETRY_US;
    ESP_LOGW(TAG, "===== WAITING FOR CAMERA ===== retry every %d s", (int)(CAMERA_RETRY_US / 1000000));
    publish(0, s_input_gen);
    return cam_err;
  }
  become_ready();
  return first_err;
}

void app_loop(void) {
  if (s_state != SYS_READY) {
    // Keep camera orientation controls working even in SYS_FAULT (live preview still runs).
    io_cmd_t c;
    for (int n = 0; n < MAX_CMDS_PER_LOOP && (c = app_io_get_cmd()) != IO_CMD_NONE; n++) {
      do_camera_command(c);
    }
    publish(0, s_input_gen);
    if (s_state == SYS_FAULT) {
      vTaskDelay(pdMS_TO_TICKS(1000));
      return;
    }
    // SYS_WAIT_CAMERA: check the camera again from time to time.
    if (esp_timer_get_time() >= s_next_camera_check) {
      if (check_camera(true) == ESP_OK) {
        become_ready();
      } else {
        s_next_camera_check = esp_timer_get_time() + CAMERA_RETRY_US;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(200));
    return;
  }

  io_cmd_t cmd;
  int cmd_count = 0;
  for (; cmd_count < MAX_CMDS_PER_LOOP && (cmd = app_io_get_cmd()) != IO_CMD_NONE; cmd_count++) {
    do_command(cmd);  // commands from the web page (bounded batch preserves FIFO & Core 1 idle)
  }
  if (cmd_count == MAX_CMDS_PER_LOOP) {
    maybe_yield_core1(esp_timer_get_time());
    return;  // drain remaining queued commands before running inference
  }
  if (app_io_button_pressed()) next_mode();
  if (s_input_changed.exchange(false, std::memory_order_acq_rel)) {
    reset_input_filter();
  }
  const uint64_t gen = s_input_gen;

  const int64_t t0 = esp_timer_get_time();
  if (capture_frame() != ESP_OK) {
    publish(0, s_input_gen);
    vTaskDelay(RETRY_DELAY_TICKS);  // the provider logs the failure and supervises the camera
    s_last_idle_yield_us = esp_timer_get_time();
    return;
  }
  if (s_skip_frames > 0) {
    s_skip_frames--;
    maybe_yield_core1(esp_timer_get_time());
    return;  // discard frames captured before the orientation change took effect
  }
  image_provider_publish_gray(s_gray, MODEL_IMG, MODEL_IMG);
  quantize_input(MODEL_CHANNELS == 3 ? s_rgb : s_gray);
  const int64_t t1 = esp_timer_get_time();
  if (s_interp->Invoke() != kTfLiteOk) {
    publish(0, s_input_gen);
    s_invoke_failures++;
    if (should_log(s_invoke_failures)) {
      ESP_LOGE(TAG, "inference failed (consecutive failures=%u)", (unsigned)s_invoke_failures);
    }
    vTaskDelay(RETRY_DELAY_TICKS);
    s_last_idle_yield_us = esp_timer_get_time();
    return;
  }
  s_invoke_failures = 0;
  const int64_t t2 = esp_timer_get_time();

  read_probs();
  const bool log_frame = (APP_LOG_EVERY_FRAME != 0) || ((s_frame_log_count++ % FRAME_LOG_STRIDE) == 0);
  int r[3] = {0, 0, 0};
  int rp[3] = {0, 0, 0};
  if (log_frame) {
    // Diagnosis: the raw model output, before the mode removes classes (e.g. the digit 1 in letter
    // modes). Tells a model error (raw top1 wrong) from a mode filter effect (raw top1 right).
    r[0] = r[1] = r[2] = -1;
    for (int c = 0; c < MODEL_NUM_CLASSES; c++) {
      if (r[0] < 0 || s_prob[c] > s_prob[r[0]]) { r[2] = r[1]; r[1] = r[0]; r[0] = c; }
      else if (r[1] < 0 || s_prob[c] > s_prob[r[1]]) { r[2] = r[1]; r[1] = c; }
      else if (r[2] < 0 || s_prob[c] > s_prob[r[2]]) { r[2] = c; }
    }
    for (int k = 0; k < 3; k++) rp[k] = (int)lroundf(s_prob[r[k]] * 100.0f);
  }
  apply_mode(text_get_mode());
  int p1, c2, p2;
  const int c1 = top2(&p1, &c2, &p2);
  if (log_frame) {
    ESP_LOGI(TAG, "frame: raw=%s %d%% %s %d%% %s %d%% | mode %s -> top1=%s %d%% top2=%s %d%% | capture=%d ms infer=%d ms",
             MODEL_LABELS[r[0]], rp[0], MODEL_LABELS[r[1]], rp[1], MODEL_LABELS[r[2]], rp[2],
             mode_tag(text_get_mode()), MODEL_LABELS[c1], p1, MODEL_LABELS[c2], p2, (int)((t1 - t0) / 1000),
             (int)((t2 - t1) / 1000));
  }

  // Discard this in-flight frame if mode/orientation changed while capturing or inferring.
  if (s_input_changed.exchange(false, std::memory_order_acq_rel)) {
    reset_input_filter();
    maybe_yield_core1(esp_timer_get_time());
    return;
  }

  // Temporal filter: EMA smoothing + hysteresis + grace frames + command-class gating.
  sf_status_t st;
  const sf_event_t ev = sign_filter_update(&s_filt, s_prob, t2, &st);
  const uint64_t seq = record_frame(t0, t1, t2, c1, p1, c2, p2, ev, st, gen);
  if (ev != SF_EV_NONE) {
    const char *ev_str = (ev == SF_EV_HOLDING) ? "HOLD" : (ev == SF_EV_ACCEPT ? "ACC" : "REL");
    const char *lbl = (st.cls >= 0 && st.cls < MODEL_NUM_CLASSES) ? MODEL_LABELS[st.cls] : "-";
    const int mass_pct = (int)lroundf(s_last_mass * 100.0f);
    ESP_LOGI(TAG, "FILT ev=%s c=%s p1=%u p2=%u held=%u miss=%u m=%d",
             ev_str, lbl, (unsigned)st.p1_pct, (unsigned)st.p2_pct,
             (unsigned)(st.held_us / 1000U), (unsigned)st.miss, mass_pct);
    if (ev == SF_EV_ACCEPT) {
      on_accept(st.cls);
    }
  }

  const bool has_pred = (s_last_mass > 0.0f) && (p1 > 0) && (c1 != s_idx_none);
  publish(seq, gen, has_pred ? MODEL_LABELS[c1] : "", has_pred ? p1 : 0);

  if (t2 - s_last_status > STATUS_PERIOD_US) {  // periodic supervision report
    s_last_status = t2;
    app_io_log_link_status();
    ESP_LOGI(TAG, "status: accepted_signs=%u audio_underruns=%u heap_internal=%u dma_largest=%u heap_psram=%u",
             s_accepted, (unsigned)audio_player_underruns(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  }
  maybe_yield_core1(esp_timer_get_time());
}
