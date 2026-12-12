/**
 * @file pdm_shm.h
 * @brief Shared memory between pdm_supervisor and the pdm_gateway worker.
 *
 * The supervisor creates /pdm_shm, starts the worker, serves /dev/pdm from it and
 * restarts the worker if it dies or stops sending heartbeats. The worker restores
 * its engine state (health score, debounce run, counters) from here on start-up,
 * so a crash does not reset the machine's health history.
 *
 * Crash consistency: the worker is the only writer. It writes a complete snapshot
 * into the slot that is NOT active, then flips `active`. If it is killed in the
 * middle of a write, `active` still points at the previous complete snapshot.
 * Each slot also has a sequence number (odd while being written) so readers never
 * use a half-written slot.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include "pdm_engine.h"

#define PDM_SHM_NAME     "/pdm_shm"
#define PDM_SHM_MAGIC    0x50444D31u   /* "PDM1" */
#define PDM_SHM_VERSION  2

typedef struct {
    unsigned n, min, avg, max;
} pdm_stat_t;

/* Everything the worker publishes about itself; copied as one unit. */
typedef struct {
    pdm_engine_state_t engine;   /* restored by a restarted worker */
    /* last window */
    uint32_t window_id;
    char cls[12], tree[12], state[12];
    float p[3];
    float health;
    /* timings of the last metrics period (10 s) */
    pdm_stat_t feat_us, nn_us, wake_us, proc_us;
    unsigned wake_max_all_us, proc_max_all_us;   /* since this worker started */
    /* link */
    bool mqtt_connected;
    uint32_t rx, bad, dropped, reconnects;
    int dsp_prio, net_prio;
} pdm_snapshot_t;

typedef struct {
    uint32_t magic, version;
    /* written by the worker */
    volatile uint32_t hb_net, hb_dsp;    /* heartbeats, one per thread */
    volatile pid_t worker_pid;
    volatile int64_t worker_ready_us;    /* CLOCK_MONOTONIC us: engine restored, threads running */
    volatile int64_t worker_online_us;   /* CLOCK_MONOTONIC us: MQTT connected and subscribed */
    volatile uint32_t active;            /* 0 or 1: slot with the latest complete snapshot */
    volatile uint32_t seq[2];
    pdm_snapshot_t slot[2];
    /* written by the supervisor */
    volatile uint32_t restarts;
    volatile int64_t last_death_us;      /* when the supervisor saw the last worker die */
    volatile int64_t last_recovery_us;   /* death -> new worker ready, in us */
    volatile int64_t last_online_us;     /* death -> new worker back on MQTT, in us */
    char last_death_reason[48];
} pdm_shm_t;

/* Writer (worker only). */
static inline void pdm_shm_publish(pdm_shm_t *m, const pdm_snapshot_t *s)
{
    const uint32_t next = m->active ^ 1u;
    m->seq[next]++;                       /* odd: being written */
    __sync_synchronize();
    memcpy(&m->slot[next], s, sizeof(*s));
    __sync_synchronize();
    m->seq[next]++;                       /* even: complete */
    __sync_synchronize();
    m->active = next;
}

/* Reader. Returns false if no complete snapshot could be read. */
static inline bool pdm_shm_read(const pdm_shm_t *m, pdm_snapshot_t *out)
{
    for (int tries = 0; tries < 8; tries++) {
        const uint32_t a = m->active & 1u;
        const uint32_t s0 = m->seq[a];
        __sync_synchronize();
        if (s0 & 1u) {
            continue;
        }
        memcpy(out, (const void *)&m->slot[a], sizeof(*out));
        __sync_synchronize();
        if (m->seq[a] == s0 && s0 != 0) {
            return true;
        }
    }
    return false;
}
