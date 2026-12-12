/**
 * @file pdm_engine.c
 * @brief See pdm_engine.h. Mirrors the dsp task in components/pipeline/pipeline.c.
 */
#include "pdm_engine.h"

#include <string.h>
#include "esp_timer.h"
#include "features.h"

void pdm_engine_init(pdm_engine_state_t *s)
{
    memset(s, 0, sizeof(*s));
    health_init(&s->health);
}

int pdm_engine_step(pdm_engine_state_t *s, uint32_t window_id, const int16_t *counts,
                    int n, float lsb_per_g, pdm_result_t *out)
{
    static float win[FEATURES_WINDOW_SIZE][FEATURES_NUM_AXES];
    static feature_vector_t fv;

    if (n != FEATURES_WINDOW_SIZE || lsb_per_g <= 0.0f) {
        return -1;
    }
    for (int i = 0; i < n; i++) {
        for (int c = 0; c < FEATURES_NUM_AXES; c++) {
            win[i][c] = (float)counts[i * FEATURES_NUM_AXES + c] / lsb_per_g;
        }
    }

    /* QoS 1 can redeliver a window (late PUBACK, reconnect): anything up to 16
     * behind the last one is a repeat. A bigger step back = the node rebooted. */
    if (s->have_last_id && window_id <= s->last_window_id && s->last_window_id - window_id < 16) {
        s->duplicates++;
        return 1;
    }
    if (s->have_last_id && window_id > s->last_window_id + 1) {
        s->gaps += window_id - s->last_window_id - 1;
    }
    s->have_last_id = true;
    s->last_window_id = window_id;

    memset(out, 0, sizeof(*out));
    out->window_id = window_id;

    int64_t t0 = esp_timer_get_time();
    if (features_compute((const float (*)[FEATURES_NUM_AXES])win, n, &fv) != ESP_OK) {
        return -1;
    }
    out->feat_us = (unsigned)(esp_timer_get_time() - t0);
    s->windows++;

    if (inference_is_idle(&fv)) {
        s->idle++;
        s->idle_run++;
        health_reset_run(&s->health);   /* a fault run must not continue across a stop */
        s->spinup_left = PDM_SPINUP_WINDOWS;
        out->idle = true;
        out->nn_class = out->tree_class = FAULT_NORMAL;
        out->state = s->idle_run >= HEALTH_DEBOUNCE ? "idle" : inference_class_name(s->health.reported);
        out->health = s->health.score;
        return 0;
    }
    s->idle_run = 0;

    inference_result_t nn, tree;
    if (inference_run_model(MODEL_NN, &fv, &nn) != ESP_OK ||
        inference_run_model(MODEL_TREE, &fv, &tree) != ESP_OK) {
        return -1;
    }
    out->nn_class = nn.predicted;
    out->tree_class = tree.predicted;
    out->nn_us = nn.latency_us;
    out->tree_us = tree.latency_us;
    memcpy(out->scores, nn.scores, sizeof(out->scores));

    health_event_t ev = HEALTH_EVENT_NONE;
    if (s->spinup_left > 0) {
        s->spinup_left--;
    } else {
        ev = health_update(&s->health, &nn);
    }
    if (ev == HEALTH_EVENT_FAULT) {
        s->faults++;
    }
    out->event = ev;
    out->event_class = s->health.reported;
    out->event_confidence = nn.scores[s->health.reported];
    out->state = inference_class_name(s->health.reported);
    out->health = s->health.score;
    return 0;
}
