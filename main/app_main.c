/**
 * @file app_main.c
 * @brief Entry point: set up the console, bring up the sensor, start the pipeline.
 */
#include <inttypes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "sensor.h"
#include "pipeline.h"
#include "features.h"
#include "inference.h"
#include "uplink.h"
#include "esp_heap_caps.h"

static const char *TAG = "app";

/* By default the ESP-IDF console writes by busy-waiting on the 128-byte UART
 * FIFO, so the printing task spins for the whole ~60 ms a DATA line takes.
 * Installing the UART driver makes stdout copy into a ring buffer and return;
 * the ISR drains it. The RX buffer feeds the runtime command console task. */
#define CONSOLE_TX_BUF  (16 * 1024)
#define CONSOLE_RX_BUF  512

/* Low-priority console task on core 0: never preempts windowing (prio 5) or the
 * 1 kHz sampler (core 1, prio 22). 4 KB matches the other tasks for ESP_LOGI. */
#define CONSOLE_PRIO    2
#define CONSOLE_CORE    0
#define CONSOLE_STACK   4096
#define CONSOLE_CMD_MAX 128

static bool s_uart_driver_ok;
static char s_cmd_buf[CONSOLE_CMD_MAX];

/* Metrics for the uplink, from the pipeline counters. */
static void fill_metrics(uplink_metrics_t *m)
{
    pipeline_status_t st;
    pipeline_get_status(&st);
    m->slots = st.slots;
    m->windows = st.windows;
    m->dropped = st.dropped;
    m->overruns = st.overruns;
    m->read_errors = st.read_errors;
    m->sensor_down = st.sensor_down;
    m->idle = st.idle;
    m->feat_avg_us = st.feat_avg_us;
    m->infer_avg_us = st.infer_avg_us;
}

static void console_init(void)
{
#if CONFIG_ESP_CONSOLE_UART
    const uart_port_t port = CONFIG_ESP_CONSOLE_UART_NUM;
    esp_err_t err = uart_driver_install(port, CONSOLE_RX_BUF, CONSOLE_TX_BUF, 0, NULL, 0);
    if (err == ESP_OK) {
        uart_vfs_dev_use_driver(port);
        s_uart_driver_ok = true;
    } else {
        // Not fatal: output still works, just in the slower blocking mode.
        ESP_LOGW(TAG, "UART driver install failed (%s), console stays in polling mode",
                 esp_err_to_name(err));
    }
#endif
}

#if CONFIG_ESP_CONSOLE_UART
static void handle_console_line(char *line)
{
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t')) {
        line[--len] = '\0';
    }
    if (len == 0) {
        return;
    }

    if (strcmp(line, "help") == 0) {
        ESP_LOGI("console", "Commands: label <normal|imbalance|loose> | status | uplink | wifi <on|off> | help");
    } else if (strcmp(line, "status") == 0) {
        pipeline_status_t st;
        pipeline_get_status(&st);
        ESP_LOGI("console", "status: label=%s src=%s rate=%dHz window=%d "
                 "windows=%" PRIu32 " discarded=%" PRIu32 " gap_samples=%" PRIu32
                 " dropped=%" PRIu32 " overruns=%" PRIu32
                 " read_err=%" PRIu32 " down=%" PRIu32,
                 st.label, sensor_backend_name(),
                 CONFIG_PROJECT_SAMPLE_RATE_HZ, CONFIG_PROJECT_WINDOW_SIZE,
                 st.windows, st.discarded, st.gap_samples,
                 st.dropped, st.overruns, st.read_errors, st.sensor_down);
    } else if (strcmp(line, "uplink") == 0) {
        uplink_log_status();
    } else if (strcmp(line, "wifi on") == 0 || strcmp(line, "wifi off") == 0) {
        if (uplink_wifi_set(line[6] == 'n') != ESP_OK) {
            ESP_LOGW("console", "uplink not running (no SSID configured?)");
        }
    } else if (strncmp(line, "label", 5) == 0 &&
               (line[5] == '\0' || line[5] == ' ' || line[5] == '\t')) {
        const char *arg = line + 5;
        while (*arg == ' ' || *arg == '\t') {
            arg++;
        }
        if (*arg == '\0') {
            ESP_LOGW("console", "Usage: label normal|imbalance|loose (current: %s)",
                     pipeline_label());
        } else if (pipeline_set_label(arg) != ESP_OK) {
            ESP_LOGW("console", "Invalid label '%s'. Use: normal, imbalance, or loose", arg);
        }
    } else {
        ESP_LOGW("console", "Unknown command '%s'. Type 'help'.", line);
    }
}

static void console_task(void *arg)
{
    size_t pos = 0;
    bool overflow = false;

    ESP_LOGI("console", "Ready (type 'help' for commands)");

    for (;;) {
        uint8_t ch;
        int n = uart_read_bytes(CONFIG_ESP_CONSOLE_UART_NUM, &ch, 1, pdMS_TO_TICKS(200));
        if (n <= 0) {
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            if (overflow) {
                ESP_LOGW("console", "Command too long (max %d chars), ignored",
                         CONSOLE_CMD_MAX - 1);
                overflow = false;
            } else if (pos > 0) {
                s_cmd_buf[pos] = '\0';
                handle_console_line(s_cmd_buf);
            }
            pos = 0;
            continue;
        }
        if (ch == '\b' || ch == 0x7F) {
            if (pos > 0) {
                pos--;
            }
            continue;
        }
        if (overflow) {
            continue;
        }
        if (pos < sizeof(s_cmd_buf) - 1) {
            s_cmd_buf[pos++] = (char)ch;
        } else {
            overflow = true;
        }
    }
}
#endif

void app_main(void)
{
    console_init();

    ESP_LOGI(TAG, "TinyML predictive maintenance node");
    ESP_LOGI(TAG, "Sensor=%s, rate=%d Hz, window=%d, label=%s",
             sensor_backend_name(), CONFIG_PROJECT_SAMPLE_RATE_HZ,
             CONFIG_PROJECT_WINDOW_SIZE, pipeline_label());
    if (sensor_is_simulated()) {
        ESP_LOGW(TAG, "MOCK SENSOR: all output is simulated, not a hardware measurement");
    }

#if CONFIG_PROJECT_FEATURES_SELFTEST
    // Prove on this chip that the C features equal the Python training features.
    // A failure is logged loudly but does not stop the node.
    if (!features_selftest()) {
        ESP_LOGE(TAG, "Feature self-test FAILED: on-device features differ from ml/features.py");
    }
#endif
#if CONFIG_PROJECT_INFERENCE_SELFTEST
    if (!inference_selftest()) {
        ESP_LOGE(TAG, "Inference self-test FAILED: on-device predictions differ from Python");
    }
#endif

    // Don't reboot-loop and don't require RESET: keep retrying (sensor_init is
    // safe to call again) and print the reason, so fixing the wiring is enough.
    esp_err_t err;
    while ((err = sensor_init()) != ESP_OK) {
        ESP_LOGE(TAG, "Sensor init failed: %s. Check the wiring; retrying in 3 s.",
                 esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(3000));
    }

    err = pipeline_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Pipeline start failed: %s", esp_err_to_name(err));
        abort();
    }

#if CONFIG_ESP_CONSOLE_UART
    if (s_uart_driver_ok) {
        TaskHandle_t console_handle = NULL;
        if (xTaskCreatePinnedToCore(console_task, "console", CONSOLE_STACK, NULL,
                                    CONSOLE_PRIO, &console_handle, CONSOLE_CORE) == pdPASS) {
            pipeline_set_console_task(console_handle);
        } else {
            ESP_LOGW(TAG, "Failed to create console task");
        }
    }
#endif

    // Wi-Fi + MQTT (core 0, low priority). Not fatal: the node classifies without it.
    uplink_set_metrics_source(fill_metrics);
    err = uplink_start();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Uplink start failed: %s (continuing without it)", esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "Free heap after init: %u B (minimum so far %u B)",
             (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size());

}
