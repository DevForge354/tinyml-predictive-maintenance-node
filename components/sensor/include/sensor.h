/**
 * @file sensor.h
 * @brief Common accelerometer interface used by the rest of the firmware.
 *
 * The backend (real MPU6050 or synthetic mock) is chosen at build time with
 * CONFIG_PROJECT_USE_MOCK_SENSOR. Callers never need to know which one runs.
 *
 * Threading: sensor_read_accel() and sensor_recover() must be called from a
 * single task (the sampler). sensor_get_diag() may be called from any task; the
 * counters are monotonic 32-bit values, so reads are atomic on the ESP32.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Diagnostic counters, cumulative since boot. */
typedef struct {
    uint32_t i2c_errors;   ///< failed bus transfers (always 0 for mock)
    uint32_t duplicates;   ///< reading identical to the previous one (sensor not yet updated)
    uint32_t saturated;    ///< samples with any axis at +-full scale
    uint32_t stuck_events; ///< times the output was frozen long enough to declare a fault
    uint32_t recoveries;   ///< successful re-initialisations after a fault
    uint32_t spurious;     ///< data-ready pulses with no new sample behind them (noise on INT)
} sensor_diag_t;

/** Initialise the selected sensor backend. Call once before sensor_read_accel(). */
esp_err_t sensor_init(void);

/**
 * Read one accelerometer sample.
 * @param[out] ax,ay,az Acceleration in g (1 g = 9.81 m/s^2).
 * @return ESP_OK, an I2C error, ESP_ERR_INVALID_RESPONSE if the output is frozen, or
 *         ESP_ERR_NOT_FINISHED (data-ready sampling only) if the sensor has no new sample:
 *         the pulse that woke the caller was noise, not a sample. Skip it.
 */
esp_err_t sensor_read_accel(float *ax, float *ay, float *az);

/** Try to bring a failed sensor back (bus reset + re-configure). Blocks for about 150 ms. */
esp_err_t sensor_recover(void);

void sensor_get_diag(sensor_diag_t *out);

/** Backend name, written into every DATA line: "mpu6050" or "mock". */
const char *sensor_backend_name(void);

/** True when the data is synthetic. */
bool sensor_is_simulated(void);

/**
 * Notify the sensor backend of the active recording label ("normal", "imbalance", "loose").
 * In mock mode this updates the simulated fault pattern; on real hardware it is a no-op.
 */
void sensor_notify_label(const char *label);

/** Output resolution in LSB per g. Both backends report on the MPU6050 +-4 g scale. */
#define SENSOR_LSB_PER_G 8192

#ifdef __cplusplus
}
#endif
