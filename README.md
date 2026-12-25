# Hand Sign Recognition (ESP32-S3)

> Đồ án CE340.R11, Trí tuệ nhân tạo cho hệ thống nhúng. GVHD: ThS. Phạm Minh Quân.
> Nhận diện thủ ngữ chạy trực tiếp trên ESP32-S3, không cần Internet.

## Nhóm thực hiện

| Thành viên | Phần việc |
|---|---|
| Nguyễn Hoàng An | Thu thập dữ liệu, mô hình và bộ lọc, Telex, âm thanh |
| Hồ Thiện Nhân | Khảo sát mô hình, mô hình và bộ lọc, giao diện Web, báo cáo |
| Trần Phạm Phúc Nguyên | Thu thập dữ liệu, bộ lọc, kiểm thử module, rà soát mã nguồn |
| Trịnh Hùng Tráng | Linh kiện, lắp ráp phần cứng |

## Kết quả (bản v9 B)

- Mô hình INT8 455 KB, tensor arena 175,6 KB
- Phòng mới: 79,2% theo ảnh, 77,4% lượt chốt đúng (mô phỏng trên máy tính)
- Thời gian suy luận khoảng 230 ms (ước tính, chưa đo trên kit)

## Chạy nhanh

Cần Windows, ESP-IDF v5.3 và cáp USB. Phần kiểm thử cần thêm `gcc` và Node.js.

1. Đổi `APP_AP_PASS` trong `app/inc/app_io.h` thành mật khẩu của bạn (ít nhất 8 ký tự).
2. Mở **ESP-IDF PowerShell** tại thư mục repo, build và nạp kit (thay `COM7` bằng cổng của bạn):

```powershell
idf.py set-target esp32s3
idf.py build
idf.py -p COM7 flash monitor
```

3. Kết nối Wi-Fi `HandSign-ESP32`, mở http://192.168.4.1
4. Bấm nút BOOT để đổi chế độ: Số, Telex, Tiếng Việt, Tiếng Anh.

| Lệnh | Việc |
|---|---|
| `.\dev.ps1` | Mở menu chọn |
| `.\dev.ps1 check` | Chạy kiểm thử, không cần kit |
| `.\dev.ps1 flash -Port COM7 -Monitor` | Kiểm thử, build, nạp kit, lưu log vào `logs\` |
| `.\dev.ps1 wifi` | Cài Wi-Fi ngoài cho kit qua USB |
| `.\dev.ps1 report` | Phân tích tệp `danhgia_*.zip` mới nhất |

Real-time hand sign recognition on an ESP32-S3 using TensorFlow Lite Micro.
A MobileNetV1 model (int8, 96x96 input, grayscale or RGB as `MODEL_CHANNELS` in
`app/inc/model_data.h` says, 38 classes) classifies each camera frame. Recognized signs are assembled into text, with beeps and spoken characters as feedback
and a web page that shows the result.

## Features

- **Classes:** letters A-Y (no J, Z), digits 0-9, and the control signs `XAC_NHAN` (confirm word),
  `XOA` (delete), `KHOANG_TRANG` (space) and `NONE`.
- **Four input modes**, chosen with the buttons on the web page (BOOT cycles through them, 1 to 4
  beeps). Letters and digits never mix: the mode removes the other kind from the model output,
  merging D/1, W/6, O/0 and F/9 by mode, merging V and U into 2 in number mode, and routing 2
  proportionally across V/U/R/K (fallback V) in letter modes.

  | Mode | Accepts | Text | Voice |
  |---|---|---|---|
  | Số | digits | as typed | VIE / ENG buttons |
  | Tiếng Việt (Telex) | letters, and 5 = dấu nặng (J is a motion sign) | Telex: W -> Ư, AA -> Â, S F R X = tones | Vietnamese, says the effect ("ư", "dấu sắc") |
  | Tiếng Việt | letters | as typed (W stays W) | Vietnamese ("vê kép") |
  | Tiếng Anh | letters | as typed | English |

- **Debouncing (`sign_filter.c`):** EMA smoothing (`alpha = 0.5`) with hysteresis (`>= 55%` entry, `>= 40%` hold/latch, `>= 12%` top-1 minus top-2 margin, `2` grace frames) accepts letters and digits held for `>= 0.8 s`, while control signs (`XAC_NHAN`, `XOA`, `KHOANG_TRANG`) require `>= 70%` smoothed un-renormalized confidence to start a hold and `>= 40%` smoothed plus `>= 40%` current-frame un-renormalized confidence (same `2` grace frames) for `>= 1.2 s`.
- **Vietnamese Telex input** (`app_text.c`): tones with S F R X and digit 5, plus AA/EE/OO, AW/OW/UW, DD.
- **Speaker feedback:** beeps through a MAX98357A I2S amplifier.
- **Spoken characters:** every accepted sign is spoken through the MAX98357A from an MP3 clip on
  the on-board microSD card, in Vietnamese (folder `01`) or English (folder `02`, falls back to
  `01`), by mode (see the table above). Without a card, or for a missing clip, the firmware beeps instead.
  A DFPlayer Mini driver is also available as an alternative player.
- **Web page:** the board runs in AP+STA mode (SoftAP fallback `HandSign-ESP32` at
  **http://192.168.4.1** plus NVS-saved external 2.4 GHz Wi-Fi via built-in web auto-scan) and
  serves a high-contrast Light/Dark UI with direct font-size scaling (`A-`/`A+`), input mode and
  text controls, a dedicated **Kết nối Wi-Fi** modal (`POST /wifi`, `GET /wifi_scan`), and a
  hidden-by-default **Test** drawer (`?test=1`) requiring tester selection before rating/ZIP export.
- **Startup self-test** with sound cues: a beep at power-on, every module is checked, then
  "sẵn sàng" when the system is ready (see [Startup](#startup)).

## Project layout

```
app/                    main firmware component
  src/   main.cc (entry point), app_core.cc (inference + logic), image_provider.c (camera -> 96x96),
         gray_reduce.c (streaming BT.601 + box-average reducer), sign_filter.c (EMA + mode filter),
         eval_log.c (48-frame PSRAM ring for live ratings), app_camera_esp.c,
         app_io.c (glue: sounds, clips, button, WiFi, web page), app_text.c (Telex),
         app_selftest.c (startup check results), esp_cli.c
  inc/   headers, model_data.h (the exported TFLite model, labels and quantization parameters)
  web/   eval.js (browser script for live Đúng / Sai ratings and client-side ZIP export)
components/
  audio_tracks/         include/audio_tracks.h: track numbers, generated by tools/make_sdcard.py
  sd_audio/             reads clips from the on-board microSD slot, decodes MP3/WAV (libhelix-mp3)
  dfplayer/             DFPlayer Mini driver (UART + BUSY pin, non-blocking play queue)
  audio_player/         non-blocking I2S player: tone sequences and MP3/WAV files, I2S clock check
  wifi_link/            AP+STA WiFi (SoftAP + NVS-saved STA + non-blocking 2.4 GHz scan)
  web_ui/               HTTP server: HTML page, /state JSON, POST /cmd (same-origin checked), extra endpoints
test/
  max98357a_hw/         tests the MAX98357A wiring and speaker with test tones
  sd_audio_hw/          reads every clip from the microSD card and plays it on the MAX98357A
  dfplayer_hw/          tests the DFPlayer wiring, SD card and speaker
test_host/              host C and Node.js unit tests (run_c_tests.py, sign_filter, gray_reduce, eval_log, eval.js)
tools/                  audio and model utilities (Python, run on the PC)
  deploy_model.py       verifies ketqua_*.zip / model_data.h (TFL3, 38 labels, quant, parity) and installs it
  tracks.py             track table: the single source of truth for the SD card and the firmware
  tracks.csv            generated copy of the track table with file names and audio source
  generate_edge_tts.py, generate_piper.py, slice_sample.py, build_vi.py, phon.py   audio sources
  make_sdcard.py        normalizes audio, builds sdcard/, regenerates audio_tracks.h and tracks.csv
CMakeLists.txt, partitions.csv, sdkconfig.defaults, sdkconfig.defaults.esp32s3
```

ESP-IDF picks up every component under `components/` automatically, so the DFPlayer driver needs
no extra CMake setting. To call it from the application, add `dfplayer` to `PRIV_REQUIRES` in
`app/CMakeLists.txt`.

## Hardware

- ESP32-S3 with 8 MB flash and octal PSRAM; camera pinout is selected in menuconfig
  (`Application Configuration -> Camera Configuration`, default ESP-S3-EYE).
- MAX98357A amplifier: BCLK = GPIO42, LRC = GPIO2, DIN = GPIO41 (see `app/inc/app_io.h`).
- BOOT button (GPIO0) cycles the input mode (Số -> Telex -> Tiếng Việt -> Tiếng Anh).
- 1.8" ST7735S TFT display (SPI2, optional live camera view, configured via `APP_LCD_*` in `app/inc/app_io.h`, hardware test in `test/st7735_hw`):

  | ST7735S | ESP32-S3 (default) | Note |
  |---|---|---|
  | SCK | GPIO21 | SPI2 clock (`APP_LCD_SCK`) |
  | SDA (MOSI) | GPIO47 | SPI2 MOSI (`APP_LCD_SDA`) |
  | CS | GPIO14 | chip select (`APP_LCD_CS`) |
  | A0 (D/C) | GPIO1 | data/command (`APP_LCD_A0`) |
  | RESET / LED | 3.3 V | `-1` in config (tied to 3.3 V) |

- DFPlayer Mini (optional alternative player; **shares default GPIO21/47/14 with ST7735S** — reassign pins or set `APP_LCD_ENABLE 0` if using DFPlayer):

  | DFPlayer | ESP32-S3 (default) | Note |
  |---|---|---|
  | RX | GPIO21 (UART1 TX) | through a 1 kOhm resistor, reduces noise |
  | TX | GPIO47 (UART1 RX) | needed for status queries and the hardware test |
  | BUSY | GPIO14 | LOW while playing; lets the driver queue clips without cutting them |
  | VCC / GND | 5 V / GND | separate 5 V supply able to deliver a few hundred mA, common GND |

  Pick pins that do not clash with the camera, the octal PSRAM (GPIO33-37), ST7735S, or USB (GPIO19/20).
  Do not use GPIO43/44: that is UART0, the log console.

## Audio for the DFPlayer

### SD card layout

Format a microSD card as FAT32 (<= 32 GB) and copy the **contents** of `sdcard/` to its root,
folder `01` first, then `02`:

```
SD:/
├── 01/   Vietnamese   001_A.mp3 ... 051_KHONG_NHAN_RA.mp3
└── 02/   English      001_A.mp3 ... 051_KHONG_NHAN_RA.mp3
```

- The DFPlayer only reads the **first three digits** of a file name to find a track; the rest of
  the name is for humans. Keep names ASCII-only.
- The same track number means the same character in both folders, so the firmware switches
  language only by switching folder (`dfplayer_set_folder()`).
- The DFPlayer indexes files in the order they were written to the FAT, so copy onto a freshly
  formatted card instead of overwriting old files.
- All files are mono MP3, 44.1 kHz, 128 kbps, no ID3 tag, loudness normalized to -16 LUFS, with
  120 ms of silence at the start (many DFPlayer clones swallow the first ~100 ms).

### Track table (`tools/tracks.csv`)

| Track | Group | Content |
|---|---|---|
| 001-024 | `letter` | A B C D E F G H I K L M N O P Q R S T U V W X Y (no J, Z) |
| 025-034 | `digit` | 0-9 |
| 035-037 | `control` | confirm, delete, space |
| 038-044 | `vn_letter` | Ă Â Ê Ô Ơ Ư Đ (letters produced by Telex) |
| 045-049 | `tone` | sắc, huyền, hỏi, ngã, nặng |
| 050-051 | `system` | "sẵn sàng" (ready), "không nhận ra" (not recognized) |

`tools/tracks.csv` is generated by `make_sdcard.py` (UTF-8 with BOM, opens in Excel). Columns:

| Column | Meaning |
|---|---|
| `track` | track number, the `NNN` in `NNN_*.mp3` and the value of `AUDIO_<key>` |
| `key` | name of the C constant: `AUDIO_A`, `AUDIO_D0`, `AUDIO_CONFIRM`, ... |
| `char` | character shown on screen (`OK`, `DEL`, `SPACE` for control signs) |
| `group` | `letter`, `digit`, `control`, `vn_letter`, `tone`, `system` |
| `text_vi`, `text_en` | text spoken in each language; `(dùng bản vi)` means folder `02` reuses the Vietnamese clip |
| `file_vi`, `file_en` | path of the file on the SD card |
| `nguon_vi` | source of the Vietnamese clip: `file_mau_hn_bang_chu_cai` (cut from the sample recording) or `do_nhom_thay` (supplied by the team) |

Letters are spoken by their **name** (a, bê, xê, ...) because the device spells characters. The
sample recording reads them by sound ("bờ", "cờ"); `text_vi` is only the text used for TTS.

Do not edit `tracks.csv` or `audio_tracks.h` by hand. To add a clip, append it to the end of
`TRACKS` in `tools/tracks.py` (never renumber existing tracks), regenerate the audio and run
`make_sdcard.py`, then reformat the card and copy everything again.

### Building the SD card

Requires Python 3 and `ffmpeg` in PATH (`winget install ffmpeg`). `raw/` and `sdcard/` are
build outputs and are not committed.

```powershell
pip install edge-tts
python tools\generate_edge_tts.py               # -> raw\vi\0001.mp3 ...
python tools\generate_edge_tts.py --lang en     # -> raw\en\0001.mp3 ...
python tools\make_sdcard.py --vi raw\vi --en raw\en --out sdcard
```

`raw/<lang>/NNNN.<ext>` holds one source file per track. Other sources:

- `python tools\slice_sample.py hn_bang_chu_cai.mp3 raw\vi_sample` cuts the sample recording into
  the 29 Vietnamese letters it contains.
- `generate_piper.py` produces an offline Piper TTS draft. It is good enough to test wiring but
  not for a demo: only 13/51 Vietnamese clips passed the ASR check (`tools/piper_vi_asr_report.csv`).
- Own recordings: save them as `raw/vi/0001.wav` ... and run `make_sdcard.py`.

`--vi` accepts several folders in priority order; files taken from a later folder get the
suffix `_TAM` so clips that still need replacing are easy to spot.

Credit the voice in the report, e.g. "Microsoft Edge TTS, voice vi-VN-HoaiMyNeural", or for the
Piper draft "Piper TTS, vi_VN-vais1000-medium (VAIS-1000, CC BY 4.0)" and
"en_US-ljspeech-medium (LJ Speech, public domain)".

### Using the driver

```c
#include "dfplayer.h"

const dfplayer_config_t cfg = {
    .uart_num = UART_NUM_1, .tx_pin = GPIO_NUM_21, .rx_pin = GPIO_NUM_47,
    .busy_pin = GPIO_NUM_14, .volume = 22, .folder = AUDIO_FOLDER_VI, .queue_len = 16,
};
ESP_ERROR_CHECK(dfplayer_init(&cfg));     // blocks ~3 s while the module reads the card
dfplayer_say(AUDIO_SYS_READY);

// when a sign is accepted:
dfplayer_say_char(accepted_char);         // 'A'..'Y', '0'..'9', ' '
dfplayer_say(AUDIO_CONFIRM);              // or any AUDIO_* track
```

`dfplayer_say()` does not block: a task on core 0 takes tracks from a queue and waits for BUSY
to go HIGH before playing the next one, so inference on core 1 is not delayed.
`dfplayer_query()` reads status, volume and file counts back from the module (needs RX wired).

## Hardware tests

Each test is a separate ESP-IDF project under `test/`; build and flash it from its own directory.

### MAX98357A speaker (`test/max98357a_hw`)

| Step | Checks |
|---|---|
| `pin config` | BCLK, LRC, DIN are distinct and not used by flash, PSRAM, USB, UART0, camera or SD slot |
| `pin short` | the three I2S pins are not shorted to each other |
| `i2s init` | the I2S channel starts on these pins |
| `i2s clock` | one second of audio takes one second to send |
| `tone 440 Hz` (by ear) | three beeps, each louder than the previous one |
| `sweep` (by ear) | a smooth rising tone from 200 Hz to 4 kHz, no crackle |
| `beep pattern` (by ear) | 1, 2, 3 beeps, as used by the main firmware |

Press BOOT afterwards to replay the listening part. Pins, sample rate and volume are set in
`idf.py menuconfig -> MAX98357A Hardware Test`.

```
cd test\max98357a_hw
idf.py set-target esp32s3
idf.py -p <PORT> flash monitor
```

### microSD card + MAX98357A (`test/sd_audio_hw`)

Uses the on-board microSD slot (CLK = GPIO39, CMD = GPIO38, DATA0 = GPIO40, 1-bit mode) with the
same card layout as the DFPlayer (`/01/NNN_*.mp3`, `/02/NNN_*.mp3`). The ESP32-S3 decodes the MP3
itself, so no DFPlayer is needed.

| Step | Checks |
|---|---|
| `sd mount` | the card answers and is FAT32; card info and the root folder are printed |
| `folder 01 (vi)`, `folder 02 (en)` | the folders exist and hold 51 clips each |
| `track files` | every track 001..051 has a file in `/01` |
| `i2s init` | the MAX98357A output starts |
| `play 01 (vi)` | every clip decodes and plays; the log prints file name, length and sample rate |

Press BOOT afterwards to play folder 01 again.

```
cd test\sd_audio_hw
idf.py set-target esp32s3
idf.py -p <PORT> flash monitor
```

### DFPlayer Mini (`test/dfplayer_hw`)

`test/dfplayer_hw` is a separate firmware that checks the DFPlayer before it is used in the
main application. It runs these steps and prints a PASS/FAIL/WARN/SKIP summary:

| Step | Checks |
|---|---|
| `driver init` | UART and BUSY GPIO configured |
| `uart link` | the module answers a status query (wiring of DFPlayer TX -> ESP RX, power) |
| `sd card` | the module sees a TF card |
| `tf file count` | the card holds exactly 2 x 51 files |
| `folder 01 (vi)`, `folder 02 (en)` | each folder holds 51 files |
| `volume` | the volume read back equals the configured one |
| `busy idle`, `busy play` | BUSY is HIGH when idle and goes LOW while "sẵn sàng" plays |
| `play folder 01` (`02` optional) | every track plays; listen to each one, the log prints the track being played |

After the test, pressing BOOT plays "sẵn sàng" again. Pins, volume and which folders to play are
set in `idf.py menuconfig -> DFPlayer Hardware Test`.

```
cd test\dfplayer_hw
idf.py set-target esp32s3
idf.py menuconfig          # optional: pins and options
idf.py -p <PORT> flash monitor
```

If `uart link` fails, the other query steps are skipped: check that DFPlayer TX goes to the ESP
RX pin, that TX and RX are not swapped, and that both boards share GND.

## Startup

| Step | What happens | Sound |
|---|---|---|
| 1 | speaker starts, I2S clock checked | short beep (1 kHz): the board is starting |
| 2 | button, SD card + clips, WiFi access point, web server | |
| 3 | model loaded + one test inference, camera captures a frame | |
| 4 | self-test table printed (`PASS` / `WARN` / `FAIL`), also with the `selftest` console command | |
| 5 | **READY**: recognition runs continuously | "sẵn sàng" (or 3 rising beeps without the clip) |

- READY needs the model and the camera. A camera that gives no frame is checked again every 3 s;
  "sẵn sàng" plays as soon as it works. A model failure stops the system (FAULT) and no "sẵn sàng"
  is heard.
- Other problems are warnings and do not block READY: no SD card (beeps instead of speech),
  missing clips, button held at startup. Without WiFi there is no web page but speech still works.
- The web page shows the state: *Đang khởi động*, *Đang chờ camera*, *Sẵn sàng* or *Lỗi*.
- Two short high beeps: a phone joined the board's WiFi; one low beep: it left.

## Web page

1. Connect the phone or laptop to WiFi `HandSign-ESP32`, password `doi-mat-khau`.
2. The phone warns that the network has no internet: choose to stay connected. Turn mobile data
   off if the page does not load (some phones send the request over 4G otherwise).
3. Open **http://192.168.4.1** (http, not https).

The page shows:
- **Live color video** (QVGA 320x240, MJPEG from `http://192.168.4.1:81/stream`) with a yellow box:
  the square the model sees. Next to it, *Model thấy* shows that square at the model resolution
  (96x96, gray, also for color models). The camera frame rate is shown under the video. *Tắt camera* stops the stream.
  The sensor JPEGs are sent as they are (no encoding on the board); up to 2 viewers at a time.
- **Lật dọc / Lật ngang** (experiment): turn the sensor's vertical flip (`vflip`) and horizontal
  mirror (`hmirror`) on or off immediately for both the video stream and model input. Either button
  turns orange with a warning when it differs from the boot default (`APP_CAMERA_VFLIP` /
  `APP_CAMERA_HMIRROR`, see [Camera](#camera)); settings are not saved and a reboot restores defaults.
- **Chế độ**: Số / Tiếng Việt (Telex) / Tiếng Việt / Tiếng Anh, the current one highlighted.
  *Giọng đọc* shows the speech language; in Số mode the **VIE / ENG** buttons choose it (the board
  says "sẵn sàng" / "ready" in the new language).
- the state, the text being typed, the sign seen now, and the command buttons.
- **Live rating and ZIP export** (*Đang thử*, *Đúng*, *Sai*, *Bỏ lần cuối*, tester field `#ew`,
  *Xuất ZIP* / *Tải ZIP*): backed by `app/src/eval_log.c` and `app/web/eval.js` via `GET /eval.js`,
  `GET /eval`, and `GET /eval_img`. The firmware keeps a 48-frame (`~10 s`, `~1.21 MB` PSRAM) ring
  buffer of `96x96` model inputs, `320x240` camera JPEGs, raw int8 scores, and filter state with
  zero microSD writes so `audio_underruns` remains `0`; the browser packs verdicts and evidence into
  `danhgia_<tester>_<timestamp>.zip` (`summary_report.txt`, `events.jsonl`, `session.json`, plus
  `images/*.png` `96x96` inputs and `images/*.jpg` raw camera frames).

Up to 4 devices can connect at the same time. To also join an existing WiFi later (AP+STA), only
`components/wifi_link/wifi_link.c` changes; see the note in `wifi_link.h`.

## Camera

The firmware captures exactly like the dataset capture tool so the model sees the same
kind of image it was trained on (`app/inc/app_camera_esp.h`):

| Setting | Value |
|---|---|
| Pins | ESP32-S3-EYE (XCLK 15, SIOD 4, SIOC 5, D0..D7 = 11 9 8 10 12 18 17 16, VSYNC 6, HREF 7, PCLK 13) |
| Format | color JPEG, quality 12, XCLK 20 MHz, newest frame only, 2 frame buffers in PSRAM |
| Size | QVGA 320x240, as the dataset |
| Orientation | `APP_CAMERA_VFLIP 0`, `APP_CAMERA_HMIRROR 1` at boot: the orientation of the training images, checked on the board ("Lật dọc" off, "Lật ngang" on in the web page) |
| OV3660 | brightness +1, saturation -2 |
| Model input | JPEG decoded at full size (320x240, fused ROM TJpgDec streaming tiles via `gray_reduce.c` when available) -> integer BT.601 luma (`(77*R + 150*G + 29*B) >> 8`) -> center square (240x240) -> integer bin box-average (`sum / area`) to 96x96, matched bit-for-bit by `decode_ov3660_gray96()` / `esp32_gray_reduce_96()` in `Esp32_WebChup/CE340_SignLang_Colab.ipynb`. Color models (`#define MODEL_CHANNELS 3` in `model_data.h`, notebook v8): the same pass also averages R, G and B separately over the same bins (`image_provider_get_frame()`, truncating `sum / area`) into a 96x96x3 input. Headers without `MODEL_CHANNELS` are grayscale |

**Mount the camera as it was mounted for the dataset**: the web video must show the scene upright,
like the training samples. If it is upside down, turn the camera module, not the firmware.

## Audio and CPU scheduling

The speaker must get its data on time, or the I2S DMA runs dry and inserts silence in the middle
of a clip (choppy, "trembling" speech):

| Task | Core | Priority | Note |
|---|---|---|---|
| `audio` (MP3 decode + I2S) | 0 | 10 | above the inference task |
| WiFi, lwIP | 0 | 18-23 | short bursts |
| `app_task` (JPEG decode + inference) | **1** | 8 | busy for tens of ms per frame |
| `cam_grab` (takes frames from the camera) | 1 | 9 | keeps the newest JPEG for the model and the video |
| `cam_task` | 1 | 23 | camera driver |
| `httpd` (page), `mjpeg` (one per video viewer) | any / 0 | 5 | below audio |

The I2S DMA holds 8 x 480 samples (160 ms at 24 kHz). Every clip that still runs dry logs
`audio_player: ... underrun(s), sound stuttered`, and the 15 s status line shows
`audio_underruns=N` (should stay 0).

## Configuration

Edit `app/inc/app_io.h`:

- `APP_AP_SSID`, `APP_AP_PASS`, `APP_AP_IP`, `APP_AP_CHANNEL`, `APP_AP_MAX_CLIENTS`: the board's WiFi.
- `APP_WIFI_TXPWR`: transmit power (lower = less supply droop).
- `APP_I2S_*`, `APP_BUTTON_GPIO`: speaker and button pins.
- `APP_SD_CLK`, `APP_SD_CMD`, `APP_SD_D0`: on-board microSD slot (39, 38, 40); `APP_VOLUME_PCT`: clip volume.

## Build and flash

Requires ESP-IDF v5.3. Components (esp-tflite-micro, esp32-camera) are fetched by the IDF
Component Manager.

```
idf.py set-target esp32s3
idf.py build
idf.py -p <PORT> flash monitor
```

Use `Ctrl+]` to exit the monitor.

## Logging

All firmware messages use the ESP-IDF logging API with one tag per module (`main`, `app_core`,
`camera`, `image_provider`, `app_io`, `selftest`, `audio_player`, `sd_audio`, `wifi_link`, `web_ui`,
`esp_cli`, `dfplayer`), so the level can be filtered per
module. Every initialization step reports its result: success is logged at `I`, recoverable
problems at `W` and failures at `E` with the `esp_err_t` name.

At startup the log shows one `[PASS]`/`[WARN]`/`[FAIL]` line per module, the self-test table and
`SYSTEM READY` with the web address. At run time it prints one `frame:` line per inference (top-2
labels with confidence, capture and inference time), an event line for every accepted sign or
command, clients joining or leaving the WiFi, and a supervision report every 15 s (access point,
clients and free heap). Camera capture failures are logged and retried automatically; after 30
consecutive capture failures the camera is reinitialized.

## Serial console

The firmware also starts an ESP-IDF console with the diagnostic and Wi-Fi commands `selftest`,
`mem-dump`, `task-dump`, `cpu-dump`, `wifi-info`, `wifi-set`, and `wifi-clear`.

## Model

The active model in `app/inc/model_data.h` is `38cls_96px_v9_1214_0509`: MobileNetV1 0.5 cut after block 10, 96x96 RGB, int8, 38 classes, 465,936 bytes (455 KB), trained on 7 OV3660 sessions with synthetic people backgrounds. Use `python tools/deploy_model.py <ketqua_*.zip|model_data.h> --apply` to verify and
install a new model, or `.\dev.ps1` for unified testing, Wi-Fi setup, reporting and flashing; the
class count, labels, input channels and input quantization are read from `app/inc/model_data.h`.
`deploy_model.py` refuses an RGB model (`MODEL_CHANNELS 3`) on a firmware tree without
`image_provider_get_frame()`.

## License

Apache-2.0, see [LICENSE](LICENSE). The code is adapted from the
[esp-tflite-micro](https://github.com/espressif/esp-tflite-micro) `person_detection` example.
