/**
 * @file uplink.h
 * @brief Wi-Fi + MQTT uplink of the node's state, fault events and metrics.
 *
 * Topics (<id> = the ESP32's Wi-Fi MAC, 12 hex digits):
 *   pdm/<id>/status   retained, QoS 1. {"state":"normal|imbalance|loose|idle","health":87.5,
 *                     "ts":<unix s or 0>,"uptime_s":..}. Published on every state change and
 *                     as a 30 s heartbeat. Last will: {"state":"offline"}.
 *   pdm/<id>/event    QoS 1. {"event":"fault|cleared","class":..,"confidence":..,"health":..,
 *                     "window_id":..,"ts":..,"uptime_s":..,"buffered":true|false}
 *   pdm/<id>/metrics  QoS 0, every 60 s. Sampling rate, dropped, overruns, latencies,
 *                     free heap, uptime, Wi-Fi reconnect statistics.
 *
 *   pdm/<id>/raw      QoS 1, one binary packet per 256-sample window (qnx/src/pdm_wire.h,
 *                     1552 B, ~6 KB/s) for the QNX gateway. Sent only while MQTT is up;
 *                     dropped and counted (raw_dropped in the metrics) when the link is slow.
 *
 * Everything runs in the uplink task (core 0, low priority);
 * the dsp task only drops a small report into a queue without waiting, so Wi-Fi or
 * the broker being slow can never stall sampling or classification.
 *
 * Offline: events are kept in a ring of the last UPLINK_EVENT_RING (16) and sent on
 * reconnect; older ones are dropped and counted.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UPLINK_EVENT_RING 16

typedef enum {
    UPLINK_EVENT_NONE = 0,
    UPLINK_EVENT_FAULT,
    UPLINK_EVENT_CLEARED,
} uplink_event_kind_t;

/** One classified window, as reported by the dsp task. */
typedef struct {
    uint32_t window_id;
    const char *state;          // debounced node state: "normal", "imbalance", "loose" or "idle"
    float health;               // 0..100
    uplink_event_kind_t event;  // set on the window where a debounced event fired
    const char *event_class;    // class of the event (fault class, or "normal" when cleared)
    float confidence;           // model probability of event_class in this window
} uplink_report_t;

/** Counters for pdm/<id>/metrics, filled by a function the application registers. */
typedef struct {
    uint32_t slots;          // sample slots since boot (rate = delta / time)
    uint32_t windows;
    uint32_t dropped;
    uint32_t overruns;
    uint32_t read_errors;
    uint32_t sensor_down;
    uint32_t idle;           // windows with the motor not running
    uint32_t feat_avg_us;
    uint32_t infer_avg_us;
} uplink_metrics_t;

typedef void (*uplink_metrics_fn)(uplink_metrics_t *out);

/** Register where the metrics come from (call before uplink_start()). */
void uplink_set_metrics_source(uplink_metrics_fn fn);

/**
 * Start Wi-Fi and MQTT (from menuconfig: PROJECT_WIFI_SSID / PASSWORD,
 * PROJECT_MQTT_BROKER_URI). Returns ESP_ERR_INVALID_STATE (and does nothing) when
 * the uplink is disabled or no SSID is configured.
 */
esp_err_t uplink_start(void);

/** True if uplink_start() succeeded (Wi-Fi may still be connecting). */
bool uplink_enabled(void);

/** Called by the dsp task for every window. Never blocks; drops (and counts) if full. */
void uplink_report(const uplink_report_t *r);

/**
 * Called by the dsp task for every window: packs it (int16 counts = round(g * lsb_per_g))
 * and queues it for pdm/<id>/raw. Never blocks; drops (and counts) if the queue is full
 * or MQTT is down. Not reentrant (one caller task).
 */
void uplink_raw_window(uint32_t window_id, const float win[][3], int n, uint16_t lsb_per_g,
                       uint16_t rate_hz);

/** Console control: stop or restart Wi-Fi (for the Wi-Fi on/off sampling comparison). */
esp_err_t uplink_wifi_set(bool on);

/** One-line status for the console. */
void uplink_log_status(void);

#ifdef __cplusplus
}
#endif
