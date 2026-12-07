/**
 * @file inference_selftest.c
 * @brief On-device check that both classifiers reproduce the Python results.
 *
 * For the 10 reference windows in ml/out/test_vectors.h:
 *  1. Model only: the Python features -> C standardise/quantise -> TFLM. The raw
 *     int8 outputs must equal Python's TFLite interpreter (+-1 LSB allowed) and the
 *     class must match. The C tree on the same features must match sklearn.
 *  2. End to end: raw window -> C features -> both models; classes must match.
 * Also measures each model's latency.
 */
#include <inttypes.h>
#include <stdlib.h>
#include "esp_log.h"
#include "inference.h"
#include "test_vectors.h"   // ml/out
#include "tree_model.h"     // ml/out: g_tree_expected_pred

static const char *TAG = "inference_test";

_Static_assert(TEST_NUM_CLASSES == FAULT_CLASS_COUNT, "class count mismatch");
_Static_assert(TEST_NUM_VECTORS == 10, "tree expectations are exported for 10 vectors");

typedef struct {
    unsigned min, max, sum, n;
} lat_t;

static void lat_add(lat_t *l, unsigned us)
{
    if (l->n == 0 || us < l->min) l->min = us;
    if (us > l->max) l->max = us;
    l->sum += us;
    l->n++;
}

bool inference_selftest(void)
{
    static feature_vector_t fv;
    inference_result_t r;
    int fails = 0;
    int raw_off_by_one = 0;
    lat_t lat_nn = { 0 }, lat_tree = { 0 };

    if (inference_init() != ESP_OK || features_init() != ESP_OK) {
        ESP_LOGE(TAG, "init failed");
        return false;
    }

    for (int v = 0; v < TEST_NUM_VECTORS; v++) {
        /* 1. Model only, on the Python features */
        for (int j = 0; j < FEATURES_NUM; j++) {
            fv.values[j] = g_test_features[v][j];
        }
        fv.count = FEATURES_NUM;

        if (inference_run_model(MODEL_NN, &fv, &r) != ESP_OK) {
            ESP_LOGE(TAG, "vector %d: NN run failed", v);
            return false;
        }
        lat_add(&lat_nn, r.latency_us);
        for (int c = 0; c < FAULT_CLASS_COUNT; c++) {
            int d = abs((int)r.raw[c] - (int)g_test_expected_raw_int8[v][c]);
            if (d > 1) {
                ESP_LOGE(TAG, "vector %d class %d: raw int8 C=%d Python=%d", v, c, r.raw[c],
                         g_test_expected_raw_int8[v][c]);
                fails++;
            } else if (d == 1) {
                raw_off_by_one++;
            }
        }
        if ((int)r.predicted != g_test_expected_pred_int8[v]) {
            ESP_LOGE(TAG, "vector %d: NN class C=%d Python=%d", v, r.predicted,
                     g_test_expected_pred_int8[v]);
            fails++;
        }

        inference_run_model(MODEL_TREE, &fv, &r);
        lat_add(&lat_tree, r.latency_us);
        if ((int)r.predicted != g_tree_expected_pred[v]) {
            ESP_LOGE(TAG, "vector %d: tree class C=%d sklearn=%d", v, r.predicted,
                     g_tree_expected_pred[v]);
            fails++;
        }

        /* 2. End to end, from the raw window */
        if (features_compute(g_test_windows[v], TEST_WINDOW_SIZE, &fv) != ESP_OK) {
            ESP_LOGE(TAG, "vector %d: features_compute failed", v);
            return false;
        }
        inference_run_model(MODEL_NN, &fv, &r);
        if ((int)r.predicted != g_test_expected_pred_int8[v]) {
            ESP_LOGE(TAG, "vector %d: end-to-end NN class C=%d Python=%d", v, r.predicted,
                     g_test_expected_pred_int8[v]);
            fails++;
        }
        inference_run_model(MODEL_TREE, &fv, &r);
        if ((int)r.predicted != g_tree_expected_pred[v]) {
            ESP_LOGE(TAG, "vector %d: end-to-end tree class C=%d sklearn=%d", v, r.predicted,
                     g_tree_expected_pred[v]);
            fails++;
        }
    }

    if (fails == 0) {
        ESP_LOGI(TAG, "PASS: NN raw int8 outputs %d/%d exact (%d off by 1 LSB), classes 10/10; "
                 "tree 10/10; end to end from raw windows: NN 10/10, tree 10/10",
                 3 * TEST_NUM_VECTORS - raw_off_by_one, 3 * TEST_NUM_VECTORS, raw_off_by_one);
    } else {
        ESP_LOGE(TAG, "FAIL: %d mismatches", fails);
    }
    ESP_LOGI(TAG, "latency over %u runs: NN min=%u avg=%u max=%u us; tree min=%u avg=%u max=%u us",
             lat_nn.n, lat_nn.min, lat_nn.sum / lat_nn.n, lat_nn.max,
             lat_tree.min, lat_tree.sum / lat_tree.n, lat_tree.max);
    return fails == 0;
}
