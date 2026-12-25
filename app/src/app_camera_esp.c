/* Copyright 2019 The TensorFlow Authors. All Rights Reserved.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
==============================================================================*/

#include "app_camera_esp.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
/* explicit include: no longer provided transitively by esp32-camera 2.1.x */
#include "driver/gpio.h"

#if (CONFIG_TFLITE_USE_BSP)
#include "bsp/esp-bsp.h"
#endif

static const char *TAG = "camera";

// Current orientation: APP_CAMERA_VFLIP/HMIRROR at boot, changeable from the web page
static volatile bool s_vflip = APP_CAMERA_VFLIP;
static volatile bool s_hmirror = APP_CAMERA_HMIRROR;

#if ESP_CAMERA_SUPPORTED
// Serializes init, deinit, and runtime orientation writes (deinit is only called from
// capture_task itself or before capture_task starts, so it never races with esp_camera_fb_get).
static StaticSemaphore_t s_cam_mtx_buf;
static SemaphoreHandle_t s_cam_mtx = NULL;

static void cam_lock(void) {
  if (s_cam_mtx == NULL) s_cam_mtx = xSemaphoreCreateMutexStatic(&s_cam_mtx_buf);
  xSemaphoreTake(s_cam_mtx, portMAX_DELAY);
}

static void cam_unlock(void) {
  xSemaphoreGive(s_cam_mtx);
}
#endif

esp_err_t app_camera_init(void) {
#if ESP_CAMERA_SUPPORTED
  cam_lock();
  esp_err_t ret = ESP_OK;
#if CONFIG_CAMERA_MODULE_ESP_EYE || CONFIG_CAMERA_MODULE_ESP32_CAM_BOARD
  /* IO13, IO14 is designed for JTAG by default,
   * to use it as generalized input,
   * firstly declare it as pullup input */
  gpio_config_t conf = {
      .mode = GPIO_MODE_INPUT,
      .pull_up_en = GPIO_PULLUP_ENABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  conf.pin_bit_mask = 1ULL << 13;
  ESP_GOTO_ON_ERROR(gpio_config(&conf), done, TAG, "gpio_config failed for GPIO13");
  conf.pin_bit_mask = 1ULL << 14;
  ESP_GOTO_ON_ERROR(gpio_config(&conf), done, TAG, "gpio_config failed for GPIO14");
#endif // CONFIG_CAMERA_MODULE_ESP_EYE || CONFIG_CAMERA_MODULE_ESP32_CAM_BOARD

#if (CONFIG_TFLITE_USE_BSP)
  ESP_GOTO_ON_ERROR(bsp_i2c_init(), done, TAG, "bsp_i2c_init failed");
  camera_config_t config = BSP_CAMERA_DEFAULT_CONFIG;

#else // CONFIG_TFLITE_USE_BSP
  camera_config_t config = {0};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = CAMERA_PIN_D0;
  config.pin_d1 = CAMERA_PIN_D1;
  config.pin_d2 = CAMERA_PIN_D2;
  config.pin_d3 = CAMERA_PIN_D3;
  config.pin_d4 = CAMERA_PIN_D4;
  config.pin_d5 = CAMERA_PIN_D5;
  config.pin_d6 = CAMERA_PIN_D6;
  config.pin_d7 = CAMERA_PIN_D7;
  config.pin_xclk = CAMERA_PIN_XCLK;
  config.pin_pclk = CAMERA_PIN_PCLK;
  config.pin_vsync = CAMERA_PIN_VSYNC;
  config.pin_href = CAMERA_PIN_HREF;
  config.pin_sccb_sda = CAMERA_PIN_SIOD;
  config.pin_sccb_scl = CAMERA_PIN_SIOC;
  config.pin_pwdn = CAMERA_PIN_PWDN;
  config.pin_reset = CAMERA_PIN_RESET;
  config.xclk_freq_hz = XCLK_FREQ_HZ;
  config.jpeg_quality = CAMERA_JPEG_QUALITY;
  config.fb_count = 2;                      // the sensor fills one buffer while the other is read
  config.fb_location = CAMERA_FB_IN_PSRAM;
  config.grab_mode = CAMERA_GRAB_LATEST;    // always the newest frame: no lag in the video
#endif // CONFIG_TFLITE_USE_BSP

  // Color JPEG frames (QVGA, as the dataset); image_provider decodes them to grayscale for the model.
  config.pixel_format = CAMERA_PIXEL_FORMAT;
  config.frame_size = CAMERA_FRAME_SIZE;

  ret = esp_camera_init(&config);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "esp_camera_init failed: %s (check camera wiring and power)", esp_err_to_name(ret));
    goto done;
  }

  sensor_t *s = esp_camera_sensor_get();
  if (s == NULL) {
    ESP_LOGE(TAG, "sensor handle unavailable after init");
    esp_camera_deinit();
    ret = ESP_FAIL;
    goto done;
  }
  if (s->set_vflip(s, s_vflip) != 0 || s->set_hmirror(s, s_hmirror) != 0) {
    ESP_LOGW(TAG, "setting the orientation failed: frames may be upside down");
  }
  if (s->id.PID == OV3660_PID) {
    if (s->set_brightness(s, 1) != 0) {
      ESP_LOGW(TAG, "set_brightness failed");
    }
    if (s->set_saturation(s, -2) != 0) {  // OV3660 colors are a bit oversaturated
      ESP_LOGW(TAG, "set_saturation failed");
    }
  }

  ESP_LOGI(TAG, "camera initialized: sensor_pid=0x%04x, JPEG %dx%d q=%d, xclk=%d Hz, vflip=%d hmirror=%d",
           (unsigned)s->id.PID, resolution[CAMERA_FRAME_SIZE].width, resolution[CAMERA_FRAME_SIZE].height,
           CAMERA_JPEG_QUALITY, XCLK_FREQ_HZ, (int)s_vflip, (int)s_hmirror);

done:
  cam_unlock();
  return ret;

#else
  ESP_LOGE(TAG, "camera is not supported on this target");
  return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t app_camera_deinit(void) {
#if ESP_CAMERA_SUPPORTED
  cam_lock();
  esp_err_t err = esp_camera_deinit();
  cam_unlock();
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "esp_camera_deinit failed: %s", esp_err_to_name(err));
    return err;
  }
  ESP_LOGI(TAG, "camera deinitialized");
  return ESP_OK;
#else
  return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t app_camera_set_vflip(bool on) {
#if ESP_CAMERA_SUPPORTED
  if (s_cam_mtx == NULL) return ESP_ERR_INVALID_STATE;
  cam_lock();
  sensor_t *s = esp_camera_sensor_get();
  if (s == NULL) {
    cam_unlock();
    return ESP_ERR_INVALID_STATE;
  }
  if (s->set_vflip(s, on) != 0) {
    cam_unlock();
    ESP_LOGW(TAG, "set_vflip(%d) failed", (int)on);
    return ESP_FAIL;
  }
  s_vflip = on;
  cam_unlock();
  ESP_LOGW(TAG, "vertical flip set to %d from the web page (boot default %d)%s", (int)on, APP_CAMERA_VFLIP,
           on == APP_CAMERA_VFLIP ? "" : ": the model input now differs from the default orientation");
  return ESP_OK;
#else
  (void)on;
  return ESP_ERR_NOT_SUPPORTED;
#endif
}

bool app_camera_get_vflip(void) { return s_vflip; }

esp_err_t app_camera_set_hmirror(bool on) {
#if ESP_CAMERA_SUPPORTED
  if (s_cam_mtx == NULL) return ESP_ERR_INVALID_STATE;
  cam_lock();
  sensor_t *s = esp_camera_sensor_get();
  if (s == NULL) {
    cam_unlock();
    return ESP_ERR_INVALID_STATE;
  }
  if (s->set_hmirror(s, on) != 0) {
    cam_unlock();
    ESP_LOGW(TAG, "set_hmirror(%d) failed", (int)on);
    return ESP_FAIL;
  }
  s_hmirror = on;
  cam_unlock();
  ESP_LOGW(TAG, "horizontal mirror set to %d from the web page (boot default %d)%s", (int)on, APP_CAMERA_HMIRROR,
           on == APP_CAMERA_HMIRROR ? "" : ": the model input now differs from the default orientation");
  return ESP_OK;
#else
  (void)on;
  return ESP_ERR_NOT_SUPPORTED;
#endif
}

bool app_camera_get_hmirror(void) { return s_hmirror; }
