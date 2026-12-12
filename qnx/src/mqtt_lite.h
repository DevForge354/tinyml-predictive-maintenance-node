/**
 * @file mqtt_lite.h
 * @brief Minimal MQTT 3.1.1 client over a blocking TCP socket.
 *
 * Enough for the gateway: CONNECT (with last will, optional persistent session),
 * SUBSCRIBE at QoS 0 or 1, PUBLISH at QoS 0, keep-alive PINGREQ, and delivery of
 * incoming QoS 0/1 PUBLISH packets to a callback (QoS 1 is acknowledged with
 * PUBACK after the callback returns). With a persistent session (clean_session =
 * false and a fixed client id) the broker queues QoS 1 messages while the client
 * is offline, e.g. while a crashed gateway restarts. No TLS, no QoS 2.
 * One connection per mqtt_t; not thread-safe
 * (call everything from one thread, or guard with a mutex).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MQTT_MAX_PACKET  8192   /* largest packet accepted from the broker */

typedef void (*mqtt_msg_cb)(void *ctx, const char *topic, const uint8_t *payload, size_t len);

typedef struct {
    int fd;
    uint16_t keepalive_s;
    uint16_t next_id;
    bool session_present;   /* CONNACK: the broker still had our session */
    int64_t last_tx_ms;
    mqtt_msg_cb on_msg;
    void *cb_ctx;
    uint8_t rx[MQTT_MAX_PACKET];
} mqtt_t;

typedef struct {
    const char *host;
    const char *port;           /* e.g. "1883" */
    const char *client_id;
    uint16_t keepalive_s;
    const char *will_topic;     /* NULL = no last will */
    const char *will_msg;
    bool will_retain;
    bool clean_session;         /* false: keep subscriptions and queued QoS 1 messages */
} mqtt_opts_t;

/** Open the TCP connection and complete CONNECT/CONNACK. 0 on success. */
int mqtt_connect(mqtt_t *m, const mqtt_opts_t *o, mqtt_msg_cb cb, void *ctx);

int mqtt_subscribe(mqtt_t *m, const char *topic, int qos);
/** QoS 0 publish. */
int mqtt_publish(mqtt_t *m, const char *topic, const void *payload, size_t len, bool retain);

/**
 * Wait up to timeout_ms for one packet and dispatch it; sends PINGREQ when the
 * keep-alive is due. 0 = ok (or timeout), -1 = connection lost.
 */
int mqtt_poll(mqtt_t *m, int timeout_ms);

void mqtt_close(mqtt_t *m);

/** Monotonic milliseconds. */
int64_t mqtt_now_ms(void);
