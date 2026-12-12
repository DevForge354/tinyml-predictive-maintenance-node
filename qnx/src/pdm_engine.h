/**
 * @file pdm_engine.h
 * @brief Per-window decision logic of the QNX gateway: features -> idle gate ->
 *        NN + tree -> spin-up guard -> health score and debounced fault events.
 *
 * Same rules as the ESP32's dsp task (components/pipeline/pipeline.c):
 *  - idle (ori_total_power_log10 < 2.5): not classified, fault run reset,
 *    state "idle" after HEALTH_DEBOUNCE idle windows;
 *  - the first SPINUP_WINDOWS windows after idle are classified but do not move the
 *    health score or raise events (the propeller still looks "loose");
 *  - health = EMA of 100 * P(normal); FAULT/CLEARED after 3 identical windows.
 *
 * All state lives in pdm_engine_state_t: plain data, no pointers, so it can be
 * copied into shared memory and survive a restart of the worker process.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "inference.h"

#define PDM_SPINUP_WINDOWS 8

typedef struct {
    health_tracker_t health;
    int idle_run;
    int spinup_left;
    bool have_last_id;
    uint32_t last_window_id;
    /* counters */
    uint32_t windows;      /* windows processed */
    uint32_t idle;         /* of which idle */
    uint32_t gaps;         /* windows missing according to window_id */
    uint32_t duplicates;   /* repeated window_id (QoS 1 redelivery), ignored */
    uint32_t faults;       /* FAULT events raised */
} pdm_engine_state_t;

typedef struct {
    uint32_t window_id;
    bool idle;
    fault_class_t nn_class;
    fault_class_t tree_class;
    float scores[FAULT_CLASS_COUNT];   /* NN probabilities (0 when idle) */
    const char *state;                 /* "normal" | "imbalance" | "loose" | "idle" */
    float health;
    health_event_t event;
    fault_class_t event_class;
    float event_confidence;
    unsigned feat_us, nn_us, tree_us;
} pdm_result_t;

void pdm_engine_init(pdm_engine_state_t *s);

/**
 * Process one window of int16 accelerometer counts (n x 3 interleaved).
 * @return 0 on success, 1 if window_id is a repeat (<= the last one and < 16 behind; QoS 1 redelivery:
 *         ignored, nothing in *out), -1 if features could not be computed
 */
int pdm_engine_step(pdm_engine_state_t *s, uint32_t window_id, const int16_t *counts,
                    int n, float lsb_per_g, pdm_result_t *out);
