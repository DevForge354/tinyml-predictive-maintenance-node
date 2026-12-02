/**
 * @file uplink.h
 * @brief (Week 3) Wi-Fi plus MQTT uplink of fault events and health score.
 *
 * TODO:
 *  - Publish only on state change plus a periodic heartbeat, never raw data.
 *    Topic idea: pdm/<node_id>/status  {"class":"imbalance","health":42,"lat_us":810}
 *  - Reconnect with backoff, buffer the last N events while offline.
 *  - Measure: reconnect time after AP loss, messages lost.
 */
#pragma once
