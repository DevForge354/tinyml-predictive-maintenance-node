/**
 * @file features_selftest.c
 * @brief On-device check that features_compute() matches ml/features.py.
 *
 * Runs the 10 real windows stored in ml/out/test_vectors.h (exported by
 * ml/test_vectors.py) and compares all 59 features with the Python values.
 *
 * Tolerance per feature: |c - py| <= 1e-3 * |py| + atol, with
 *   atol = 1e-5 * (that axis' total band power) for the band-power features, and
 *   atol = 1e-5 for everything else (features that are near 0, e.g. skewness).
 * A PC simulation of this code's float32 arithmetic stayed below 3 % of this
 * tolerance, so a failure means a real formula mismatch, not rounding.
 */
#include <inttypes.h>
#include <math.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "features.h"
#include "test_vectors.h"   // ml/out

static const char *TAG = "features_test";

#define PER_AXIS 14

_Static_assert(TEST_NUM_EXTRACTED_FEATURES == FEATURES_NUM, "test vectors have a different feature count");
_Static_assert(TEST_WINDOW_SIZE == FEATURES_WINDOW_SIZE, "test vectors have a different window size");

static bool is_band_power(int j)
{
    return j < 3 * PER_AXIS && (j % PER_AXIS) >= 5 && (j % PER_AXIS) <= 12;
}

bool features_selftest(void)
{
    static feature_vector_t fv;   // static: keeps 256 B off the caller's stack
    int failures = 0;
    float worst_ratio = 0.0f;     // largest |error| / tolerance seen
    int worst_vec = -1, worst_feat = -1;
    int64_t t_min = INT64_MAX, t_max = 0, t_sum = 0;

    if (features_init() != ESP_OK) {
        ESP_LOGE(TAG, "features_init failed");
        return false;
    }

    for (int v = 0; v < TEST_NUM_VECTORS; v++) {
        int64_t t0 = esp_timer_get_time();
        esp_err_t err = features_compute(g_test_windows[v], TEST_WINDOW_SIZE, &fv);
        int64_t dt = esp_timer_get_time() - t0;
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "vector %d: features_compute failed (%s)", v, esp_err_to_name(err));
            return false;
        }
        if (dt < t_min) t_min = dt;
        if (dt > t_max) t_max = dt;
        t_sum += dt;

        const float *py = g_test_features[v];
        for (int j = 0; j < FEATURES_NUM; j++) {
            float atol = 1e-5f;
            if (is_band_power(j)) {
                const int base = (j / PER_AXIS) * PER_AXIS + 5;
                float band_total = 0.0f;
                for (int b = 0; b < 8; b++) {
                    band_total += py[base + b];
                }
                atol = 1e-5f * band_total;
            }
            const float tol = 1e-3f * fabsf(py[j]) + atol;
            const float err_abs = fabsf(fv.values[j] - py[j]);
            const float ratio = err_abs / tol;
            if (!(ratio <= 1.0f)) {   // also catches NaN
                if (failures < 10) {
                    ESP_LOGE(TAG, "vector %d feature %d: C=%.9g Python=%.9g (error %.3g, tol %.3g)",
                             v, j, fv.values[j], py[j], err_abs, tol);
                }
                failures++;
            }
            if (ratio > worst_ratio) {
                worst_ratio = ratio;
                worst_vec = v;
                worst_feat = j;
            }
        }
    }

    const int total = TEST_NUM_VECTORS * FEATURES_NUM;
    if (failures == 0) {
        ESP_LOGI(TAG, "PASS: %d/%d features match Python (worst: vector %d feature %d at %.1f%% of tolerance)",
                 total, total, worst_vec, worst_feat, worst_ratio * 100.0f);
    } else {
        ESP_LOGE(TAG, "FAIL: %d of %d features outside tolerance", failures, total);
    }
    ESP_LOGI(TAG, "features_compute time over %d windows: min=%" PRId64 " avg=%" PRId64 " max=%" PRId64 " us",
             TEST_NUM_VECTORS, t_min, t_sum / TEST_NUM_VECTORS, t_max);
    return failures == 0;
}
