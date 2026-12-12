/**
 * @file pdm_gateway.c
 * @brief QNX 8.0 edge gateway for the TinyML predictive-maintenance node.
 *
 * Subscribes to the node's raw accelerometer windows (pdm/<node>/raw, format in
 * pdm_wire.h), runs the same feature extraction and NN/tree as the ESP32
 * (pdm_engine.c), and publishes:
 *   pdm/<node>/qnx/result   one JSON line per window (class, probabilities, timings)
 *   pdm/<node>/qnx/event    debounced fault / cleared events
 *   pdm/<node>/qnx/status   retained state + health; last will {"state":"offline"}
 *   pdm/<node>/qnx/metrics  every 10 s: counts and min/avg/max timings
 *
 * Threads (SCHED_FIFO when a priority is given; QNX default priority is 10):
 *   dsp  priority -r (default 30): features + models + health, fed by a bounded
 *        queue (oldest dropped when full). wake_us = window received -> picked up.
 *   net  priority -R (default 20): MQTT receive/publish, keep-alive, reconnect.
 *
 * MQTT (-q 1, default): fixed client id pdm-qnx-<node>, persistent session, raw
 * windows at QoS 1, so the broker holds windows that arrive while the gateway is
 * restarting. Needs a broker that honours QoS 1 (broker.emqx.io does; the public
 * broker.hivemq.com delivered QoS 1 subscriptions only intermittently in our
 * tests). -q 0: clean session, QoS 0, windows sent during a restart are lost.
 *
 * With -s (set by pdm_supervisor) it attaches to the shared memory in pdm_shm.h:
 * restores the engine state on start, publishes a snapshot after every window and
 * sends one heartbeat per thread.
 *
 * Usage: pdm_gateway -n <node_id> [-b broker] [-p port] [-q 0|1] [-r dsp_prio] [-R net_prio] [-s]
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "esp_timer.h"
#include "features.h"
#include "mqtt_lite.h"
#include "pdm_engine.h"
#include "pdm_shm.h"
#include "pdm_wire.h"

#define WIN_QUEUE_LEN   8
#define TX_QUEUE_LEN    32
#define TX_MSG_MAX      1024   /* longest message: metrics, ~600 B */
#define METRICS_PERIOD_MS 10000
#define STATUS_PERIOD_MS  30000

/* ------------------------------------------------------------------ queues */

typedef struct {
    uint32_t window_id;
    float lsb_per_g;
    int64_t rx_us;   /* when the net thread received it */
    int16_t counts[PDM_WIRE_N * PDM_WIRE_AXES];
} win_msg_t;

typedef struct {
    char topic[96];
    bool retain;
    int len;
    char payload[TX_MSG_MAX];
} tx_msg_t;

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_win_cv;   /* CLOCK_MONOTONIC, set up in main() */
static win_msg_t s_winq[WIN_QUEUE_LEN];
static int s_win_head, s_win_count;
static tx_msg_t s_txq[TX_QUEUE_LEN];
static int s_tx_head, s_tx_count;

/* ------------------------------------------------------------------ stats */

typedef struct {
    unsigned min, max, n;
    uint64_t sum;
} stat_t;

static void stat_add(stat_t *s, unsigned v)
{
    if (s->n == 0 || v < s->min) s->min = v;
    if (v > s->max) s->max = v;
    s->sum += v;
    s->n++;
}

static pdm_stat_t stat_summary(const stat_t *s)
{
    pdm_stat_t o = { s->n, s->n ? s->min : 0, s->n ? (unsigned)(s->sum / s->n) : 0, s->n ? s->max : 0 };
    return o;
}

typedef struct {
    uint32_t rx, bad, dropped, tx_dropped, reconnects;
    stat_t feat, nn, wake, proc;   /* per metrics period (reset after each report) */
} gw_stats_t;

/* All guarded by s_lock. */
static gw_stats_t s_stats;
static pdm_engine_state_t s_engine;
static pdm_snapshot_t s_snap;
static char s_state[12] = "waiting";   /* same size as pdm_snapshot_t.state */
static float s_health = 100.0f;

static pdm_shm_t *s_shm;   /* NULL when not supervised */
static int s_dsp_prio = 30, s_net_prio = 20;
static int s_qos = 1;   /* 1: persistent session + QoS 1 windows; 0: clean session, QoS 0 */
static volatile sig_atomic_t s_stop;
static char s_node[32];
static char s_t_raw[64], s_t_result[64], s_t_event[64], s_t_status[64], s_t_metrics[64];
static int64_t s_start_ms;

static void on_signal(int sig)
{
    (void)sig;
    s_stop = 1;
}

/* Queue a message for the net thread. Called with s_lock held. */
static void tx_push_locked(const char *topic, bool retain, const char *payload, int len)
{
    if (len <= 0 || len >= TX_MSG_MAX) {
        return;
    }
    if (s_tx_count == TX_QUEUE_LEN) {
        s_tx_head = (s_tx_head + 1) % TX_QUEUE_LEN;   /* drop the oldest */
        s_tx_count--;
        s_stats.tx_dropped++;
    }
    tx_msg_t *m = &s_txq[(s_tx_head + s_tx_count) % TX_QUEUE_LEN];
    snprintf(m->topic, sizeof(m->topic), "%s", topic);
    m->retain = retain;
    m->len = len;
    memcpy(m->payload, payload, (size_t)len);
    s_tx_count++;
}

static long epoch_now(void)
{
    time_t t = time(NULL);
    return t > 1600000000 ? (long)t : 0;   /* 0 = clock not set yet */
}

static int status_json(char *buf, size_t cap, const char *state, float health)
{
    return snprintf(buf, cap,
                    "{\"state\":\"%s\",\"health\":%.1f,\"ts\":%ld,\"uptime_s\":%" PRId64
                    ",\"source\":\"qnx-gateway\",\"os\":\"QNX 8.0\"}",
                    state, (double)health, epoch_now(), (mqtt_now_ms() - s_start_ms) / 1000);
}

/* Copy the shared counters into the snapshot and publish it. Called with s_lock held. */
static void snapshot_locked(void)
{
    if (s_shm == NULL) {
        return;
    }
    s_snap.engine = s_engine;
    s_snap.health = s_health;
    snprintf(s_snap.state, sizeof(s_snap.state), "%s", s_state);
    s_snap.rx = s_stats.rx;
    s_snap.bad = s_stats.bad;
    s_snap.dropped = s_stats.dropped;
    s_snap.reconnects = s_stats.reconnects;
    s_snap.dsp_prio = s_dsp_prio;
    s_snap.net_prio = s_net_prio;
    pdm_shm_publish(s_shm, &s_snap);
}

/* ------------------------------------------------------------------ dsp thread */

static void *dsp_thread(void *arg)
{
    (void)arg;
    static win_msg_t w;   /* one at a time: only this thread uses it */

    while (!s_stop) {
        pthread_mutex_lock(&s_lock);
        while (s_win_count == 0 && !s_stop) {
            if (s_shm) {
                s_shm->hb_dsp++;
            }
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_sec += 1;
            pthread_cond_timedwait(&s_win_cv, &s_lock, &ts);
        }
        if (s_stop) {
            pthread_mutex_unlock(&s_lock);
            break;
        }
        w = s_winq[s_win_head];
        s_win_head = (s_win_head + 1) % WIN_QUEUE_LEN;
        s_win_count--;
        pthread_mutex_unlock(&s_lock);
        const unsigned wake_us = (unsigned)(esp_timer_get_time() - w.rx_us);
        if (s_shm) {
            s_shm->hb_dsp++;
        }

        pdm_result_t r;
        const int step = pdm_engine_step(&s_engine, w.window_id, w.counts, PDM_WIRE_N, w.lsb_per_g, &r);
        if (step != 0) {
            pthread_mutex_lock(&s_lock);
            if (step < 0) {
                s_stats.bad++;
            }
            pthread_mutex_unlock(&s_lock);
            continue;   /* error, or a duplicate window (counted by the engine) */
        }
        const unsigned proc_us = (unsigned)(esp_timer_get_time() - w.rx_us);
        const char *cls = r.idle ? "idle" : inference_class_name(r.nn_class);
        const char *tree = r.idle ? "idle" : inference_class_name(r.tree_class);

        char buf[TX_MSG_MAX];
        int n = snprintf(buf, sizeof(buf),
                         "{\"window_id\":%" PRIu32 ",\"class\":\"%s\",\"tree\":\"%s\",\"idle\":%s,"
                         "\"p\":[%.3f,%.3f,%.3f],\"state\":\"%s\",\"health\":%.1f,"
                         "\"feat_us\":%u,\"nn_us\":%u,\"tree_us\":%u,\"wake_us\":%u,\"proc_us\":%u}",
                         r.window_id, cls, tree, r.idle ? "true" : "false",
                         (double)r.scores[0], (double)r.scores[1], (double)r.scores[2], r.state,
                         (double)r.health, r.feat_us, r.nn_us, r.tree_us, wake_us, proc_us);

        pthread_mutex_lock(&s_lock);
        tx_push_locked(s_t_result, false, buf, n);
        if (r.event != HEALTH_EVENT_NONE) {
            char ev[TX_MSG_MAX];
            int m = snprintf(ev, sizeof(ev),
                             "{\"event\":\"%s\",\"class\":\"%s\",\"confidence\":%.3f,\"health\":%.1f,"
                             "\"window_id\":%" PRIu32 ",\"ts\":%ld,\"source\":\"qnx-gateway\"}",
                             r.event == HEALTH_EVENT_FAULT ? "fault" : "cleared",
                             inference_class_name(r.event_class), (double)r.event_confidence,
                             (double)r.health, r.window_id, epoch_now());
            tx_push_locked(s_t_event, false, ev, m);
            printf("EVENT %s %s (window %" PRIu32 ", health %.1f)\n",
                   r.event == HEALTH_EVENT_FAULT ? "fault" : "cleared",
                   inference_class_name(r.event_class), r.window_id, (double)r.health);
        }
        if (strcmp(s_state, r.state) != 0) {
            snprintf(s_state, sizeof(s_state), "%s", r.state);
            char st[TX_MSG_MAX];
            tx_push_locked(s_t_status, true, st, status_json(st, sizeof(st), s_state, r.health));
        }
        s_health = r.health;
        stat_add(&s_stats.feat, r.feat_us);
        if (!r.idle) {
            stat_add(&s_stats.nn, r.nn_us);
        }
        stat_add(&s_stats.wake, wake_us);
        stat_add(&s_stats.proc, proc_us);

        s_snap.window_id = r.window_id;
        snprintf(s_snap.cls, sizeof(s_snap.cls), "%s", cls);
        snprintf(s_snap.tree, sizeof(s_snap.tree), "%s", tree);
        memcpy(s_snap.p, r.scores, sizeof(s_snap.p));
        if (wake_us > s_snap.wake_max_all_us) s_snap.wake_max_all_us = wake_us;
        if (proc_us > s_snap.proc_max_all_us) s_snap.proc_max_all_us = proc_us;
        snapshot_locked();
        pthread_mutex_unlock(&s_lock);
    }
    return NULL;
}

/* ------------------------------------------------------------------ net thread (main) */

static void on_mqtt_msg(void *ctx, const char *topic, const uint8_t *p, size_t len)
{
    (void)ctx;
    if (strcmp(topic, s_t_raw) != 0) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    pthread_mutex_lock(&s_lock);
    s_stats.rx++;
    if (len != PDM_WIRE_SIZE || memcmp(p, PDM_WIRE_MAGIC, 4) != 0 || p[4] != PDM_WIRE_VERSION ||
        p[5] != PDM_WIRE_AXES || pdm_rd16(p + 6) != PDM_WIRE_N || pdm_rd16(p + 12) == 0) {
        s_stats.bad++;
        pthread_mutex_unlock(&s_lock);
        return;
    }
    if (s_win_count == WIN_QUEUE_LEN) {
        s_win_head = (s_win_head + 1) % WIN_QUEUE_LEN;   /* drop the oldest, keep latency bounded */
        s_win_count--;
        s_stats.dropped++;
    }
    win_msg_t *w = &s_winq[(s_win_head + s_win_count) % WIN_QUEUE_LEN];
    w->window_id = pdm_rd32(p + 8);
    w->lsb_per_g = (float)pdm_rd16(p + 12);
    w->rx_us = now;
    const uint8_t *s = p + PDM_WIRE_HEADER;
    for (int i = 0; i < PDM_WIRE_N * PDM_WIRE_AXES; i++) {
        w->counts[i] = (int16_t)pdm_rd16(s + 2 * i);
    }
    s_win_count++;
    pthread_cond_signal(&s_win_cv);
    pthread_mutex_unlock(&s_lock);
}

static int stat_json(char *buf, size_t cap, const char *name, const stat_t *s)
{
    const pdm_stat_t o = stat_summary(s);
    return snprintf(buf, cap, "\"%s\":{\"n\":%u,\"min\":%u,\"avg\":%u,\"max\":%u}", name, o.n, o.min, o.avg,
                    o.max);
}

static void publish_metrics_locked(void)
{
    char f[96], nn[96], wk[96], pr[96], sup[160] = "", buf[TX_MSG_MAX];
    if (s_shm) {   /* supervisor's view: restarts and how fast the last one recovered */
        char reason[48];
        snprintf(reason, sizeof(reason), "%s", s_shm->last_death_reason);
        for (char *c = reason; *c; c++) {
            if (*c == '"' || *c == '\\') *c = '\'';
        }
        snprintf(sup, sizeof(sup), ",\"restarts\":%" PRIu32 ",\"recovery_ms\":%.1f,\"online_ms\":%.0f,\"last_failure\":\"%s\"",
                 s_shm->restarts, (double)s_shm->last_recovery_us / 1000.0, (double)s_shm->last_online_us / 1000.0,
                 reason);
    }
    stat_json(f, sizeof(f), "feat_us", &s_stats.feat);
    stat_json(nn, sizeof(nn), "nn_us", &s_stats.nn);
    stat_json(wk, sizeof(wk), "wake_us", &s_stats.wake);
    stat_json(pr, sizeof(pr), "proc_us", &s_stats.proc);
    int n = snprintf(buf, sizeof(buf),
                     "{\"uptime_s\":%" PRId64 ",\"rx\":%" PRIu32 ",\"windows\":%" PRIu32 ",\"idle\":%" PRIu32
                     ",\"gaps\":%" PRIu32 ",\"dup\":%" PRIu32 ",\"bad\":%" PRIu32 ",\"dropped\":%" PRIu32 ",\"tx_dropped\":%" PRIu32
                     ",\"faults\":%" PRIu32 ",\"reconnects\":%" PRIu32 ",\"dsp_prio\":%d,\"supervised\":%s%s,%s,%s,%s,%s}",
                     (mqtt_now_ms() - s_start_ms) / 1000, s_stats.rx, s_engine.windows, s_engine.idle,
                     s_engine.gaps, s_engine.duplicates, s_stats.bad, s_stats.dropped, s_stats.tx_dropped, s_engine.faults,
                     s_stats.reconnects, s_dsp_prio, s_shm ? "true" : "false", sup, f, nn, wk, pr);
    tx_push_locked(s_t_metrics, false, buf, n);
    printf("metrics: %.*s\n", n, buf);
    s_snap.feat_us = stat_summary(&s_stats.feat);
    s_snap.nn_us = stat_summary(&s_stats.nn);
    s_snap.wake_us = stat_summary(&s_stats.wake);
    s_snap.proc_us = stat_summary(&s_stats.proc);
    memset(&s_stats.feat, 0, sizeof(stat_t));
    memset(&s_stats.nn, 0, sizeof(stat_t));
    memset(&s_stats.wake, 0, sizeof(stat_t));
    memset(&s_stats.proc, 0, sizeof(stat_t));
    snapshot_locked();
}

static void set_connected(bool on)
{
    pthread_mutex_lock(&s_lock);
    s_snap.mqtt_connected = on;
    snapshot_locked();
    pthread_mutex_unlock(&s_lock);
}

static void net_heartbeat(void)
{
    if (s_shm) {
        s_shm->hb_net++;
    }
}

static bool s_restored;   /* engine state came from a previous worker */

/* Attach to the supervisor's shared memory and restore the engine state from it. */
static int attach_shm(void)
{
    int fd = shm_open(PDM_SHM_NAME, O_RDWR, 0);
    if (fd < 0) {
        perror("shm_open " PDM_SHM_NAME);
        return -1;
    }
    void *p = mmap(NULL, sizeof(pdm_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) {
        perror("mmap");
        return -1;
    }
    s_shm = p;
    if (s_shm->magic != PDM_SHM_MAGIC || s_shm->version != PDM_SHM_VERSION) {
        fprintf(stderr, "shared memory has the wrong layout\n");
        return -1;
    }
    pdm_snapshot_t prev;
    if (pdm_shm_read(s_shm, &prev)) {
        s_snap = prev;
        s_engine = prev.engine;
        snprintf(s_state, sizeof(s_state), "%s", prev.state);
        s_health = prev.health;
        s_snap.wake_max_all_us = s_snap.proc_max_all_us = 0;
        s_snap.mqtt_connected = false;   /* this process has not connected yet */
        s_restored = true;
        printf("restored engine state: state %s, health %.1f, %" PRIu32 " windows, %" PRIu32 " faults so far\n",
               s_state, (double)s_health, s_engine.windows, s_engine.faults);
    } else {
        printf("no previous engine state: starting fresh\n");
    }
    return 0;
}

/* SCHED_FIFO at prio (0 = leave the default policy). Returns the priority in effect. */
static int apply_prio(pthread_t t, int prio, const char *name)
{
    if (prio <= 0) {
        return 0;
    }
    struct sched_param sp = { .sched_priority = prio };
    int err = pthread_setschedparam(t, SCHED_FIFO, &sp);
    if (err != 0) {
        fprintf(stderr, "%s: SCHED_FIFO priority %d not allowed (%s); using the default\n", name, prio,
                strerror(err));
        return 0;
    }
    return prio;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s -n <node_id> [-b broker] [-p port] [-q 0|1] [-r dsp_prio] [-R net_prio] [-s]\n"
            "  node_id: the ESP32's MQTT id (12 hex digits, as in pdm/<id>/...)\n"
            "  -b:      broker host (default broker.emqx.io)\n"
            "  -q:      1 = persistent session, QoS 1 windows (default); 0 = clean session, QoS 0\n"
            "  -r/-R:   SCHED_FIFO priorities of the dsp/net threads (default 30/20, 0 = no RT)\n"
            "  -s:      supervised: use the shared memory of pdm_supervisor\n", prog);
}

int main(int argc, char **argv)
{
    const char *broker = "broker.emqx.io", *port = "1883";
    bool supervised = false;
    int opt;
    while ((opt = getopt(argc, argv, "n:b:p:q:r:R:sh")) != -1) {
        switch (opt) {
        case 'n': snprintf(s_node, sizeof(s_node), "%s", optarg); break;
        case 'b': broker = optarg; break;
        case 'p': port = optarg; break;
        case 'q': s_qos = atoi(optarg) == 0 ? 0 : 1; break;
        case 'r': s_dsp_prio = atoi(optarg); break;
        case 'R': s_net_prio = atoi(optarg); break;
        case 's': supervised = true; break;
        default: usage(argv[0]); return 2;
        }
    }
    if (s_node[0] == '\0') {
        usage(argv[0]);
        return 2;
    }
    snprintf(s_t_raw, sizeof(s_t_raw), "pdm/%s/raw", s_node);
    snprintf(s_t_result, sizeof(s_t_result), "pdm/%s/qnx/result", s_node);
    snprintf(s_t_event, sizeof(s_t_event), "pdm/%s/qnx/event", s_node);
    snprintf(s_t_status, sizeof(s_t_status), "pdm/%s/qnx/status", s_node);
    snprintf(s_t_metrics, sizeof(s_t_metrics), "pdm/%s/qnx/metrics", s_node);
    setvbuf(stdout, NULL, _IOLBF, 0);

    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (features_init() != ESP_OK || inference_init() != ESP_OK) {
        fprintf(stderr, "init failed\n");
        return 1;
    }
    s_start_ms = mqtt_now_ms();
    pdm_engine_init(&s_engine);
    if (supervised && attach_shm() != 0) {
        return 1;
    }

    /* Real-time: no page faults later (needs the mem-lock ability; root has it). */
    if (s_dsp_prio > 0 && mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        perror("mlockall (continuing without)");
    }

    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&s_win_cv, &ca);

    pthread_t dsp;
    if (pthread_create(&dsp, NULL, dsp_thread, NULL) != 0) {
        perror("pthread_create");
        return 1;
    }
    s_dsp_prio = apply_prio(dsp, s_dsp_prio, "dsp");
    s_net_prio = apply_prio(pthread_self(), s_net_prio, "net");
    printf("pdm_gateway pid %d: dsp thread %s %d, net thread %s %d%s\n", (int)getpid(),
           s_dsp_prio ? "SCHED_FIFO" : "default", s_dsp_prio, s_net_prio ? "SCHED_FIFO" : "default",
           s_net_prio, s_shm ? ", supervised" : "");

    if (s_shm) {
        pthread_mutex_lock(&s_lock);
        snapshot_locked();
        pthread_mutex_unlock(&s_lock);
        s_shm->worker_pid = getpid();
        __sync_synchronize();
        s_shm->worker_ready_us = esp_timer_get_time();
    }

    static mqtt_t mq;
    char client_id[48];
    /* Fixed client id + persistent session: while this process is down (crash,
     * restart) the broker queues the node's QoS 1 windows for it. */
    if (s_qos) {
        snprintf(client_id, sizeof(client_id), "pdm-qnx-%s", s_node);
    } else {
        snprintf(client_id, sizeof(client_id), "pdm-qnx-%s-%d", s_node, (int)getpid());
    }
    const char *will = "{\"state\":\"offline\",\"source\":\"qnx-gateway\"}";
    const mqtt_opts_t mo = { .host = broker, .port = port, .client_id = client_id, .keepalive_s = 30,
                             .will_topic = s_t_status, .will_msg = will, .will_retain = true,
                             .clean_session = (s_qos == 0) };
    int backoff_s = 1;
    bool first = true;

    /* Fresh start (not a crash restart): drop any old broker session first, so
     * windows queued long ago are not replayed as if they were live. */
    if (s_qos && !s_restored) {
        mqtt_opts_t clean = mo;
        clean.clean_session = true;
        clean.will_topic = NULL;
        if (mqtt_connect(&mq, &clean, NULL, NULL) == 0) {
            printf("fresh start: cleared any old broker session\n");
        }
        mqtt_close(&mq);
    }

    while (!s_stop) {
        net_heartbeat();
        printf("connecting to %s:%s as %s ...\n", broker, port, client_id);
        if (mqtt_connect(&mq, &mo, on_mqtt_msg, NULL) != 0 || mqtt_subscribe(&mq, s_t_raw, s_qos) != 0) {
            mqtt_close(&mq);
            fprintf(stderr, "connect failed, retry in %d s\n", backoff_s);
            for (int i = 0; i < backoff_s * 10 && !s_stop; i++) {
                net_heartbeat();
                usleep(100000);
            }
            backoff_s = backoff_s < 30 ? backoff_s * 2 : 30;
            continue;
        }
        backoff_s = 1;
        pthread_mutex_lock(&s_lock);
        if (!first) {
            s_stats.reconnects++;
        }
        first = false;
        char st[TX_MSG_MAX];
        tx_push_locked(s_t_status, true, st, status_json(st, sizeof(st), s_state, s_health));
        pthread_mutex_unlock(&s_lock);
        set_connected(true);
        if (s_shm && s_shm->worker_online_us == 0) {
            s_shm->worker_online_us = esp_timer_get_time();
        }
        printf("connected; subscribed to %s (QoS %d, %s session)\n", s_t_raw, s_qos,
               s_qos == 0 ? "clean" : mq.session_present ? "resumed" : "new");

        int64_t next_metrics = mqtt_now_ms() + METRICS_PERIOD_MS;
        int64_t next_status = mqtt_now_ms() + STATUS_PERIOD_MS;
        while (!s_stop) {
            net_heartbeat();
            if (mqtt_poll(&mq, 20) != 0) {
                fprintf(stderr, "connection lost\n");
                break;
            }
            const int64_t now = mqtt_now_ms();
            pthread_mutex_lock(&s_lock);
            if (now >= next_metrics) {
                publish_metrics_locked();
                next_metrics = now + METRICS_PERIOD_MS;
            }
            if (now >= next_status) {
                tx_push_locked(s_t_status, true, st, status_json(st, sizeof(st), s_state, s_health));
                next_status = now + STATUS_PERIOD_MS;
            }
            pthread_mutex_unlock(&s_lock);

            /* Drain the outgoing queue: copy one message out under the lock, send it
             * without the lock, so a slow network never blocks the dsp thread. */
            static tx_msg_t m;
            int failed = 0;
            for (;;) {
                pthread_mutex_lock(&s_lock);
                if (s_tx_count == 0) {
                    pthread_mutex_unlock(&s_lock);
                    break;
                }
                m = s_txq[s_tx_head];
                s_tx_head = (s_tx_head + 1) % TX_QUEUE_LEN;
                s_tx_count--;
                pthread_mutex_unlock(&s_lock);
                if (mqtt_publish(&mq, m.topic, m.payload, (size_t)m.len, m.retain) != 0) {
                    failed = 1;
                    break;
                }
            }
            if (failed) {
                fprintf(stderr, "publish failed\n");
                break;
            }
        }
        set_connected(false);
        if (s_stop) {
            char off[TX_MSG_MAX];
            int n = snprintf(off, sizeof(off), "%s", will);
            mqtt_publish(&mq, s_t_status, off, (size_t)n, true);   /* clean exit: same as the will */
        }
        mqtt_close(&mq);
    }

    pthread_cond_broadcast(&s_win_cv);
    pthread_join(dsp, NULL);
    printf("stopped\n");
    return 0;
}
