/**
 * @file inference.cc
 * @brief int8 NN with TensorFlow Lite Micro, baseline decision tree, health score.
 *
 * Quantisation matches ml/train.py's eval_tflite_int8() exactly:
 *   q = clip(round_half_even(x_std / in_scale + in_zp), -128, 127)
 *   p = (q_out - out_zp) * out_scale
 * x_std / in_scale is computed in double (Python divides a float32 by a float64).
 */
#include "inference.h"

#include <math.h>
#include <new>
#include <string.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/schema/schema_generated.h"

#include "model_data.h"    // ml/out: g_model_data, g_model_data_len
#include "norm_params.h"   // ml/out: MODEL_NUM_FEATURES (tree input count)
#include "tree_model.h"    // ml/out: Model A node arrays

static const char *TAG = "inference";

#ifndef MODEL_IDLE_POWER_LOG10
#error "ml/out/norm_params.h has no MODEL_IDLE_POWER_LOG10: re-run ml/train.py"
#endif

/* Arena: arena_used_bytes() measured on the ESP32 is 1,100 B for this model
 * (logged at boot). 2 KB = used + ~85 % margin, room for a slightly larger
 * retrained model; inference_init() fails loudly if it is ever too small. */
#define ARENA_BYTES  2048
alignas(16) static uint8_t s_arena[ARENA_BYTES];

static tflite::MicroMutableOpResolver<2> s_resolver;   // only the ops this model uses
alignas(tflite::MicroInterpreter) static uint8_t s_interp_mem[sizeof(tflite::MicroInterpreter)];
static tflite::MicroInterpreter *s_interp;
static TfLiteTensor *s_in;
static TfLiteTensor *s_out;
static inference_info_t s_info;

static const char *const CLASS_NAMES[FAULT_CLASS_COUNT] = { "normal", "imbalance", "loose" };

const char *inference_class_name(fault_class_t c)
{
    return (c >= 0 && c < FAULT_CLASS_COUNT) ? CLASS_NAMES[c] : "?";
}

const char *inference_model_name(model_kind_t m)
{
    return m == MODEL_TREE ? "tree" : "nn";
}

bool inference_is_idle(const feature_vector_t *f)
{
    return f->values[FEATURES_IDX_TOTAL_POWER] < MODEL_IDLE_POWER_LOG10;
}

model_kind_t inference_primary_model(void)
{
#if CONFIG_PROJECT_MODEL_TREE
    return MODEL_TREE;
#else
    return MODEL_NN;
#endif
}

void inference_get_info(inference_info_t *out)
{
    if (out) {
        *out = s_info;
    }
}

esp_err_t inference_init(void)
{
    if (s_interp != nullptr) {
        return ESP_OK;
    }
    const tflite::Model *model = tflite::GetModel(g_model_data);
    if (model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGE(TAG, "model schema %lu, TFLM expects %d", (unsigned long)model->version(),
                 TFLITE_SCHEMA_VERSION);
        return ESP_ERR_INVALID_VERSION;
    }
    if (s_resolver.AddFullyConnected() != kTfLiteOk || s_resolver.AddSoftmax() != kTfLiteOk) {
        return ESP_FAIL;
    }

    s_interp = new (s_interp_mem) tflite::MicroInterpreter(model, s_resolver, s_arena, ARENA_BYTES);
    if (s_interp->AllocateTensors() != kTfLiteOk) {
        ESP_LOGE(TAG, "AllocateTensors failed: arena of %d B too small?", ARENA_BYTES);
        s_interp = nullptr;
        return ESP_ERR_NO_MEM;
    }
    s_in = s_interp->input(0);
    s_out = s_interp->output(0);
    if (s_in->type != kTfLiteInt8 || s_out->type != kTfLiteInt8 ||
        s_in->dims->data[s_in->dims->size - 1] != MODEL_NUM_FEATURES ||
        s_out->dims->data[s_out->dims->size - 1] != FAULT_CLASS_COUNT) {
        ESP_LOGE(TAG, "unexpected model input/output shape or type");
        s_interp = nullptr;
        return ESP_ERR_INVALID_STATE;
    }

    s_info.model_bytes = g_model_data_len;
    s_info.arena_bytes = ARENA_BYTES;
    s_info.arena_used_bytes = (unsigned)s_interp->arena_used_bytes();
    ESP_LOGI(TAG, "NN ready: model %u B (flash), arena %u B used of %u B, input scale=%g zp=%d, "
             "output scale=%g zp=%d; tree: %d nodes",
             s_info.model_bytes, s_info.arena_used_bytes, s_info.arena_bytes,
             (double)s_in->params.scale, (int)s_in->params.zero_point,
             (double)s_out->params.scale, (int)s_out->params.zero_point, TREE_NUM_NODES);
    return ESP_OK;
}

static esp_err_t run_nn(const float *x, inference_result_t *out)
{
    if (s_interp == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    const double in_scale = s_in->params.scale;
    const int in_zp = s_in->params.zero_point;
    for (int i = 0; i < MODEL_NUM_FEATURES; i++) {
        double q = rint((double)x[i] / in_scale + in_zp);   // rint: half to even, like np.round
        if (q < -128.0) q = -128.0;
        if (q > 127.0) q = 127.0;
        s_in->data.int8[i] = (int8_t)q;
    }
    if (s_interp->Invoke() != kTfLiteOk) {
        return ESP_FAIL;
    }
    const float out_scale = s_out->params.scale;
    const int out_zp = s_out->params.zero_point;
    int best = 0;
    for (int c = 0; c < FAULT_CLASS_COUNT; c++) {
        out->raw[c] = s_out->data.int8[c];
        out->scores[c] = (float)(out->raw[c] - out_zp) * out_scale;
        if (out->scores[c] > out->scores[best]) {
            best = c;   // strict '>' keeps the lowest index on ties, like np.argmax
        }
    }
    out->predicted = (fault_class_t)best;
    return ESP_OK;
}

/* sklearn semantics: the float32 feature is compared with the float64 threshold. */
static esp_err_t run_tree(const feature_vector_t *f, inference_result_t *out)
{
    int node = 0;
    while (g_tree_left[node] >= 0) {
        const float x = f->values[g_model_feature_indices[g_tree_feature[node]]];
        node = ((double)x <= g_tree_threshold[node]) ? g_tree_left[node] : g_tree_right[node];
    }
    out->predicted = (fault_class_t)g_tree_class[node];
    for (int c = 0; c < FAULT_CLASS_COUNT; c++) {
        out->scores[c] = (c == (int)out->predicted) ? 1.0f : 0.0f;
        out->raw[c] = 0;
    }
    return ESP_OK;
}

esp_err_t inference_run_model(model_kind_t model, const feature_vector_t *f, inference_result_t *out)
{
    if (f == nullptr || out == nullptr || f->count != FEATURES_NUM) {
        return ESP_ERR_INVALID_ARG;
    }
    const int64_t t0 = esp_timer_get_time();
    esp_err_t err;
    if (model == MODEL_TREE) {
        err = run_tree(f, out);
    } else {
        float x[MODEL_NUM_FEATURES];
        err = features_model_input(f, x, MODEL_NUM_FEATURES);
        if (err == ESP_OK) {
            err = run_nn(x, out);
        }
    }
    out->latency_us = (unsigned)(esp_timer_get_time() - t0);
    return err;
}

esp_err_t inference_run(const feature_vector_t *f, inference_result_t *out)
{
    return inference_run_model(inference_primary_model(), f, out);
}

/* ------------------------------------------------------------------ health */

void health_init(health_tracker_t *h)
{
    memset(h, 0, sizeof(*h));
    h->score = 100.0f;
    h->run_class = FAULT_NORMAL;
    h->reported = FAULT_NORMAL;
}

void health_reset_run(health_tracker_t *h)
{
    h->run_len = 0;
}

health_event_t health_update(health_tracker_t *h, const inference_result_t *r)
{
    const float alpha = 2.0f / (HEALTH_EMA_WINDOWS + 1);
    const float p_normal = 100.0f * r->scores[FAULT_NORMAL];
    if (!h->started) {
        h->score = p_normal;
        h->started = true;
    } else {
        h->score += alpha * (p_normal - h->score);
    }

    if (r->predicted == h->run_class) {
        h->run_len++;
    } else {
        h->run_class = r->predicted;
        h->run_len = 1;
    }
    if (h->run_len >= HEALTH_DEBOUNCE && h->run_class != h->reported) {
        h->reported = h->run_class;
        return h->reported == FAULT_NORMAL ? HEALTH_EVENT_CLEARED : HEALTH_EVENT_FAULT;
    }
    return HEALTH_EVENT_NONE;
}
