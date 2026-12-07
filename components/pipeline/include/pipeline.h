/**
 * @file pipeline.h
 * @brief Fixed-rate sampling plus windowing, built on FreeRTOS.
 *
 *   esp_timer (1 kHz) --notify--> sampler task --queue--> window task --> UART (driver, TX ring buffer)
 *
 * DATA line format, version 2 (one line per window):
 *
 *   DATA,2,<source>,<label>,<window_id>,<first_seq>,<n>,<t_first_us>,<t_last_us>,<lsb_per_g>,
 *        ax0,ay0,az0,...,ax(n-1),ay(n-1),az(n-1),*<CRC32 hex>
 *
 *   source     "mock" (simulated) or "mpu6050" (real sensor)
 *   first_seq  sample sequence number of sample 0. Every window is gap-free:
 *              sample i has seq first_seq + i. A window that would contain a
 *              gap is discarded and counted, never printed.
 *   t_*_us     esp_timer timestamps (us since boot) of the first and last sample,
 *              captured just before each sensor read
 *   values     raw signed counts, g = count / lsb_per_g (8192 at +-4 g)
 *   CRC32      standard CRC-32 (zlib.crc32) of every byte before ",*"
 */
#pragma once

#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Snapshot of pipeline counters for status reporting. */
typedef struct {
    const char *label;
    uint32_t windows;
    uint32_t discarded;
    uint32_t gap_samples;
    uint32_t dropped;
    uint32_t overruns;
    uint32_t read_errors;
    uint32_t sensor_down;
    uint32_t slots;          // sample slots since boot (for the measured rate)
    uint32_t idle;           // windows with the motor not running
    uint32_t feat_avg_us;    // last block of 100 windows (or so far)
    uint32_t infer_avg_us;
} pipeline_status_t;

/** Create the queue and tasks and start the sample timer. sensor_init() must succeed first. */
esp_err_t pipeline_start(void);

/** Label currently written on DATA lines ("normal", "imbalance" or "loose"). Thread-safe. */
const char *pipeline_label(void);

/**
 * Switch the runtime recording label ("normal", "imbalance", or "loose").
 * Thread-safe; notifies the sensor backend (updating mock mode if active) and
 * causes the window task to discard any partial window so labels never mix.
 */
esp_err_t pipeline_set_label(const char *label);

/** Register the console task handle so its stack high-water mark appears in health logs. */
void pipeline_set_console_task(TaskHandle_t task);

/** Copy current pipeline status and counters in a thread-safe manner. */
void pipeline_get_status(pipeline_status_t *out);

#ifdef __cplusplus
}
#endif
