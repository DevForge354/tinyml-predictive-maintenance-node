/**
 * @file features.h
 * @brief Feature extraction from one 256 x 3 accelerometer window.
 *
 * C port of ml/features.py. The formulas, order and float32 arithmetic must match
 * the Python training code, or on-device accuracy drops. features_selftest()
 * checks this against ml/out/test_vectors.h on the device.
 *
 * Output: 59 features.
 *   0..41   per axis (ax, ay, az; 14 each): rms, p2p, crest, kurtosis, skewness,
 *           band_0..7 (power in 62.5 Hz bands), dom_freq_hz
 *   42..58  orientation-independent, from the spectrum summed over the 3 axes:
 *           total_power_log10, band_share_0..7, harmonic shares at
 *           0.5/1/1.5/2/3 x f0 (f0 = peak in 50-120 Hz), broadband_share,
 *           max kurtosis, max crest
 *
 * Not thread-safe: uses static work buffers. Call it from one task only (the dsp task,
 * or the self-test before the pipeline starts).
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FEATURES_WINDOW_SIZE  256
#define FEATURES_NUM_AXES     3
#define FEATURES_NUM          59
#define FEATURES_MAX          64
#define FEATURES_IDX_TOTAL_POWER 42   // ori_total_power_log10

typedef struct {
    float values[FEATURES_MAX];
    int count;
} feature_vector_t;

/** Build the FFT tables. Call once at boot, before features_compute(). */
esp_err_t features_init(void);

/**
 * Compute all 59 features of one window.
 * @param win  n x 3 samples in g, columns ax, ay, az
 * @param n    must be FEATURES_WINDOW_SIZE
 */
esp_err_t features_compute(const float win[][FEATURES_NUM_AXES], int n, feature_vector_t *out);

/**
 * Pick the features the exported model uses (g_model_feature_indices in
 * ml/out/norm_params.h) and standardise them: (x - mean) / std.
 * @param out_len  capacity of out; must be >= features_model_input_len()
 */
esp_err_t features_model_input(const feature_vector_t *in, float *out, int out_len);

/** Number of model inputs (MODEL_NUM_FEATURES). */
int features_model_input_len(void);

/**
 * Run the 10 Python reference windows (ml/out/test_vectors.h) through
 * features_compute() and compare every feature. Logs the result.
 * @return true if all features match within tolerance
 */
bool features_selftest(void);

#ifdef __cplusplus
}
#endif
