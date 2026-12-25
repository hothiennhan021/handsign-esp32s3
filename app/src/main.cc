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

#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_core.h"
#include "esp_cli.h"

static const char *TAG = "main";

static void app_task(void *arg) {
  esp_err_t err = app_init();
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "application init finished with errors: %s", esp_err_to_name(err));
  } else {
    ESP_LOGI(TAG, "application init complete");
  }

  err = esp_cli_start();
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "serial console unavailable: %s", esp_err_to_name(err));
  }

  while (true) {
    app_loop();
  }
}

extern "C" void app_main(void) {
  ESP_LOGI(TAG, "hand sign recognition firmware starting (ESP-IDF %s)", esp_get_idf_version());
  // Core 1, next to the camera: inference keeps the CPU busy for tens of ms per frame and must
  // never preempt the audio task (core 0, see app_io.c), or the speech stutters.
  // 8 KB stack for text assembly and web state updates.
  if (xTaskCreatePinnedToCore(app_task, "app_task", 8 * 1024, NULL, 8, NULL, 1) != pdPASS) {
    ESP_LOGE(TAG, "failed to create the application task, out of memory");
    return;
  }
  vTaskDelete(NULL);
}
