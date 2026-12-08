/**
 * @file inference.h
 * @brief On-device fault classifier: int8 NN (TensorFlow Lite Micro) and the
 *        baseline decision tree (Model A), plus health score and fault events.
 *
 * Both models use the 17 orientation-independent features selected in
 * ml/out/norm_params.h. The NN gets them standardised and int8-quantised; the tree
 * compares the raw values with its thresholds (ml/out/tree_model.h).
 *
 * Not thread-safe: call inference_run*() from one task only (the dsp task, or the
 * self-test before the pipeline starts).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "features.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FAULT_NORMAL = 0,
    FAULT_IMBALANCE,
    FAULT_LOOSE,
    FAULT_CLASS_COUNT
} fault_class_t;

typedef enum {
    MODEL_NN = 0,     // int8 dense network, TensorFlow Lite Micro
    MODEL_TREE,       // decision tree (Model A), pure C
} model_kind_t;

typedef struct {
    fault_class_t predicted;
    float scores[FAULT_CLASS_COUNT];   // NN: dequantised softmax; tree: 1 for the leaf's class
    int8_t raw[FAULT_CLASS_COUNT];     // NN only: raw int8 outputs (for the self-test)
    unsigned latency_us;               // model only (features excluded)
} inference_result_t;

/** Memory figures measured by inference_init(). */
typedef struct {
    unsigned model_bytes;        // .tflite flatbuffer in flash
    unsigned arena_bytes;        // static tensor arena size
    unsigned arena_used_bytes;   // what TFLM actually used (arena_used_bytes())
} inference_info_t;

/** Load the NN, allocate tensors, log the memory figures. Call once. */
esp_err_t inference_init(void);

/** Run one model on a 59-feature vector. */
esp_err_t inference_run_model(model_kind_t model, const feature_vector_t *f, inference_result_t *out);

/** Run the model selected in menuconfig (PROJECT_MODEL_NN / PROJECT_MODEL_TREE). */
esp_err_t inference_run(const feature_vector_t *f, inference_result_t *out);

/**
 * True when the motor is not running: total vibration power (feature 42,
 * ori_total_power_log10) below MODEL_IDLE_POWER_LOG10 from ml/out/norm_params.h.
 * The models were never trained on a stopped motor, so such windows are reported
 * as "idle" and not classified (otherwise a stopped fan reads as "loose").
 */
bool inference_is_idle(const feature_vector_t *f);

/** The model selected in menuconfig. */
model_kind_t inference_primary_model(void);

const char *inference_class_name(fault_class_t c);
const char *inference_model_name(model_kind_t m);
void inference_get_info(inference_info_t *out);

/* ------------------------------------------------------------------ health
 * health_score = 100 * P(normal), smoothed with an exponential moving average
 * (alpha = 2 / (8 + 1), i.e. roughly the last 8 windows; ~2 s at 256 ms per
 * window). The first window initialises the average.
 *
 * Fault events are debounced: a FAULT event fires when the same non-normal
 * class is predicted in HEALTH_DEBOUNCE (3) consecutive windows and differs from
 * the currently reported state. CLEARED fires after 3 consecutive "normal"
 * windows while a fault is reported. One noisy window therefore never raises
 * or clears an alarm.
 */
#define HEALTH_EMA_WINDOWS  8
#define HEALTH_DEBOUNCE     3

typedef enum {
    HEALTH_EVENT_NONE = 0,
    HEALTH_EVENT_FAULT,      // new fault state (see health_tracker_t.reported)
    HEALTH_EVENT_CLEARED,    // back to normal
} health_event_t;

typedef struct {
    bool started;
    float score;                 // 0 (faulty) .. 100 (healthy)
    fault_class_t run_class;     // class of the current run of identical predictions
    int run_len;
    fault_class_t reported;      // state last reported by an event (starts normal)
} health_tracker_t;

void health_init(health_tracker_t *h);

/** Forget the current run of identical predictions (call on idle windows), so a
 *  run cannot continue across a motor stop. Keeps the score and reported state. */
void health_reset_run(health_tracker_t *h);
health_event_t health_update(health_tracker_t *h, const inference_result_t *r);

/**
 * Self-test with ml/out/test_vectors.h: both models on the Python features and,
 * end to end, on the C features of the raw windows. Logs the result.
 * @return true if every prediction (and the NN's raw int8 outputs) match Python
 */
bool inference_selftest(void);

#ifdef __cplusplus
}
#endif
