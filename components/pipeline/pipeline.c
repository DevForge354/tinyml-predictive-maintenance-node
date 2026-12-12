/**
 * @file pipeline.c
 * @brief Sampling task, window collector and performance reporting.
 *
 * Timing design
 *  - A 1 ms periodic esp_timer (hardware-backed, us resolution) only gives a
 *    task notification. The I2C read happens in the sampler task, never in timer
 *    context. (vTaskDelayUntil is tied to the 1 ms RTOS tick, so tick slip would
 *    show up directly as sampling jitter.)
 *  - The notification is a counter. If the sampler wakes with count > 1, it
 *    missed slots ("overruns"). The sequence number skips ahead so the loss is
 *    visible downstream.
 *
 * Decoupling acquisition from logging
 *  - The sampler runs on core 1 at high priority and never blocks on anything
 *    except the timer and the I2C transfer (queue send uses timeout 0).
 *  - The window task (core 1, low priority) does the slow work: formatting,
 *    CRC and UART output. If it falls behind, samples are dropped at the queue
 *    and counted. The sampler itself never stalls.
 *
 * Shared counters live in one struct guarded by a spinlock (the two tasks run
 * on different cores, so a plain volatile read-modify-write could lose updates).
 *
 * Feature extraction (dsp task)
 *  - The window task fills one of two static window buffers. When a window is
 *    complete it passes the buffer's index to the dsp task (queue of indices)
 *    and continues in the other buffer: no copy, no waiting on DSP.
 *  - The dsp task (core 1, below the window task's priority) copies the window
 *    out, returns the buffer at once, then runs features_compute().
 *  - If the dsp task still holds the other buffer when the next window is done,
 *    that window is not analysed (counted as feat_skip); collection never waits.
 */
#include "pipeline.h"

#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sensor.h"
#include "features.h"
#include "inference.h"
#include "uplink.h"
#include "esp_task_wdt.h"
#include "driver/uart.h"

/* Tick source. With the real sensor and CONFIG_PROJECT_SAMPLING_DRDY, the
 * sensor's data-ready pulse (INT pin) wakes the sampler, so every read gets a
 * fresh sample (no duplicates from two unsynchronised 1 kHz clocks). Otherwise
 * a 1 ms esp_timer does. Everything downstream is identical. */
#if !CONFIG_PROJECT_USE_MOCK_SENSOR && CONFIG_PROJECT_SAMPLING_DRDY
#define USE_DRDY 1
#include "driver/gpio.h"
#else
#define USE_DRDY 0
#endif

static const char *TAG = "pipeline";

#define SAMPLE_RATE_HZ   CONFIG_PROJECT_SAMPLE_RATE_HZ
#define WINDOW_SIZE      CONFIG_PROJECT_WINDOW_SIZE
#define PERIOD_US        (1000000 / SAMPLE_RATE_HZ)

/* With the UART driver's 16 KB TX buffer, a window print normally returns
 * immediately. Two windows of queue still cover a full buffer stall
 * (~60 ms per window at 921600 baud). 512 x 24 B = 12 KB of RAM. */
#define QUEUE_LEN        (2 * WINDOW_SIZE)

#define SAMPLER_PRIO     (configMAX_PRIORITIES - 3)
#define WINDOW_PRIO      5
/* Core split: core 1 = acquisition + ML (sampler, window, dsp); core 0 = Wi-Fi,
 * lwIP, MQTT, uplink, console. Measured: with the window task on core 0, each Wi-Fi
 * connection attempt (WPA2 key derivation, ~0.6 s of CPU in the priority-23 Wi-Fi
 * task) starved it and ~595 samples were dropped at the queue. The sampler needs
 * very little CPU, so core 1 has room for both. */
#define SAMPLER_CORE     1
#define WINDOW_CORE      1
#define SAMPLER_STACK    4096
#define WINDOW_STACK     4096

#define DSP_PRIO         4   // below the window task (5): DSP never delays window collection
#define DSP_CORE         1
#define DSP_STACK        4096   // snprintf of floats + TFLM Invoke
#define SPINUP_WINDOWS   8   // ~2 s after idle -> running: no health/event updates
#define FEAT_BLOCK       100 // feat_us min/avg/max are reported over blocks of this many windows

#if CONFIG_PROJECT_STREAM_RAW
#define STREAM_RAW 1
#else
#define STREAM_RAW 0
#endif

#if WINDOW_SIZE != FEATURES_WINDOW_SIZE
#error "Feature extraction (and the model) expect CONFIG_PROJECT_WINDOW_SIZE = 256"
#endif

/* Sensor fault handling */
#define MAX_CONSEC_ERRORS   20                 // 20 ms of failed reads -> declare the sensor down
#define RECOVERY_RETRY_US   (1000 * 1000)      // one recovery attempt per second while down

static const char *const LABEL_NAMES[] = { "normal", "imbalance", "loose" };

#if CONFIG_PROJECT_LABEL_IMBALANCE
#define DEFAULT_LABEL_IDX 1
#elif CONFIG_PROJECT_LABEL_LOOSE
#define DEFAULT_LABEL_IDX 2
#else
#define DEFAULT_LABEL_IDX 0
#endif

typedef struct {
    int64_t t_us;      // esp_timer time captured just before the sensor read
    uint32_t seq;      // timer slot number; increments every slot, even lost ones
    float ax, ay, az;  // g
} sample_t;

/* Counters written by the sampler, read by the window task. Cumulative unless noted. */
typedef struct {
    uint32_t slots;          // timer slots elapsed (including missed ones)
    uint32_t reads_ok;       // successful sensor reads
    uint32_t queued;         // samples handed to the window task
    uint32_t dropped;        // queue full: the window task fell behind
    uint32_t overruns;       // timer slots the sampler missed (it was late)
    uint32_t read_errors;    // sensor read failures
    uint32_t down_slots;     // slots skipped while the sensor was offline
    uint32_t sensor_down;    // times the sensor was declared offline
    uint32_t period_min_us;  // per report period (reset by the reporter)
    uint32_t period_max_us;  // per report period (reset by the reporter)
    uint64_t period_sum_us;  // per report period: for the measured mean period
    uint32_t period_n;       // per report period
} sampler_stats_t;

/* min/avg/max of a duration over blocks of FEAT_BLOCK windows. */
typedef struct {
    uint32_t blk_min, blk_max, blk_n;   // current block
    uint64_t blk_sum;
    uint32_t last_min, last_avg, last_max, last_n;  // last complete block
} blk_stat_t;

/* DSP timing and counters. Written by the dsp task (and skipped by the window
 * task), read by the reporter; guarded by s_st_lock. */
typedef struct {
    uint32_t done;           // windows analysed
    uint32_t skipped;        // windows not analysed: dsp task still busy
    uint32_t idle;           // windows with the motor not running (not classified)
    blk_stat_t feat;         // features_compute time
    blk_stat_t infer;        // primary model time
} feat_stats_t;

/* Message from the window task to the dsp task. */
typedef struct {
    uint8_t buf;             // index into s_windows
    uint8_t label_idx;       // recording label when the window completed
    uint32_t window_id;
} dsp_msg_t;

static QueueHandle_t s_queue;
static QueueHandle_t s_dsp_ready_q;   // dsp_msg_t: completed windows for the dsp task
static QueueHandle_t s_dsp_free_q;    // window buffer indices the window task may fill
static TaskHandle_t s_sampler_task;
static TaskHandle_t s_window_task;
static TaskHandle_t s_dsp_task;
static TaskHandle_t s_console_task;
static feat_stats_t s_feat = { .feat.blk_min = UINT32_MAX, .infer.blk_min = UINT32_MAX };
#if !USE_DRDY
static esp_timer_handle_t s_timer;
#endif

static sampler_stats_t s_st = { .period_min_us = UINT32_MAX };
static uint32_t s_win_windows;
static uint32_t s_win_discarded;
static uint32_t s_win_gap_samples;
static portMUX_TYPE s_st_lock = portMUX_INITIALIZER_UNLOCKED;

static int s_label_idx = DEFAULT_LABEL_IDX;
static uint32_t s_label_gen = 0;
static portMUX_TYPE s_label_lock = portMUX_INITIALIZER_UNLOCKED;

static void get_label_state(int *idx, uint32_t *gen)
{
    portENTER_CRITICAL(&s_label_lock);
    *idx = s_label_idx;
    *gen = s_label_gen;
    portEXIT_CRITICAL(&s_label_lock);
}

const char *pipeline_label(void)
{
    int idx;
    portENTER_CRITICAL(&s_label_lock);
    idx = s_label_idx;
    portEXIT_CRITICAL(&s_label_lock);
    return LABEL_NAMES[idx];
}

esp_err_t pipeline_set_label(const char *label)
{
    if (label == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    int new_idx = -1;
    for (int i = 0; i < (int)(sizeof(LABEL_NAMES) / sizeof(LABEL_NAMES[0])); i++) {
        if (strcmp(label, LABEL_NAMES[i]) == 0) {
            new_idx = i;
            break;
        }
    }
    if (new_idx < 0) {
        return ESP_ERR_INVALID_ARG;
    }

    int old_idx;
    portENTER_CRITICAL(&s_label_lock);
    old_idx = s_label_idx;
    s_label_idx = new_idx;
    s_label_gen++;
    portEXIT_CRITICAL(&s_label_lock);

    sensor_notify_label(LABEL_NAMES[new_idx]);

    if (old_idx != new_idx) {
        ESP_LOGI(TAG, "Label changed: %s -> %s", LABEL_NAMES[old_idx], LABEL_NAMES[new_idx]);
    } else {
        ESP_LOGI(TAG, "Label set: %s", LABEL_NAMES[new_idx]);
    }
    return ESP_OK;
}

void pipeline_set_console_task(TaskHandle_t task)
{
    portENTER_CRITICAL(&s_st_lock);
    s_console_task = task;
    portEXIT_CRITICAL(&s_st_lock);
}

static void blk_get(const blk_stat_t *b, uint32_t *mn, uint32_t *avg, uint32_t *mx, uint32_t *n);

void pipeline_get_status(pipeline_status_t *out)
{
    if (out == NULL) {
        return;
    }
    out->label = pipeline_label();
    portENTER_CRITICAL(&s_st_lock);
    out->windows = s_win_windows;
    out->discarded = s_win_discarded;
    out->gap_samples = s_win_gap_samples;
    out->dropped = s_st.dropped;
    out->overruns = s_st.overruns;
    out->read_errors = s_st.read_errors;
    out->sensor_down = s_st.sensor_down;
    out->slots = s_st.slots;
    out->idle = s_feat.idle;
    uint32_t mn, mx, n;
    blk_get(&s_feat.feat, &mn, &out->feat_avg_us, &mx, &n);
    blk_get(&s_feat.infer, &mn, &out->infer_avg_us, &mx, &n);
    portEXIT_CRITICAL(&s_st_lock);
}

/* ---------------------------------------------------------------- sampler */

#if USE_DRDY
/* No pulse for this long means the sensor stopped producing data (INT wire off,
 * chip reset, bus dead): treat it as an outage and start recovery. */
#define TICK_TIMEOUT_MS  20

static volatile int64_t s_drdy_t_us;   // ISR timestamp of the latest data-ready pulse
static portMUX_TYPE s_drdy_lock = portMUX_INITIALIZER_UNLOCKED;

static void IRAM_ATTR drdy_isr(void *arg)
{
    portENTER_CRITICAL_ISR(&s_drdy_lock);
    s_drdy_t_us = esp_timer_get_time();  // closest we get to the true sample instant
    portEXIT_CRITICAL_ISR(&s_drdy_lock);
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_sampler_task, &woken);
    if (woken) {
        portYIELD_FROM_ISR();
    }
}

static int64_t tick_time_us(void)
{
    portENTER_CRITICAL(&s_drdy_lock);   // 64-bit read must not tear against the ISR
    int64_t t = s_drdy_t_us;
    portEXIT_CRITICAL(&s_drdy_lock);
    return t;
}

/* Called from the sampler task so the GPIO ISR is registered on core 1, next to
 * the sampler and away from the UART load on core 0. */
static esp_err_t drdy_install(void)
{
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << CONFIG_PROJECT_MPU_INT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,  // INT is push-pull active high; keep it low if the wire is off
        .intr_type = GPIO_INTR_POSEDGE,
    };
    esp_err_t err = gpio_config(&io);
    if (err == ESP_OK) {
        err = gpio_install_isr_service(0);
        if (err == ESP_ERR_INVALID_STATE) {
            err = ESP_OK;  // already installed by someone else
        }
    }
    if (err == ESP_OK) {
        err = gpio_isr_handler_add(CONFIG_PROJECT_MPU_INT_GPIO, drdy_isr, NULL);
    }
    return err;
}
#else
#define TICK_TIMEOUT_MS  100

static void timer_cb(void *arg)
{
    // ESP_TIMER_TASK dispatch: runs in the esp_timer task, not an ISR.
    xTaskNotifyGive(s_sampler_task);
}

static int64_t tick_time_us(void)
{
    return esp_timer_get_time();
}
#endif

static void sampler_task(void *arg)
{
    uint32_t seq = 0;
    int64_t last_us = 0;
#if USE_DRDY
    int64_t last_good_us = 0;   // timestamp of the last successful read (outage length)
#endif
    uint32_t consec_errors = 0;
    bool down = false;
    uint32_t down_ticks = 0;    // ticks seen since going down (DRDY: pulses may continue if only I2C failed)
    int64_t last_recovery_us = 0;

#if USE_DRDY
    s_sampler_task = xTaskGetCurrentTaskHandle();  // the ISR may fire before xTaskCreate returns
    esp_err_t ierr = drdy_install();
    if (ierr != ESP_OK) {
        ESP_LOGE(TAG, "data-ready GPIO%d setup failed: %s", CONFIG_PROJECT_MPU_INT_GPIO,
                 esp_err_to_name(ierr));
    } else {
        ESP_LOGI(TAG, "sampling on data-ready interrupt, GPIO%d (core %d)",
                 CONFIG_PROJECT_MPU_INT_GPIO, xPortGetCoreID());
    }
#endif

    for (;;) {
        uint32_t ticks = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(TICK_TIMEOUT_MS));
        int64_t now_us = ticks ? tick_time_us() : esp_timer_get_time();

        if (down) {
            // Sensor offline: every tick is a lost sample. Retry once a second.
            seq += ticks;
            down_ticks += ticks;
            portENTER_CRITICAL(&s_st_lock);
            s_st.slots += ticks;
            s_st.down_slots += ticks;
            portEXIT_CRITICAL(&s_st_lock);

            if (now_us - last_recovery_us >= RECOVERY_RETRY_US) {
                last_recovery_us = now_us;
                if (sensor_recover() == ESP_OK) {
#if USE_DRDY
                    // The sensor answering on I2C is not enough: it must also be
                    // producing data-ready pulses again. With only the INT wire
                    // unplugged, I2C works fine, so check for a real pulse first.
                    // (Found on hardware: without this check the node flapped
                    // offline/online ~6x per second.)
                    ulTaskNotifyTake(pdTRUE, 0);  // drop stale pulses from before the reset
                    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2 * TICK_TIMEOUT_MS)) == 0) {
                        ESP_LOGW(TAG, "sensor answers on I2C but sends no data-ready pulses: "
                                 "check the INT wire (GPIO%d)", CONFIG_PROJECT_MPU_INT_GPIO);
                        continue;  // stay offline, retry in RECOVERY_RETRY_US
                    }
                    // Account for every slot since the last good read exactly once.
                    // Pulses seen while down already advanced seq (down_ticks); the
                    // rest is estimated from elapsed time. That makes the window task
                    // see a gap, so no window spans the outage.
                    int64_t resume_us = tick_time_us();
                    int64_t gap_us = resume_us - last_good_us;
                    uint32_t est = (uint32_t)((gap_us + PERIOD_US / 2) / PERIOD_US);
                    uint32_t lost = est > down_ticks ? est - down_ticks : 0;
                    if (lost == 0 && down_ticks == 0) lost = 1;
                    seq += lost;
                    last_good_us = resume_us;
                    portENTER_CRITICAL(&s_st_lock);
                    s_st.slots += lost;
                    s_st.down_slots += lost;
                    portEXIT_CRITICAL(&s_st_lock);
#endif
                    down = false;
                    consec_errors = 0;
                    last_us = 0;  // don't measure a period across the outage
                    ESP_LOGI(TAG, "sensor back online, sampling resumed");
                }
                // Timer mode: slots that passed during the blocking recovery are
                // picked up by the next ulTaskNotifyTake() and counted as overruns.
            }
            continue;
        }

        if (ticks == 0) {
#if USE_DRDY
            down = true;
            down_ticks = 0;
            // No reset of last_recovery_us: the first attempt is immediate only if
            // the previous one was over RECOVERY_RETRY_US ago (no retry storms).
            portENTER_CRITICAL(&s_st_lock);
            s_st.sensor_down++;
            portEXIT_CRITICAL(&s_st_lock);
            ESP_LOGE(TAG, "no data-ready pulse for %d ms: sensor offline (check the INT wire)",
                     TICK_TIMEOUT_MS);
#else
            ESP_LOGW(TAG, "sample timer silent for %d ms", TICK_TIMEOUT_MS);
#endif
            continue;
        }

        // Read first: in data-ready mode the sensor says whether this pulse really
        // carried a new sample (motor noise on the INT wire creates fake pulses).
        sample_t s = { .t_us = now_us };
        esp_err_t err = sensor_read_accel(&s.ax, &s.ay, &s.az);
        if (err == ESP_ERR_NOT_FINISHED) {
            continue;   // spurious pulse: no slot, no sample (counted by the driver)
        }

#if USE_DRDY
        // Missed samples from elapsed time, not from the notification count: a
        // fake pulse also increments the count, which would fake an overrun.
        uint32_t missed = 0;
        if (last_us != 0) {
            const uint32_t elapsed = (uint32_t)((now_us - last_us + PERIOD_US / 2) / PERIOD_US);
            missed = elapsed > 1 ? elapsed - 1 : 0;
        }
#else
        uint32_t missed = ticks - 1;
#endif
        seq += missed;

        uint32_t period = 0;
        bool have_period = (last_us != 0 && missed == 0);
        if (have_period) {
            period = (uint32_t)(now_us - last_us);
        }
        last_us = now_us;

        s.seq = seq++;
        bool queued = false;
        if (err == ESP_OK) {
            consec_errors = 0;
#if USE_DRDY
            last_good_us = now_us;
#endif
            queued = (xQueueSend(s_queue, &s, 0) == pdTRUE);
        } else if (++consec_errors >= MAX_CONSEC_ERRORS) {
            down = true;
            down_ticks = 0;
            ESP_LOGE(TAG, "sensor offline after %d consecutive errors (last: %s)",
                     MAX_CONSEC_ERRORS, esp_err_to_name(err));
        }

        portENTER_CRITICAL(&s_st_lock);
#if USE_DRDY
        s_st.slots += 1 + missed;   // real sample slots, fake pulses excluded
#else
        s_st.slots += ticks;
#endif
        s_st.overruns += missed;
        if (have_period) {
            if (period < s_st.period_min_us) s_st.period_min_us = period;
            if (period > s_st.period_max_us) s_st.period_max_us = period;
            s_st.period_sum_us += period;
            s_st.period_n++;
        }
        if (err == ESP_OK) {
            s_st.reads_ok++;
            if (queued) s_st.queued++; else s_st.dropped++;
        } else {
            s_st.read_errors++;
            if (down) s_st.sensor_down++;
        }
        portEXIT_CRITICAL(&s_st_lock);
    }
}

/* ----------------------------------------------------------- window task */

/* Standard CRC-32 (IEEE 802.3, reflected, poly 0xEDB88320), identical to
 * Python's zlib.crc32. Bitwise: about 0.5 ms per window, no table in RAM. */
static uint32_t crc32_update(uint32_t crc, const char *buf, size_t len)
{
    crc = ~crc;
    while (len--) {
        crc ^= (uint8_t)*buf++;
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

static inline int to_counts(float g)
{
    long c = lroundf(g * SENSOR_LSB_PER_G);
    if (c > INT16_MAX) c = INT16_MAX;
    if (c < INT16_MIN) c = INT16_MIN;
    return (int)c;
}

/* Worst case: header ~150 chars, each sample ",-32768,-32768,-32768" = 21 chars,
 * trailer ",*XXXXXXXX\n" = 11 chars. Static to stay off the task stack. */
#define HEADER_MAX   192
#define LINE_BUF_LEN (HEADER_MAX + WINDOW_SIZE * 21 + 16)
static char s_line[LINE_BUF_LEN];
/* Double buffer shared with the dsp task; s_window points at the one being filled. */
static sample_t s_windows[2][WINDOW_SIZE];
static uint8_t s_cur_buf = 0;
static sample_t *s_window = s_windows[0];

/* Write one complete line to the console UART.
 * stdout through the VFS calls uart_write_bytes() once PER CHARACTER (~15,000 lock
 * operations for a 5 KB DATA line). Measured after moving this task to core 1: that
 * made the 1 kHz sampler late ~3 times per second. One uart_write_bytes() call per
 * line instead; holding the stdout lock keeps log lines from being mixed into it.
 * Falls back to stdout if the UART driver is not installed. */
static void console_write(const char *buf, int len)
{
    flockfile(stdout);
    fflush(stdout);
    if (uart_write_bytes(CONFIG_ESP_CONSOLE_UART_NUM, buf, len) < 0) {
        fwrite(buf, 1, len, stdout);
        fflush(stdout);
    }
    funlockfile(stdout);
}

__attribute__((unused))   // unused when CONFIG_PROJECT_STREAM_RAW is off
static void print_window(uint32_t window_id, const char *label)
{
    int len = snprintf(s_line, HEADER_MAX,
                       "DATA,2,%s,%s,%" PRIu32 ",%" PRIu32 ",%d,%" PRId64 ",%" PRId64 ",%d",
                       sensor_backend_name(), label, window_id, s_window[0].seq,
                       WINDOW_SIZE, s_window[0].t_us, s_window[WINDOW_SIZE - 1].t_us,
                       SENSOR_LSB_PER_G);
    if (len < 0 || len >= HEADER_MAX) {
        ESP_LOGE(TAG, "DATA header truncated, window %" PRIu32 " skipped", window_id);
        return;
    }
    for (int i = 0; i < WINDOW_SIZE; i++) {
        int n = snprintf(s_line + len, sizeof(s_line) - len, ",%d,%d,%d",
                         to_counts(s_window[i].ax), to_counts(s_window[i].ay),
                         to_counts(s_window[i].az));
        if (n < 0 || n >= (int)sizeof(s_line) - len) {
            ESP_LOGE(TAG, "DATA line overflow, window %" PRIu32 " skipped", window_id);
            return;  // cannot happen with the sizing above; kept as a hard guard
        }
        len += n;
    }
    uint32_t crc = crc32_update(0, s_line, len);
    len += snprintf(s_line + len, sizeof(s_line) - len, ",*%08" PRIX32 "\n", crc);

    console_write(s_line, len);
}

typedef struct {
    int64_t t_us;
    sampler_stats_t st;
} snapshot_t;

static void blk_add(blk_stat_t *b, uint32_t us)
{
    if (us < b->blk_min) b->blk_min = us;
    if (us > b->blk_max) b->blk_max = us;
    b->blk_sum += us;
    if (++b->blk_n == FEAT_BLOCK) {
        b->last_min = b->blk_min;
        b->last_max = b->blk_max;
        b->last_avg = (uint32_t)(b->blk_sum / FEAT_BLOCK);
        b->last_n = FEAT_BLOCK;
        b->blk_min = UINT32_MAX;
        b->blk_max = 0;
        b->blk_sum = 0;
        b->blk_n = 0;
    }
}

/* The last full block of FEAT_BLOCK windows; until the first block is complete,
 * the windows seen so far (n shows which). */
static void blk_get(const blk_stat_t *b, uint32_t *mn, uint32_t *avg, uint32_t *mx, uint32_t *n)
{
    *mn = b->last_min; *avg = b->last_avg; *mx = b->last_max; *n = b->last_n;
    if (*n == 0 && b->blk_n > 0) {
        *mn = b->blk_min;
        *avg = (uint32_t)(b->blk_sum / b->blk_n);
        *mx = b->blk_max;
        *n = b->blk_n;
    }
}

static void report(snapshot_t *prev, uint32_t windows, uint32_t win_discarded,
                   uint32_t gap_samples, uint32_t *q_peak)
{
    snapshot_t cur = { .t_us = esp_timer_get_time() };
    TaskHandle_t console_task;
    feat_stats_t fs;
    portENTER_CRITICAL(&s_st_lock);
    cur.st = s_st;
    fs = s_feat;
    s_st.period_min_us = UINT32_MAX;
    s_st.period_max_us = 0;
    s_st.period_sum_us = 0;
    s_st.period_n = 0;
    console_task = s_console_task;
    portEXIT_CRITICAL(&s_st_lock);

    float dt = (cur.t_us - prev->t_us) / 1e6f;
    float tick_hz = (cur.st.slots - prev->st.slots) / dt;   // timer or sensor data-ready rate
    float read_hz = (cur.st.reads_ok - prev->st.reads_ok) / dt;

    /* Jitter is measured against the MEASURED mean period, not the nominal one:
     * with data-ready sampling the rate is the sensor's own clock (a few % off
     * 1 kHz), which is a constant offset, not jitter. */
    uint32_t pmin = cur.st.period_min_us == UINT32_MAX ? 0 : cur.st.period_min_us;
    uint32_t pmax = cur.st.period_max_us;
    uint32_t pmean = cur.st.period_n ? (uint32_t)(cur.st.period_sum_us / cur.st.period_n) : 0;
    uint32_t jitter = 0;
    if (pmax != 0) {
        uint32_t lo = pmean > pmin ? pmean - pmin : 0;
        uint32_t hi = pmax > pmean ? pmax - pmean : 0;
        jitter = lo > hi ? lo : hi;
    }

    sensor_diag_t d;
    sensor_get_diag(&d);
    unsigned console_hwm = console_task ? (unsigned)uxTaskGetStackHighWaterMark(console_task) : 0u;
    unsigned dsp_hwm = s_dsp_task ? (unsigned)uxTaskGetStackHighWaterMark(s_dsp_task) : 0u;

    uint32_t f_min, f_avg, f_max, f_n, i_min, i_avg, i_max, i_n;
    blk_get(&fs.feat, &f_min, &f_avg, &f_max, &f_n);
    blk_get(&fs.infer, &i_min, &i_avg, &i_max, &i_n);

    ESP_LOGI("stats", "target=%dHz tick=%.1fHz read=%.1fHz period=%" PRIu32 "..%" PRIu32
             "us mean=%" PRIu32 "us jitter=%" PRIu32 "us | dropped=%" PRIu32 " overruns=%" PRIu32
             " read_err=%" PRIu32 " q_peak=%" PRIu32 "/%d",
             SAMPLE_RATE_HZ, tick_hz, read_hz, pmin, pmax, pmean, jitter,
             cur.st.dropped, cur.st.overruns, cur.st.read_errors, *q_peak, QUEUE_LEN);
    ESP_LOGI("health", "src=%s windows=%" PRIu32 " discarded=%" PRIu32 " gap_samples=%" PRIu32
             " | down=%" PRIu32 " down_slots=%" PRIu32 " recov=%" PRIu32
             " i2c_err=%" PRIu32 " dup=%" PRIu32 " spur=%" PRIu32 " sat=%" PRIu32 " stuck=%" PRIu32
             " | feat_us=%" PRIu32 "/%" PRIu32 "/%" PRIu32 " (min/avg/max, n=%" PRIu32 ")"
             " infer_us=%" PRIu32 "/%" PRIu32 "/%" PRIu32 " (%s)"
             " feat_done=%" PRIu32 " idle=%" PRIu32 " feat_skip=%" PRIu32
             " | stack_free sampler=%u window=%u dsp=%u console=%u",
             sensor_backend_name(), windows, win_discarded, gap_samples,
             cur.st.sensor_down, cur.st.down_slots, d.recoveries,
             d.i2c_errors, d.duplicates, d.spurious, d.saturated, d.stuck_events,
             f_min, f_avg, f_max, f_n, i_min, i_avg, i_max,
             inference_model_name(inference_primary_model()), fs.done, fs.idle, fs.skipped,
             (unsigned)uxTaskGetStackHighWaterMark(s_sampler_task),
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             dsp_hwm, console_hwm);

    *prev = cur;
    *q_peak = 0;
}

/* Discard any partial window and drain pre-switch samples sitting in s_queue so
 * neither real nor mock transitions mix samples across two labels. */
static bool check_label_switch(int *active_idx, uint32_t *active_gen, int *idx,
                               uint32_t *expected_seq, bool *first,
                               const sample_t *just_popped)
{
    int cur_idx;
    uint32_t cur_gen;
    get_label_state(&cur_idx, &cur_gen);
    if (cur_gen == *active_gen) {
        return false;
    }

    if (*idx > 0) {
        ESP_LOGI(TAG, "Discarding %d partial samples on label change (-> %s)",
                 *idx, LABEL_NAMES[cur_idx]);
        *idx = 0;
    }
    if (just_popped != NULL) {
        *expected_seq = just_popped->seq + 1;
        *first = false;
    }
    for (int d = 0; d < QUEUE_LEN; d++) {
        sample_t stale;
        if (xQueueReceive(s_queue, &stale, 0) != pdTRUE) {
            break;
        }
        *expected_seq = stale.seq + 1;
        *first = false;
    }
    *active_idx = cur_idx;
    *active_gen = cur_gen;
    return true;
}

/* --------------------------------------------------------------- dsp task */

static float s_dsp_win[WINDOW_SIZE][FEATURES_NUM_AXES];
static feature_vector_t s_features;
static health_tracker_t s_health;
static char s_result_line[160];

/* One line per window, after the DATA line of the same window_id (if raw is on):
 *   RESULT,<window_id>,<class>,<p_normal>,<p_imbalance>,<p_loose>,<health>,<infer_us>,
 *          <label>,<model>,<other_model_class or ->
 * label is the recording label (ground truth while recording; ignore it otherwise).
 * class is "idle" (probabilities 0, health unchanged) when the motor is not running.
 * Debounced state changes are printed as EVENT,<window_id>,fault,<class>,<health>
 * or EVENT,<window_id>,cleared,normal,<health>. */
static void emit_line(int len)
{
    if (len > 0 && len < (int)sizeof(s_result_line)) {
        console_write(s_result_line, len);
    }
}

static void dsp_task(void *arg)
{
    health_init(&s_health);
    const model_kind_t primary = inference_primary_model();
    const model_kind_t other = primary == MODEL_NN ? MODEL_TREE : MODEL_NN;
    int idle_run = 0;   // consecutive idle windows (state "idle" after HEALTH_DEBOUNCE)
    int spinup_left = 0;   // windows still ignored by health/events after the motor started
    esp_task_wdt_add(NULL);

    for (;;) {
        esp_task_wdt_reset();
        dsp_msg_t msg;
        // 1 s timeout (not forever) so the watchdog is fed while no windows arrive.
        if (xQueueReceive(s_dsp_ready_q, &msg, pdMS_TO_TICKS(1000)) != pdTRUE) {
            continue;
        }
        // Copy out (~768 floats) and hand the buffer back at once, so the window
        // task can reuse it while the FFTs run.
        const sample_t *w = s_windows[msg.buf];
        for (int i = 0; i < WINDOW_SIZE; i++) {
            s_dsp_win[i][0] = w[i].ax;
            s_dsp_win[i][1] = w[i].ay;
            s_dsp_win[i][2] = w[i].az;
        }
        xQueueSend(s_dsp_free_q, &msg.buf, 0);   // cannot be full: only 2 indices exist
        // Raw window for the QNX gateway (pdm/<id>/raw). Never blocks.
        uplink_raw_window(msg.window_id, (const float (*)[3])s_dsp_win, WINDOW_SIZE, SENSOR_LSB_PER_G,
                          SAMPLE_RATE_HZ);

        int64_t t0 = esp_timer_get_time();
        esp_err_t err = features_compute(s_dsp_win, WINDOW_SIZE, &s_features);
        uint32_t feat_us = (uint32_t)(esp_timer_get_time() - t0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "features_compute failed: %s", esp_err_to_name(err));
            continue;
        }

        if (inference_is_idle(&s_features)) {
            // Motor not running: not a fault class. Health and events stay as they were.
            emit_line(snprintf(s_result_line, sizeof(s_result_line),
                               "RESULT,%" PRIu32 ",idle,0.000,0.000,0.000,%.1f,0,%s,%s,idle\n",
                               msg.window_id, (double)s_health.score,
                               LABEL_NAMES[msg.label_idx], inference_model_name(primary)));
            portENTER_CRITICAL(&s_st_lock);
            s_feat.done++;
            s_feat.idle++;
            blk_add(&s_feat.feat, feat_us);
            portEXIT_CRITICAL(&s_st_lock);
            idle_run++;
            health_reset_run(&s_health);   // a fault run must not continue across a stop
            spinup_left = SPINUP_WINDOWS;
            const uplink_report_t ur = {
                .window_id = msg.window_id,
                .state = idle_run >= HEALTH_DEBOUNCE ? "idle" : inference_class_name(s_health.reported),
                .health = s_health.score,
            };
            uplink_report(&ur);
            continue;
        }
        idle_run = 0;

        inference_result_t r;
        if (inference_run_model(primary, &s_features, &r) != ESP_OK) {
            ESP_LOGE(TAG, "inference failed");
            continue;
        }
        const char *other_cls = "-";
#if CONFIG_PROJECT_COMPARE_MODELS
        inference_result_t r2;
        if (inference_run_model(other, &s_features, &r2) == ESP_OK) {
            other_cls = inference_class_name(r2.predicted);
        }
#else
        (void)other;
#endif
        // Start-up guard: measured, the first ~5 windows (1.3 s) after the motor starts
        // look like "loose" (the propeller is still spinning up). They are classified
        // and printed, but do not move the health score or raise events.
        health_event_t ev = HEALTH_EVENT_NONE;
        if (spinup_left > 0) {
            spinup_left--;
        } else {
            ev = health_update(&s_health, &r);
        }

        emit_line(snprintf(s_result_line, sizeof(s_result_line),
                           "RESULT,%" PRIu32 ",%s,%.3f,%.3f,%.3f,%.1f,%u,%s,%s,%s\n",
                           msg.window_id, inference_class_name(r.predicted),
                           (double)r.scores[0], (double)r.scores[1], (double)r.scores[2],
                           (double)s_health.score, r.latency_us, LABEL_NAMES[msg.label_idx],
                           inference_model_name(primary), other_cls));
        if (ev != HEALTH_EVENT_NONE) {
            emit_line(snprintf(s_result_line, sizeof(s_result_line),
                               "EVENT,%" PRIu32 ",%s,%s,%.1f\n", msg.window_id,
                               ev == HEALTH_EVENT_FAULT ? "fault" : "cleared",
                               inference_class_name(s_health.reported), (double)s_health.score));
        }

        uplink_report_t ur = {
            .window_id = msg.window_id,
            .state = inference_class_name(s_health.reported),
            .health = s_health.score,
            .event = ev == HEALTH_EVENT_FAULT ? UPLINK_EVENT_FAULT
                   : ev == HEALTH_EVENT_CLEARED ? UPLINK_EVENT_CLEARED : UPLINK_EVENT_NONE,
            .event_class = inference_class_name(s_health.reported),
            .confidence = r.scores[s_health.reported],
        };
        uplink_report(&ur);

        portENTER_CRITICAL(&s_st_lock);
        s_feat.done++;
        blk_add(&s_feat.feat, feat_us);
        blk_add(&s_feat.infer, r.latency_us);
        portEXIT_CRITICAL(&s_st_lock);
    }
}

/* Window task: give the just-completed buffer to the dsp task and switch to the
 * other one. Never blocks: if the dsp task still holds the other buffer, this
 * window is not analysed and the current buffer is simply refilled. */
static void hand_window_to_dsp(uint32_t window_id, int label_idx)
{
    if (s_dsp_task == NULL) {
        return;   // feature extraction unavailable (init failed)
    }
    uint8_t next;
    if (xQueueReceive(s_dsp_free_q, &next, 0) == pdTRUE) {
        const dsp_msg_t msg = { .buf = s_cur_buf, .label_idx = (uint8_t)label_idx,
                                .window_id = window_id };
        xQueueSend(s_dsp_ready_q, &msg, 0);   // cannot be full: only 2 buffers exist
        s_cur_buf = next;
        s_window = s_windows[next];
    } else {
        portENTER_CRITICAL(&s_st_lock);
        s_feat.skipped++;
        portEXIT_CRITICAL(&s_st_lock);
    }
}

static void window_task(void *arg)
{
    uint32_t window_id = 0;
    uint32_t win_discarded = 0;
    uint32_t gap_samples = 0;     // samples missing from the stream, as seen by this task
    uint32_t expected_seq = 0;
    uint32_t q_peak = 0;
    bool first = true;
    int idx = 0;

    int active_label_idx = 0;
    uint32_t active_gen = 0;
    get_label_state(&active_label_idx, &active_gen);

    snapshot_t prev = { .t_us = esp_timer_get_time() };
    const int64_t report_period_us = (int64_t)CONFIG_PROJECT_STATS_PERIOD_S * 1000000;
    esp_task_wdt_add(NULL);   // the loop wakes at least every 50 ms

    for (;;) {
        esp_task_wdt_reset();
        sample_t s;
        bool got = (xQueueReceive(s_queue, &s, pdMS_TO_TICKS(50)) == pdTRUE);

        if (check_label_switch(&active_label_idx, &active_gen, &idx,
                               &expected_seq, &first, got ? &s : NULL)) {
            got = false;
        }

        if (got) {
            uint32_t waiting = uxQueueMessagesWaiting(s_queue) + 1;
            if (waiting > q_peak) q_peak = waiting;

            if (!first && s.seq != expected_seq) {
                // Lost samples (drop, overrun, read error or sensor outage).
                // A window must be a uniform time series for the FFT, so the
                // partial window is thrown away and collection restarts here.
                gap_samples += s.seq - expected_seq;
                if (idx > 0) {
                    win_discarded++;
                    idx = 0;
                }
                portENTER_CRITICAL(&s_st_lock);
                s_win_discarded = win_discarded;
                s_win_gap_samples = gap_samples;
                portEXIT_CRITICAL(&s_st_lock);
            }
            first = false;
            expected_seq = s.seq + 1;

            s_window[idx++] = s;
            if (idx == WINDOW_SIZE) {
                if (!check_label_switch(&active_label_idx, &active_gen, &idx,
                                        &expected_seq, &first, NULL)) {
#if STREAM_RAW
                    print_window(window_id, LABEL_NAMES[active_label_idx]);
#endif
                    hand_window_to_dsp(window_id, active_label_idx);
                    window_id++;
                    idx = 0;
                    portENTER_CRITICAL(&s_st_lock);
                    s_win_windows = window_id;
                    portEXIT_CRITICAL(&s_st_lock);
                }
            }
        }

        if (esp_timer_get_time() - prev.t_us >= report_period_us) {
            report(&prev, window_id, win_discarded, gap_samples, &q_peak);
        }
    }
}

/* -------------------------------------------------------------- startup */

esp_err_t pipeline_start(void)
{
    s_queue = xQueueCreate(QUEUE_LEN, sizeof(sample_t));
    if (s_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    // Feature extraction + classification. Not fatal if it fails: sampling and raw
    // streaming still work.
    esp_err_t ferr = features_init();
    if (ferr == ESP_OK) {
        ferr = inference_init();
    }
    if (ferr == ESP_OK) {
        s_dsp_ready_q = xQueueCreate(2, sizeof(dsp_msg_t));
        s_dsp_free_q = xQueueCreate(2, sizeof(uint8_t));
        if (s_dsp_ready_q == NULL || s_dsp_free_q == NULL) {
            return ESP_ERR_NO_MEM;
        }
        const uint8_t spare = 1;   // buffer 0 is filled first, buffer 1 is free
        xQueueSend(s_dsp_free_q, &spare, 0);
        if (xTaskCreatePinnedToCore(dsp_task, "dsp", DSP_STACK, NULL, DSP_PRIO,
                                    &s_dsp_task, DSP_CORE) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    } else {
        ESP_LOGE(TAG, "features/inference init failed (%s): running without classification",
                 esp_err_to_name(ferr));
    }
    if (xTaskCreatePinnedToCore(sampler_task, "sampler", SAMPLER_STACK, NULL, SAMPLER_PRIO,
                                &s_sampler_task, SAMPLER_CORE) != pdPASS ||
        xTaskCreatePinnedToCore(window_task, "window", WINDOW_STACK, NULL, WINDOW_PRIO,
                                &s_window_task, WINDOW_CORE) != pdPASS) {
        // Boot-time failure only; the caller treats it as fatal, so no cleanup.
        return ESP_ERR_NO_MEM;
    }

#if !USE_DRDY
    const esp_timer_create_args_t args = {
        .callback = timer_cb,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "sample_tick",
    };
    esp_err_t err = esp_timer_create(&args, &s_timer);
    if (err == ESP_OK) {
        err = esp_timer_start_periodic(s_timer, PERIOD_US);
    }
    if (err != ESP_OK) {
        return err;
    }
#endif
    // (DRDY mode: the sampler task installs the GPIO interrupt itself, on core 1.)

    ESP_LOGI(TAG, "Started: %d Hz, window=%d, queue=%d, label=%s, source=%s%s, clock=%s, "
             "classifier=%s, raw DATA=%s",
             SAMPLE_RATE_HZ, WINDOW_SIZE, QUEUE_LEN, pipeline_label(), sensor_backend_name(),
             sensor_is_simulated() ? " (SIMULATED)" : "",
             USE_DRDY ? "sensor data-ready" : "esp_timer",
             s_dsp_task ? inference_model_name(inference_primary_model()) : "OFF",
             STREAM_RAW ? "on" : "off");
    return ESP_OK;
}
