/**
 * @file inference_qnx.c
 * @brief components/inference/include/inference.h implemented without TensorFlow
 *        Lite Micro, for the QNX gateway.
 *
 * NN: the three int8 FULLY_CONNECTED layers of model_int8.tflite (weights exported
 * by ml/export_nn_c.py into ml/out/nn_weights.h), evaluated with TFLite's integer
 * requantisation (QuantizeMultiplier / MultiplyByQuantizedMultiplier, per-channel
 * weight scales). SOFTMAX is computed in float on the dequantised logits and
 * re-quantised to the model's output scale; components/inference/inference_selftest.c
 * (compiled unchanged) checks the raw int8 outputs against Python within 1 LSB.
 *
 * Tree, idle gate and health tracker: same code as components/inference/inference.cc.
 */
#include "inference.h"

#include <math.h>
#include <stdint.h>
#include <string.h>
#include "esp_timer.h"

#include "nn_weights.h"    // ml/out (ml/export_nn_c.py)
#include "norm_params.h"   // ml/out
#include "tree_model.h"    // ml/out

_Static_assert(NN_L0_IN == MODEL_NUM_FEATURES, "NN input size != model feature count");
_Static_assert(NN_L2_OUT == FAULT_CLASS_COUNT, "NN output size != class count");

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
    return MODEL_NN;
}

/* ------------------------------------------------------- TFLite integer maths */

static void quantize_multiplier(double m, int32_t *q, int *shift)
{
    if (m == 0.0) {
        *q = 0;
        *shift = 0;
        return;
    }
    const double frac = frexp(m, shift);
    int64_t qf = (int64_t)round(frac * (double)(1LL << 31));
    if (qf == (1LL << 31)) {
        qf /= 2;
        ++*shift;
    }
    if (*shift < -31) {
        *shift = 0;
        qf = 0;
    }
    *q = (int32_t)qf;
}

static int32_t sat_rounding_doubling_high_mul(int32_t a, int32_t b)
{
    if (a == INT32_MIN && b == INT32_MIN) {
        return INT32_MAX;
    }
    const int64_t ab = (int64_t)a * (int64_t)b;
    const int64_t nudge = ab >= 0 ? (1LL << 30) : (1 - (1LL << 30));
    return (int32_t)((ab + nudge) / (1LL << 31));
}

static int32_t rounding_divide_by_pot(int32_t x, int exponent)
{
    const int32_t mask = (int32_t)((1LL << exponent) - 1);
    const int32_t remainder = x & mask;
    const int32_t threshold = (mask >> 1) + (x < 0 ? 1 : 0);
    return (x >> exponent) + (remainder > threshold ? 1 : 0);
}

static int32_t multiply_by_quantized_multiplier(int32_t x, int32_t q, int shift)
{
    const int left = shift > 0 ? shift : 0;
    const int right = shift > 0 ? 0 : -shift;
    return rounding_divide_by_pot(sat_rounding_doubling_high_mul(x * (1 << left), q), right);
}

static void fc_layer(const int8_t *x, int n_in, int in_zp, float in_scale,
                     const int8_t *w, const int32_t *b, const float *w_scale,
                     int8_t *y, int n_out, int out_zp, float out_scale, int relu)
{
    const int act_min = relu ? (out_zp > -128 ? out_zp : -128) : -128;
    for (int o = 0; o < n_out; o++) {
        int32_t acc = b[o];
        for (int i = 0; i < n_in; i++) {
            acc += (int32_t)w[o * n_in + i] * ((int32_t)x[i] - in_zp);
        }
        int32_t q;
        int shift;
        quantize_multiplier((double)in_scale * (double)w_scale[o] / (double)out_scale, &q, &shift);
        int32_t v = multiply_by_quantized_multiplier(acc, q, shift) + out_zp;
        if (v < act_min) v = act_min;
        if (v > 127) v = 127;
        y[o] = (int8_t)v;
    }
}

esp_err_t inference_init(void)
{
    return ESP_OK;
}

void inference_get_info(inference_info_t *out)
{
    if (out) {
        out->model_bytes = sizeof(g_nn_l0_w) + sizeof(g_nn_l0_b) + sizeof(g_nn_l1_w) + sizeof(g_nn_l1_b) +
                           sizeof(g_nn_l2_w) + sizeof(g_nn_l2_b);
        out->arena_bytes = 0;
        out->arena_used_bytes = 0;
    }
}

static esp_err_t run_nn(const float *x, inference_result_t *out)
{
    int8_t q_in[NN_L0_IN], h0[NN_L0_OUT], h1[NN_L1_OUT], logits[NN_L2_OUT];
    for (int i = 0; i < NN_L0_IN; i++) {
        double q = rint((double)x[i] / (double)NN_INPUT_SCALE + NN_INPUT_ZP);   // half to even, like np.round
        if (q < -128.0) q = -128.0;
        if (q > 127.0) q = 127.0;
        q_in[i] = (int8_t)q;
    }
    fc_layer(q_in, NN_L0_IN, NN_L0_IN_ZP, NN_L0_IN_SCALE, g_nn_l0_w, g_nn_l0_b, g_nn_l0_wscale,
             h0, NN_L0_OUT, NN_L0_OUT_ZP, NN_L0_OUT_SCALE, NN_L0_RELU);
    fc_layer(h0, NN_L1_IN, NN_L1_IN_ZP, NN_L1_IN_SCALE, g_nn_l1_w, g_nn_l1_b, g_nn_l1_wscale,
             h1, NN_L1_OUT, NN_L1_OUT_ZP, NN_L1_OUT_SCALE, NN_L1_RELU);
    fc_layer(h1, NN_L2_IN, NN_L2_IN_ZP, NN_L2_IN_SCALE, g_nn_l2_w, g_nn_l2_b, g_nn_l2_wscale,
             logits, NN_L2_OUT, NN_L2_OUT_ZP, NN_L2_OUT_SCALE, NN_L2_RELU);

    /* Softmax on the dequantised logits, re-quantised to the output tensor. */
    int max_q = logits[0];
    for (int c = 1; c < FAULT_CLASS_COUNT; c++) {
        if (logits[c] > max_q) max_q = logits[c];
    }
    double e[FAULT_CLASS_COUNT], sum = 0.0;
    for (int c = 0; c < FAULT_CLASS_COUNT; c++) {
        e[c] = exp((double)NN_LOGIT_SCALE * (double)(logits[c] - max_q));
        sum += e[c];
    }
    int best = 0;
    for (int c = 0; c < FAULT_CLASS_COUNT; c++) {
        long q = lround(e[c] / sum / (double)NN_OUTPUT_SCALE) + NN_OUTPUT_ZP;
        if (q < -128) q = -128;
        if (q > 127) q = 127;
        out->raw[c] = (int8_t)q;
        out->scores[c] = (float)(out->raw[c] - NN_OUTPUT_ZP) * NN_OUTPUT_SCALE;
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
    if (f == NULL || out == NULL || f->count != FEATURES_NUM) {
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

/* ------------------------------------------------------------------ health
 * Identical to components/inference/inference.cc. */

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
