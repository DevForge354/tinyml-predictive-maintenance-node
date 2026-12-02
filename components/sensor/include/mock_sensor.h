/**
 * @file mock_sensor.h
 * @brief Synthetic fan-vibration source for testing the pipeline without hardware.
 *
 * Each mode follows the textbook vibration signature of that fault, so the
 * classes are separable for the same reasons real ones are:
 *
 *  NORMAL    : small 1X (rotation frequency) + weak 2X, gravity on Z, noise.
 *  IMBALANCE : 1X amplitude about 4x higher, radial (X/Y), phase-locked to rotation.
 *              Imbalance is a once-per-revolution force, so it shows almost entirely at 1X.
 *  LOOSE     : rich harmonics (2X, 3X, 4X), a 0.5X sub-harmonic, and a decaying
 *              high-frequency "rattle" impact once per revolution, mostly on Z.
 *
 * The rotation speed drifts slowly (+-2 %) so a model cannot just memorise one
 * exact frequency. THIS DATA IS SIMULATED: it is tagged "mock" on every DATA
 * line and must never be mixed with real recordings.
 */
#pragma once

#include "esp_err.h"
#include "sensor.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MOCK_MODE_NORMAL = 0,
    MOCK_MODE_IMBALANCE,
    MOCK_MODE_LOOSE,
} mock_mode_t;

/**
 * @param sample_rate_hz Rate at which mock_sensor_read_accel() will be called.
 * @param rotation_hz    Nominal fan rotation frequency (the 1X component).
 * @param noise_mg       Peak amplitude of the uniform noise, in milli-g.
 */
esp_err_t mock_sensor_init(int sample_rate_hz, int rotation_hz, int noise_mg);

esp_err_t mock_sensor_read_accel(float *ax, float *ay, float *az);

void mock_sensor_set_mode(mock_mode_t mode);

mock_mode_t mock_sensor_get_mode(void);

void mock_sensor_get_diag(sensor_diag_t *out);

#ifdef __cplusplus
}
#endif
