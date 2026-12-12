/**
 * @file pdm_wire.h
 * @brief Binary format of one raw accelerometer window on MQTT topic pdm/<node>/raw.
 *
 * Published by the ESP32 node (or tools/replay_raw.py), consumed by the QNX
 * gateway. All fields little-endian; 16-byte header + n * axes int16 samples.
 *
 *   offset  size  field
 *        0     4  magic "PDMW"
 *        4     1  version (1)
 *        5     1  axes (3: ax, ay, az)
 *        6     2  n, samples per axis (256)
 *        8     4  window_id (the node's counter)
 *       12     2  lsb_per_g (8192 for the MPU at +-4 g)
 *       14     2  sample_rate_hz (1000)
 *       16  2*n*axes  int16 samples, interleaved: s[0].ax, s[0].ay, s[0].az, s[1].ax ...
 */
#pragma once

#include <stdint.h>

#define PDM_WIRE_MAGIC      "PDMW"
#define PDM_WIRE_VERSION    1
#define PDM_WIRE_HEADER     16
#define PDM_WIRE_N          256
#define PDM_WIRE_AXES       3
#define PDM_WIRE_SIZE       (PDM_WIRE_HEADER + 2 * PDM_WIRE_N * PDM_WIRE_AXES)   /* 1552 B */

static inline uint16_t pdm_rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t pdm_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
