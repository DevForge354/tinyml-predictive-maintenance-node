/**
 * @file mqtt_lite.c
 * @brief Minimal MQTT 3.1.1 client, QoS 0 (see mqtt_lite.h).
 */
#include "mqtt_lite.h"

#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum {
    PKT_CONNECT = 0x10, PKT_CONNACK = 0x20, PKT_PUBLISH = 0x30, PKT_PUBACK = 0x40, PKT_SUBSCRIBE = 0x82,
    PKT_SUBACK = 0x90, PKT_PINGREQ = 0xC0, PKT_PINGRESP = 0xD0, PKT_DISCONNECT = 0xE0,
};

int64_t mqtt_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int send_all(mqtt_t *m, const uint8_t *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = send(m->fd, buf, len, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    m->last_tx_ms = mqtt_now_ms();
    return 0;
}

static int recv_all(mqtt_t *m, uint8_t *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = recv(m->fd, buf, len, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Fixed header: type byte + variable-length "remaining length". Returns header size. */
static size_t put_header(uint8_t *p, uint8_t type, size_t remaining)
{
    size_t i = 0;
    p[i++] = type;
    do {
        uint8_t b = remaining % 128;
        remaining /= 128;
        p[i++] = remaining ? (b | 0x80) : b;
    } while (remaining);
    return i;
}

static size_t put_str(uint8_t *p, const char *s)
{
    size_t n = strlen(s);
    p[0] = (uint8_t)(n >> 8);
    p[1] = (uint8_t)n;
    memcpy(p + 2, s, n);
    return n + 2;
}

/* Read one packet into m->rx. Returns the type byte, -1 on error. */
static int read_packet(mqtt_t *m, size_t *out_len)
{
    uint8_t type, b;
    if (recv_all(m, &type, 1) < 0) {
        return -1;
    }
    size_t len = 0, mult = 1;
    for (int i = 0; i < 4; i++) {
        if (recv_all(m, &b, 1) < 0) {
            return -1;
        }
        len += (b & 0x7F) * mult;
        mult *= 128;
        if (!(b & 0x80)) {
            break;
        }
    }
    if (len > sizeof(m->rx)) {
        /* Too big for us: drain it and report an empty packet of this type. */
        uint8_t sink[256];
        while (len > 0) {
            size_t chunk = len < sizeof(sink) ? len : sizeof(sink);
            if (recv_all(m, sink, chunk) < 0) {
                return -1;
            }
            len -= chunk;
        }
        *out_len = 0;
        return 0;   /* ignored */
    }
    if (len && recv_all(m, m->rx, len) < 0) {
        return -1;
    }
    *out_len = len;
    return type;
}

int mqtt_connect(mqtt_t *m, const mqtt_opts_t *o, mqtt_msg_cb cb, void *ctx)
{
    memset(m, 0, offsetof(mqtt_t, rx));
    m->fd = -1;
    m->on_msg = cb;
    m->cb_ctx = ctx;
    m->keepalive_s = o->keepalive_s;
    m->next_id = 1;

    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res;
    int rc = getaddrinfo(o->host, o->port, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "mqtt: DNS lookup of %s failed: %s\n", o->host, gai_strerror(rc));
        return -1;
    }
    m->fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (m->fd < 0 || connect(m->fd, res->ai_addr, res->ai_addrlen) < 0) {
        perror("mqtt: connect");
        freeaddrinfo(res);
        mqtt_close(m);
        return -1;
    }
    freeaddrinfo(res);
    int one = 1;
    setsockopt(m->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    uint8_t body[512], pkt[520];
    size_t n = 0;
    n += put_str(body + n, "MQTT");
    body[n++] = 4;   /* protocol level 3.1.1 */
    uint8_t flags = o->clean_session ? 0x02 : 0x00;
    if (o->will_topic) {
        flags |= 0x04 | (o->will_retain ? 0x20 : 0);
    }
    body[n++] = flags;
    body[n++] = (uint8_t)(o->keepalive_s >> 8);
    body[n++] = (uint8_t)o->keepalive_s;
    if (strlen(o->client_id) + (o->will_topic ? strlen(o->will_topic) + strlen(o->will_msg) : 0) > 400) {
        mqtt_close(m);
        return -1;
    }
    n += put_str(body + n, o->client_id);
    if (o->will_topic) {
        n += put_str(body + n, o->will_topic);
        n += put_str(body + n, o->will_msg);
    }
    size_t h = put_header(pkt, PKT_CONNECT, n);
    memcpy(pkt + h, body, n);
    if (send_all(m, pkt, h + n) < 0) {
        mqtt_close(m);
        return -1;
    }

    struct pollfd pfd = { .fd = m->fd, .events = POLLIN };
    if (poll(&pfd, 1, 10000) <= 0) {
        fprintf(stderr, "mqtt: no CONNACK\n");
        mqtt_close(m);
        return -1;
    }
    size_t len;
    int type = read_packet(m, &len);
    if (type != PKT_CONNACK || len < 2 || m->rx[1] != 0) {
        fprintf(stderr, "mqtt: connection refused (type 0x%x, code %d)\n", type, len >= 2 ? m->rx[1] : -1);
        mqtt_close(m);
        return -1;
    }
    m->session_present = (m->rx[0] & 1) != 0;
    return 0;
}

int mqtt_subscribe(mqtt_t *m, const char *topic, int qos)
{
    uint8_t pkt[300];
    size_t tl = strlen(topic);
    if (tl > 280) {
        return -1;
    }
    size_t rem = 2 + 2 + tl + 1;
    size_t n = put_header(pkt, PKT_SUBSCRIBE, rem);
    pkt[n++] = (uint8_t)(m->next_id >> 8);
    pkt[n++] = (uint8_t)m->next_id;
    m->next_id = m->next_id == 0xFFFF ? 1 : m->next_id + 1;
    n += put_str(pkt + n, topic);
    pkt[n++] = (uint8_t)(qos == 1 ? 1 : 0);
    return send_all(m, pkt, n);
}

int mqtt_publish(mqtt_t *m, const char *topic, const void *payload, size_t len, bool retain)
{
    uint8_t hdr[8 + 2 + 256];
    size_t tl = strlen(topic);
    if (tl > 256 || m->fd < 0) {
        return -1;
    }
    size_t n = put_header(hdr, PKT_PUBLISH | (retain ? 1 : 0), 2 + tl + len);
    n += put_str(hdr + n, topic);
    if (send_all(m, hdr, n) < 0) {
        return -1;
    }
    return len ? send_all(m, payload, len) : 0;
}

int mqtt_poll(mqtt_t *m, int timeout_ms)
{
    if (m->fd < 0) {
        return -1;
    }
    if (m->keepalive_s && mqtt_now_ms() - m->last_tx_ms >= (int64_t)m->keepalive_s * 500) {
        const uint8_t ping[2] = { PKT_PINGREQ, 0 };
        if (send_all(m, ping, 2) < 0) {
            return -1;
        }
    }
    struct pollfd pfd = { .fd = m->fd, .events = POLLIN };
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr < 0) {
        return errno == EINTR ? 0 : -1;
    }
    if (pr == 0) {
        return 0;
    }
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        return -1;
    }
    size_t len;
    int type = read_packet(m, &len);
    if (type < 0) {
        return -1;
    }
    if ((type & 0xF0) == PKT_PUBLISH && len >= 2) {
        const int qos = (type >> 1) & 3;
        size_t tl = ((size_t)m->rx[0] << 8) | m->rx[1];
        size_t off = 2 + tl + (qos ? 2 : 0);   /* skip the packet id if QoS > 0 */
        if (off <= len && tl < 256) {
            uint8_t ack[4] = { PKT_PUBACK, 2, 0, 0 };
            if (qos == 1) {
                ack[2] = m->rx[2 + tl];
                ack[3] = m->rx[3 + tl];
            }
            if (m->on_msg) {
                char topic[256];
                memcpy(topic, m->rx + 2, tl);
                topic[tl] = '\0';
                m->on_msg(m->cb_ctx, topic, m->rx + off, len - off);
            }
            /* Acknowledge after the callback has taken the message (QoS 1). */
            if (qos == 1 && send_all(m, ack, sizeof(ack)) < 0) {
                return -1;
            }
        }
    }
    return 0;   /* SUBACK, PINGRESP and others need no action */
}

void mqtt_close(mqtt_t *m)
{
    if (m->fd >= 0) {
        const uint8_t disc[2] = { PKT_DISCONNECT, 0 };
        send(m->fd, disc, 2, 0);
        close(m->fd);
    }
    m->fd = -1;
}
