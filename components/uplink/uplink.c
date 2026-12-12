/**
 * @file uplink.c
 * @brief Wi-Fi STA + MQTT (ESP-IDF esp_wifi and mqtt components only).
 *
 * Reconnects
 *  - Wi-Fi: on disconnect, retry after 1 s, doubling up to 30 s (esp_timer one-shot,
 *    so the event handler never blocks). The backoff resets once an IP is obtained.
 *  - MQTT: the client reconnects by itself every 2 s while the network is up.
 *  - Outage timing: from the first disconnect to "Wi-Fi has an IP" and to "MQTT
 *    connected" is measured and logged, and reported in the metrics.
 *
 * Threading: the dsp task calls uplink_report() (queue send, timeout 0). Everything
 * else (JSON, MQTT enqueue, ring buffer) happens in the uplink task, core 0, priority 3.
 * esp_mqtt_client_enqueue() never waits for the network; the MQTT task sends.
 *
 * Raw windows (UPLINK_RAW) use a SECOND MQTT connection and their own task, so bulk
 * data can never delay status and events: with one shared client, a slow raw write
 * held the client lock and the report queue overflowed (measured). The dsp task
 * packs each window (qnx/src/pdm_wire.h format) into a small queue without waiting;
 * the raw task (lowest priority) publishes it at QoS 1 while its connection is up
 * and fewer than RAW_OUTBOX_MAX bytes wait for PUBACK. Otherwise the window is
 * dropped and counted (raw_dropped), never buffered without limit.
 */
#include "uplink.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "sdkconfig.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "nvs_flash.h"

static const char *TAG = "uplink";

#define UPLINK_PRIO          3      // below dsp (4), window (5) and the sampler (core 1)
#define UPLINK_CORE          0
#define UPLINK_STACK         4096
#define REPORT_QUEUE_LEN     8
#define HEARTBEAT_US         (30LL * 1000000)
#define METRICS_US           (60LL * 1000000)
#define BACKOFF_MIN_MS       1000
#define BACKOFF_MAX_MS       30000
#define UPLINK_RAW           1      // publish pdm/<id>/raw for the QNX gateway
#define RAW_QUEUE_LEN        4      // ~1 s of windows to ride out a slow write
#define RAW_PRIO             2      // below the uplink task (3)
#define RAW_STACK            3072
#define RAW_OUTBOX_MAX       (16 * 1024)  // ~10 windows waiting for PUBACK at most
#define RAW_HEADER           16
#define RAW_MAX_N            256
#define RAW_MAX_BYTES        (RAW_HEADER + 2 * 3 * RAW_MAX_N)

typedef struct {
    uint16_t len;
    uint8_t buf[RAW_MAX_BYTES];
} raw_pkt_t;

typedef struct {
    uplink_report_t r;
    uint32_t uptime_s;
    time_t ts;
} queued_event_t;

/* Shared between the Wi-Fi/MQTT event handlers and the uplink task. */
static volatile bool s_mqtt_connected;
static volatile bool s_flush_pending;      // set on (re)connect: publish status + ring
static volatile bool s_wifi_wanted;        // false after 'wifi off': no reconnect
static volatile bool s_ever_connected;     // outages are only counted after the first MQTT connect
static volatile int64_t s_link_lost_us;    // first disconnect of the current outage (0 = none)
static volatile uint32_t s_backoff_ms = BACKOFF_MIN_MS;
static volatile uint32_t s_wifi_disconnects;
static volatile uint32_t s_last_wifi_reconnect_ms;
static volatile uint32_t s_last_mqtt_reconnect_ms;

static bool s_started;
static char s_id[13];
static char s_topic_status[32], s_topic_event[32], s_topic_metrics[32], s_topic_raw[32];
static esp_mqtt_client_handle_t s_mqtt;
static esp_timer_handle_t s_retry_timer;
static QueueHandle_t s_reports;
static uint32_t s_reports_dropped;         // written by the dsp task only
static uplink_metrics_fn s_metrics_fn;

/* Uplink-task state */
static queued_event_t s_ring[UPLINK_EVENT_RING];
static int s_ring_head, s_ring_count;
static uint32_t s_events_buffered_total, s_events_dropped, s_events_sent;
static char s_state[12] = "starting";
static float s_health = 100.0f;
static char s_json[512];
static QueueHandle_t s_raw_q;
static esp_mqtt_client_handle_t s_mqtt_raw;   // second connection, raw windows only
static volatile bool s_raw_connected;
static raw_pkt_t s_raw_build;               // dsp task only
static raw_pkt_t s_raw_send;                // raw task only
static uint32_t s_raw_sent;                 // raw task
static volatile uint32_t s_raw_dropped;     // both tasks (single-word increments)
static uint32_t s_raw_backlog;              // raw task: dropped because PUBACKs lag (subset of dropped)

void uplink_set_metrics_source(uplink_metrics_fn fn) { s_metrics_fn = fn; }
bool uplink_enabled(void) { return s_started; }

static uint32_t uptime_s(void) { return (uint32_t)(esp_timer_get_time() / 1000000); }

static time_t unix_time(void)
{
    time_t now = time(NULL);
    return now > 1700000000 ? now : 0;   // 0 until SNTP has set the clock
}

/* ------------------------------------------------------------------ Wi-Fi */

static void retry_cb(void *arg)
{
    if (s_wifi_wanted) {
        esp_wifi_connect();
    }
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        if (s_ever_connected && s_link_lost_us == 0) {
            s_link_lost_us = esp_timer_get_time();
            s_wifi_disconnects++;
            ESP_LOGW(TAG, "Wi-Fi lost (reason %d)", d->reason);
        }
        if (s_wifi_wanted) {
            esp_timer_stop(s_retry_timer);
            esp_timer_start_once(s_retry_timer, (uint64_t)s_backoff_ms * 1000);
            ESP_LOGI(TAG, "Wi-Fi retry in %" PRIu32 " ms (disconnect reason %d)", s_backoff_ms, d->reason);
            s_backoff_ms = s_backoff_ms * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : s_backoff_ms * 2;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        s_backoff_ms = BACKOFF_MIN_MS;
        if (s_ever_connected && s_link_lost_us != 0) {
            s_last_wifi_reconnect_ms = (uint32_t)((esp_timer_get_time() - s_link_lost_us) / 1000);
            ESP_LOGI(TAG, "Wi-Fi back: IP " IPSTR " after %" PRIu32 " ms", IP2STR(&e->ip_info.ip),
                     s_last_wifi_reconnect_ms);
        } else {
            ESP_LOGI(TAG, "Wi-Fi connected: IP " IPSTR, IP2STR(&e->ip_info.ip));
        }
    }
}

/* ------------------------------------------------------------------- MQTT */

static void on_mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        s_mqtt_connected = true;
        if (s_ever_connected && s_link_lost_us != 0) {
            s_last_mqtt_reconnect_ms = (uint32_t)((esp_timer_get_time() - s_link_lost_us) / 1000);
            s_link_lost_us = 0;
            ESP_LOGI(TAG, "MQTT back online %" PRIu32 " ms after the link was lost",
                     s_last_mqtt_reconnect_ms);
        } else {
            ESP_LOGI(TAG, "MQTT connected to %s (%lld ms after boot)", CONFIG_PROJECT_MQTT_BROKER_URI,
                     esp_timer_get_time() / 1000);
        }
        s_ever_connected = true;
        s_link_lost_us = 0;
        s_flush_pending = true;
        break;
    case MQTT_EVENT_DISCONNECTED:
        if (s_mqtt_connected) {
            ESP_LOGW(TAG, "MQTT disconnected");
        }
        s_mqtt_connected = false;
        if (s_ever_connected && s_link_lost_us == 0) {
            s_link_lost_us = esp_timer_get_time();   // broker lost while Wi-Fi stayed up
        }
        break;
    default:
        break;
    }
}

static void publish(const char *topic, int qos, bool retain)
{
    // Non-blocking: queued in the MQTT outbox, sent by the MQTT task.
    if (esp_mqtt_client_enqueue(s_mqtt, topic, s_json, 0, qos, retain, true) < 0) {
        ESP_LOGW(TAG, "MQTT enqueue failed (%s)", topic);
    }
}

static void publish_status(void)
{
    snprintf(s_json, sizeof(s_json),
             "{\"state\":\"%s\",\"health\":%.1f,\"ts\":%lld,\"uptime_s\":%" PRIu32 "}",
             s_state, (double)s_health, (long long)unix_time(), uptime_s());
    publish(s_topic_status, 1, true);
}

static void publish_event(const queued_event_t *e, bool buffered)
{
    snprintf(s_json, sizeof(s_json),
             "{\"event\":\"%s\",\"class\":\"%s\",\"confidence\":%.3f,\"health\":%.1f,"
             "\"window_id\":%" PRIu32 ",\"ts\":%lld,\"uptime_s\":%" PRIu32 ",\"buffered\":%s}",
             e->r.event == UPLINK_EVENT_FAULT ? "fault" : "cleared", e->r.event_class,
             (double)e->r.confidence, (double)e->r.health, e->r.window_id, (long long)e->ts,
             e->uptime_s, buffered ? "true" : "false");
    publish(s_topic_event, 1, false);
    s_events_sent++;
}

static void publish_metrics(uplink_metrics_t *prev, int64_t *prev_us)
{
    uplink_metrics_t m = { 0 };
    if (s_metrics_fn) {
        s_metrics_fn(&m);
    }
    const int64_t now = esp_timer_get_time();
    const float dt = (now - *prev_us) / 1e6f;
    const float rate = (*prev_us != 0 && dt > 0) ? (m.slots - prev->slots) / dt : 0.0f;
    *prev = m;
    *prev_us = now;
    int rssi = 0;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        rssi = ap.rssi;
    }
    snprintf(s_json, sizeof(s_json),
             "{\"uptime_s\":%" PRIu32 ",\"rate_hz\":%.1f,\"windows\":%" PRIu32 ",\"idle\":%" PRIu32
             ",\"dropped\":%" PRIu32 ",\"overruns\":%" PRIu32 ",\"read_err\":%" PRIu32
             ",\"sensor_down\":%" PRIu32 ",\"feat_us\":%" PRIu32 ",\"infer_us\":%" PRIu32
             ",\"free_heap\":%" PRIu32 ",\"min_free_heap\":%" PRIu32 ",\"rssi\":%d"
             ",\"wifi_disconnects\":%" PRIu32 ",\"last_wifi_reconnect_ms\":%" PRIu32
             ",\"last_mqtt_reconnect_ms\":%" PRIu32 ",\"events_sent\":%" PRIu32
             ",\"events_buffered\":%" PRIu32 ",\"events_dropped\":%" PRIu32
             ",\"reports_dropped\":%" PRIu32 ",\"raw_sent\":%" PRIu32 ",\"raw_dropped\":%" PRIu32 ",\"raw_backlog\":%" PRIu32 "}",
             uptime_s(), (double)rate, m.windows, m.idle, m.dropped, m.overruns, m.read_errors,
             m.sensor_down, m.feat_avg_us, m.infer_avg_us, esp_get_free_heap_size(),
             esp_get_minimum_free_heap_size(), rssi, s_wifi_disconnects, s_last_wifi_reconnect_ms,
             s_last_mqtt_reconnect_ms, s_events_sent, s_events_buffered_total, s_events_dropped,
             s_reports_dropped, s_raw_sent, s_raw_dropped, s_raw_backlog);
    publish(s_topic_metrics, 0, false);
}

/* ------------------------------------------------------------ raw windows */

static inline void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

void uplink_raw_window(uint32_t window_id, const float win[][3], int n, uint16_t lsb_per_g,
                       uint16_t rate_hz)
{
#if UPLINK_RAW
    if (!s_started || s_raw_q == NULL || n <= 0 || n > RAW_MAX_N) {
        return;
    }
    if (!s_raw_connected) {
        s_raw_dropped++;
        return;
    }
    uint8_t *p = s_raw_build.buf;
    memcpy(p, "PDMW", 4);
    p[4] = 1;   // version
    p[5] = 3;   // axes
    put16(p + 6, (uint16_t)n);
    p[8] = (uint8_t)window_id;
    p[9] = (uint8_t)(window_id >> 8);
    p[10] = (uint8_t)(window_id >> 16);
    p[11] = (uint8_t)(window_id >> 24);
    put16(p + 12, lsb_per_g);
    put16(p + 14, rate_hz);
    uint8_t *q = p + RAW_HEADER;
    for (int i = 0; i < n; i++) {
        for (int c = 0; c < 3; c++) {
            long v = lroundf(win[i][c] * (float)lsb_per_g);   // same rounding as the DATA lines
            if (v > INT16_MAX) v = INT16_MAX;
            if (v < INT16_MIN) v = INT16_MIN;
            put16(q, (uint16_t)(int16_t)v);
            q += 2;
        }
    }
    s_raw_build.len = (uint16_t)(q - p);
    if (xQueueSend(s_raw_q, &s_raw_build, 0) != pdTRUE) {
        s_raw_dropped++;
    }
#else
    (void)window_id; (void)win; (void)n; (void)lsb_per_g; (void)rate_hz;
#endif
}

static void on_raw_mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == MQTT_EVENT_CONNECTED) {
        s_raw_connected = true;
        ESP_LOGI(TAG, "raw-window connection up (pdm/%s/raw)", s_id);
    } else if (id == MQTT_EVENT_DISCONNECTED) {
        s_raw_connected = false;
    }
}

/* Lowest-priority task: publish raw windows. Blocking here (slow network) only
 * delays raw data; the dsp task never waits for it (queue send with timeout 0). */
static void raw_task(void *arg)
{
    for (;;) {
        if (xQueueReceive(s_raw_q, &s_raw_send, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        const bool backlog = esp_mqtt_client_get_outbox_size(s_mqtt_raw) > RAW_OUTBOX_MAX;
        if (backlog) {
            s_raw_backlog++;
        }
        if (!s_raw_connected || backlog ||
            esp_mqtt_client_publish(s_mqtt_raw, s_topic_raw, (const char *)s_raw_send.buf, s_raw_send.len,
                                    1, 0) < 0) {
            s_raw_dropped++;
        } else {
            s_raw_sent++;
        }
    }
}

static esp_err_t raw_start(void)
{
#if UPLINK_RAW
    static char client_id[24];
    snprintf(client_id, sizeof(client_id), "pdm-%s-raw", s_id);
    const esp_mqtt_client_config_t cfg = {
        .broker.address.uri = CONFIG_PROJECT_MQTT_BROKER_URI,
        .credentials.client_id = client_id,   // must differ from the main connection's id
        .session.keepalive = 30,
        .network.reconnect_timeout_ms = 2000,
        .task.priority = RAW_PRIO,
    };
    s_mqtt_raw = esp_mqtt_client_init(&cfg);
    if (s_mqtt_raw == NULL) {
        return ESP_FAIL;
    }
    ESP_ERROR_CHECK(esp_mqtt_client_register_event(s_mqtt_raw, ESP_EVENT_ANY_ID, on_raw_mqtt_event, NULL));
    ESP_ERROR_CHECK(esp_mqtt_client_start(s_mqtt_raw));
    if (xTaskCreatePinnedToCore(raw_task, "uplink_raw", RAW_STACK, NULL, RAW_PRIO, NULL, UPLINK_CORE) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
#endif
    return ESP_OK;
}

/* ------------------------------------------------------------ uplink task */

static void ring_push(const queued_event_t *e)
{
    if (s_ring_count == UPLINK_EVENT_RING) {
        s_ring_head = (s_ring_head + 1) % UPLINK_EVENT_RING;   // overwrite the oldest
        s_ring_count--;
        s_events_dropped++;
    }
    s_ring[(s_ring_head + s_ring_count) % UPLINK_EVENT_RING] = *e;
    s_ring_count++;
    s_events_buffered_total++;
}

static void flush_ring(void)
{
    const int n = s_ring_count;
    while (s_ring_count > 0 && s_mqtt_connected) {
        publish_event(&s_ring[s_ring_head], true);
        s_ring_head = (s_ring_head + 1) % UPLINK_EVENT_RING;
        s_ring_count--;
    }
    if (n > 0) {
        ESP_LOGI(TAG, "sent %d buffered event(s); %" PRIu32 " dropped so far (ring full)", n,
                 s_events_dropped);
    }
}

static void uplink_task(void *arg)
{
    esp_task_wdt_add(NULL);
    int64_t last_status_us = 0, last_metrics_us = esp_timer_get_time();
    uplink_metrics_t prev_m = { 0 };
    int64_t prev_m_us = 0;
    if (s_metrics_fn) {
        s_metrics_fn(&prev_m);
        prev_m_us = esp_timer_get_time();
    }

    for (;;) {
        esp_task_wdt_reset();
        uplink_report_t r;
        bool got = xQueueReceive(s_reports, &r, pdMS_TO_TICKS(1000)) == pdTRUE;
        const int64_t now = esp_timer_get_time();
        bool status_due = false;

        if (got) {
            s_health = r.health;
            if (strncmp(s_state, r.state, sizeof(s_state)) != 0) {
                strlcpy(s_state, r.state, sizeof(s_state));
                status_due = true;
            }
            if (r.event != UPLINK_EVENT_NONE) {
                queued_event_t e = { .r = r, .uptime_s = uptime_s(), .ts = unix_time() };
                if (s_mqtt_connected && !s_flush_pending) {
                    publish_event(&e, false);
                } else {
                    ring_push(&e);
                    ESP_LOGW(TAG, "offline: event %s/%s buffered (%d in ring)",
                             r.event == UPLINK_EVENT_FAULT ? "fault" : "cleared", r.event_class,
                             s_ring_count);
                }
            }
        }

        if (s_mqtt_connected && s_flush_pending) {
            s_flush_pending = false;
            status_due = true;          // overwrite the retained "offline" last will
            flush_ring();
        }
        if (s_mqtt_connected) {
            if (status_due || now - last_status_us >= HEARTBEAT_US) {
                publish_status();
                last_status_us = now;
            }
            if (now - last_metrics_us >= METRICS_US) {
                publish_metrics(&prev_m, &prev_m_us);
                last_metrics_us = now;
            }
        }
    }
}

/* ------------------------------------------------------------------ setup */

void uplink_report(const uplink_report_t *r)
{
    if (s_started && xQueueSend(s_reports, r, 0) != pdTRUE) {
        s_reports_dropped++;
    }
}

esp_err_t uplink_wifi_set(bool on)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    s_wifi_wanted = on;
    if (on) {
        s_backoff_ms = BACKOFF_MIN_MS;
        ESP_LOGI(TAG, "Wi-Fi on");
        return esp_wifi_start();   // STA_START -> connect
    }
    ESP_LOGI(TAG, "Wi-Fi off (radio stopped)");
    esp_timer_stop(s_retry_timer);
    return esp_wifi_stop();
}

void uplink_log_status(void)
{
    if (!s_started) {
        ESP_LOGI(TAG, "uplink disabled (set the Wi-Fi SSID in menuconfig)");
        return;
    }
    ESP_LOGI(TAG, "id=%s wifi=%s mqtt=%s state=%s ring=%d sent=%" PRIu32 " dropped=%" PRIu32
             " disconnects=%" PRIu32 " last_reconnect wifi=%" PRIu32 "ms mqtt=%" PRIu32 "ms",
             s_id, s_wifi_wanted ? "on" : "off", s_mqtt_connected ? "up" : "down", s_state,
             s_ring_count, s_events_sent, s_events_dropped, s_wifi_disconnects,
             s_last_wifi_reconnect_ms, s_last_mqtt_reconnect_ms);
}

esp_err_t uplink_start(void)
{
#if !CONFIG_PROJECT_UPLINK_ENABLE
    ESP_LOGI(TAG, "uplink disabled in menuconfig");
    return ESP_ERR_INVALID_STATE;
#else
    if (strlen(CONFIG_PROJECT_WIFI_SSID) == 0) {
        ESP_LOGW(TAG, "no Wi-Fi SSID configured: uplink off (set it in sdkconfig/menuconfig)");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = nvs_flash_init();   // Wi-Fi stores calibration data in NVS
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    snprintf(s_id, sizeof(s_id), "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3],
             mac[4], mac[5]);
    snprintf(s_topic_status, sizeof(s_topic_status), "pdm/%s/status", s_id);
    snprintf(s_topic_event, sizeof(s_topic_event), "pdm/%s/event", s_id);
    snprintf(s_topic_metrics, sizeof(s_topic_metrics), "pdm/%s/metrics", s_id);
    snprintf(s_topic_raw, sizeof(s_topic_raw), "pdm/%s/raw", s_id);
#if UPLINK_RAW
    s_raw_q = xQueueCreate(RAW_QUEUE_LEN, sizeof(raw_pkt_t));
    if (s_raw_q == NULL) {
        return ESP_ERR_NO_MEM;
    }
#endif

    s_reports = xQueueCreate(REPORT_QUEUE_LEN, sizeof(uplink_report_t));
    if (s_reports == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL));

    const esp_timer_create_args_t targs = { .callback = retry_cb, .name = "wifi_retry" };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_retry_timer));

    wifi_config_t sta = { 0 };
    strlcpy((char *)sta.sta.ssid, CONFIG_PROJECT_WIFI_SSID, sizeof(sta.sta.ssid));
    strlcpy((char *)sta.sta.password, CONFIG_PROJECT_WIFI_PASSWORD, sizeof(sta.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));   // credentials stay in firmware only
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    s_wifi_wanted = true;
    ESP_ERROR_CHECK(esp_wifi_start());
#if UPLINK_RAW
    // Modem sleep delays incoming TCP ACKs until the next beacon, which caps the
    // ~6 KB/s raw stream on a 250 ms round trip. The node is USB powered.
    esp_wifi_set_ps(WIFI_PS_NONE);
#endif

    // Wall-clock time for "ts" (best effort; ts stays 0 until synced).
    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&sntp);

    static const char lwt[] = "{\"state\":\"offline\"}";
    const esp_mqtt_client_config_t mcfg = {
        .broker.address.uri = CONFIG_PROJECT_MQTT_BROKER_URI,
        .session.last_will = {
            .topic = s_topic_status,
            .msg = lwt,
            .msg_len = sizeof(lwt) - 1,
            .qos = 1,
            .retain = 1,
        },
        .session.keepalive = 15,              // broker publishes the LWT ~1.5 x 15 s after loss
        .network.reconnect_timeout_ms = 2000,
    };
    s_mqtt = esp_mqtt_client_init(&mcfg);
    if (s_mqtt == NULL) {
        return ESP_FAIL;
    }
    ESP_ERROR_CHECK(esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, on_mqtt_event, NULL));
    ESP_ERROR_CHECK(esp_mqtt_client_start(s_mqtt));

    if (xTaskCreatePinnedToCore(uplink_task, "uplink", UPLINK_STACK, NULL, UPLINK_PRIO, NULL,
                                UPLINK_CORE) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    err = raw_start();
    if (err != ESP_OK) {
        return err;
    }
    s_started = true;
    ESP_LOGI(TAG, "starting: node id %s, SSID \"%s\", broker %s, topics pdm/%s/{status,event,metrics%s}",
             s_id, CONFIG_PROJECT_WIFI_SSID, CONFIG_PROJECT_MQTT_BROKER_URI, s_id, UPLINK_RAW ? ",raw" : "");
    return ESP_OK;
#endif
}
