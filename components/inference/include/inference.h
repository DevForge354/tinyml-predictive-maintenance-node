/**
 * @file inference.h
 * @brief (Week 3) On-device fault classifier.
 *
 * TODO:
 *  - Option A: small dense NN with TensorFlow Lite Micro (espressif/esp-tflite-micro).
 *  - Option B: baseline thresholds or a decision tree exported to C.
 *  - Measure and log: inference time (us), model flash size, tensor arena size.
 */
#pragma once

typedef enum {
    FAULT_NORMAL = 0,
    FAULT_IMBALANCE,
    FAULT_LOOSE,
    FAULT_CLASS_COUNT
} fault_class_t;

typedef struct {
    fault_class_t predicted;
    float scores[FAULT_CLASS_COUNT];
    float health_score;   // 0 (failed) .. 100 (healthy)
    unsigned latency_us;
} inference_result_t;
