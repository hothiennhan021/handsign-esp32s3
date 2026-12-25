// Copyright 2020-2021 Espressif Systems (Shanghai) PTE LTD
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include "esp_check.h"
#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_cli.h"
#include "app_selftest.h"
#include "wifi_link.h"

static const char *TAG = "esp_cli";

// Command handlers print their result to the console (that is their output) and return
// 0 on success or a non-zero value on failure.

static int task_dump_cli_handler(int argc, char *argv[])
{
    UBaseType_t num_of_tasks = uxTaskGetNumberOfTasks();
    TaskStatus_t *task_array = calloc(num_of_tasks, sizeof(TaskStatus_t));
    printf("\n");
    if (task_array == NULL) {
        ESP_LOGE(TAG, "task-dump: out of memory for %u tasks", (unsigned) num_of_tasks);
        return 1;
    }
    num_of_tasks = uxTaskGetSystemState(task_array, num_of_tasks, NULL);
    if (num_of_tasks == 0) {
        ESP_LOGE(TAG, "task-dump: uxTaskGetSystemState returned no tasks");
        free(task_array);
        return 1;
    }
    printf("\tName\tNumber\tPriority\tStackWaterMark\n");
    for (UBaseType_t i = 0; i < num_of_tasks; i++) {
        printf("%16s\t%u\t%u\t%u\n",
               task_array[i].pcTaskName,
               (unsigned) task_array[i].xTaskNumber,
               (unsigned) task_array[i].uxCurrentPriority,
               (unsigned) task_array[i].usStackHighWaterMark);
    }
    free(task_array);
    return 0;
}

static int cpu_dump_cli_handler(int argc, char *argv[])
{
    printf("\n");
#ifndef CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    ESP_LOGW(TAG, "cpu-dump: enable Component config -> FreeRTOS -> Enable FreeRTOS to collect run time stats");
    return 1;
#else
    char *buf = calloc(1, 2 * 1024);
    if (buf == NULL) {
        ESP_LOGE(TAG, "cpu-dump: out of memory");
        return 1;
    }
    vTaskGetRunTimeStats(buf);
    printf("Run Time Stats:\n%s\n", buf);
    free(buf);
    return 0;
#endif
}

static int mem_dump_cli_handler(int argc, char *argv[])
{
    const size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    printf("\n");
    printf("\tDescription\tInternal\tSPIRAM\n");
    printf("Current Free Memory\t%u\t\t%u\n", (unsigned) free_internal, (unsigned) free_psram);
    printf("Largest Free Block\t%u\t\t%u\n",
           (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL),
           (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    printf("Min. Ever Free Size\t%u\t\t%u\n",
           (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL),
           (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
    return 0;
}

static int selftest_cli_handler(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    selftest_print();
    return 0;
}

static int wifi_info_cli_handler(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    wifi_link_sta_info_t sta;
    wifi_link_get_sta(&sta);
    printf("WIFI_INFO ap_ip=%s sta_state=%s sta_ip=%s ap_ssid=%s\tsta_ssid=%s\n",
           wifi_link_ip(),
           wifi_link_sta_state_str(sta.state),
           sta.ip[0] ? sta.ip : "-",
           wifi_link_ssid(),
           sta.ssid[0] ? sta.ssid : "-");
    return 0;
}

static int wifi_set_cli_handler(int argc, char *argv[])
{
    if (argc < 2 || argc > 3) {
        printf("WIFI_ERR usage: wifi-set <ssid> [password]\n");
        return 1;
    }
    const char *ssid = argv[1];
    const char *pass = (argc == 3) ? argv[2] : "";
    esp_err_t err = wifi_link_set_sta(ssid, pass);
    if (err != ESP_OK) {
        printf("WIFI_ERR %s\n", esp_err_to_name(err));
        return 1;
    }
    printf("WIFI_OK connecting ssid=%s\n", ssid);
    return 0;
}

static int wifi_clear_cli_handler(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    esp_err_t err = wifi_link_clear_sta();
    if (err != ESP_OK) {
        printf("WIFI_ERR %s\n", esp_err_to_name(err));
        return 1;
    }
    printf("WIFI_OK cleared\n");
    return 0;
}

static const esp_console_cmd_t diag_cmds[] = {
    {
        .command = "selftest",
        .help = "Print the startup self-test results",
        .func = selftest_cli_handler,
    },
    {
        .command = "mem-dump",
        .help = "Print free, largest and minimum-ever free heap (internal and SPIRAM)",
        .func = mem_dump_cli_handler,
    },
    {
        .command = "task-dump",
        .help = "Print FreeRTOS tasks with priority and stack high water mark",
        .func = task_dump_cli_handler,
    },
    {
        .command = "cpu-dump",
        .help = "Print FreeRTOS run time statistics",
        .func = cpu_dump_cli_handler,
    },
    {
        .command = "wifi-info",
        .help = "Print SoftAP and upstream STA Wi-Fi status (no passwords)",
        .func = wifi_info_cli_handler,
    },
    {
        .command = "wifi-set",
        .help = "Save upstream STA Wi-Fi to NVS and connect: wifi-set <ssid> [password]",
        .func = wifi_set_cli_handler,
    },
    {
        .command = "wifi-clear",
        .help = "Erase saved upstream STA Wi-Fi credentials from NVS",
        .func = wifi_clear_cli_handler,
    },
};

static esp_err_t esp_cli_register_cmds(void)
{
    const size_t cmds_num = sizeof(diag_cmds) / sizeof(diag_cmds[0]);
    for (size_t i = 0; i < cmds_num; i++) {
        esp_err_t err = esp_console_cmd_register(&diag_cmds[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "failed to register command '%s': %s", diag_cmds[i].command, esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

esp_err_t esp_cli_start(void)
{
    static bool cli_started = false;
    if (cli_started) {
        return ESP_OK;
    }

    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();

    ESP_RETURN_ON_ERROR(esp_console_register_help_command(), TAG, "failed to register help command");
    ESP_RETURN_ON_ERROR(esp_cli_register_cmds(), TAG, "failed to register diagnostic commands");
#if defined(CONFIG_ESP_CONSOLE_UART_DEFAULT) || defined(CONFIG_ESP_CONSOLE_UART_CUSTOM)
    esp_console_dev_uart_config_t hw_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_console_new_repl_uart(&hw_config, &repl_config, &repl), TAG, "failed to create UART console");

#elif defined(CONFIG_ESP_CONSOLE_USB_CDC)
    esp_console_dev_usb_cdc_config_t hw_config = ESP_CONSOLE_DEV_CDC_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_console_new_repl_usb_cdc(&hw_config, &repl_config, &repl), TAG, "failed to create USB CDC console");

#elif defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG)
    esp_console_dev_usb_serial_jtag_config_t hw_config = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_console_new_repl_usb_serial_jtag(&hw_config, &repl_config, &repl), TAG, "failed to create USB serial JTAG console");

#else
#error Unsupported console type
#endif
    ESP_RETURN_ON_ERROR(esp_console_start_repl(repl), TAG, "failed to start console REPL");
    cli_started = true;
    ESP_LOGI(TAG, "console started: commands help, selftest, mem-dump, task-dump, cpu-dump, wifi-info, wifi-set, wifi-clear");
    return ESP_OK;
}
