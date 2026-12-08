#!/usr/bin/env python3
"""Host tests (no broker, no hardware) for dashboard/dashboard.py."""
import json
import os
import sys
import tempfile
import unittest

DASH_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(DASH_DIR)
if DASH_DIR not in sys.path:
    sys.path.insert(0, DASH_DIR)

import dashboard  # noqa: E402


class DashboardTests(unittest.TestCase):
    def test_subscription_topic_rejects_wildcards_and_empty(self):
        self.assertEqual(dashboard.subscription_topic("aabbccddeeff"), "pdm/aabbccddeeff/#")
        for bad in ("", "#", "+", "a/#", "a/b", "ab cd"):
            with self.assertRaises(ValueError):
                dashboard.subscription_topic(bad)

    def test_parse_broker_uri(self):
        self.assertEqual(dashboard.parse_broker_uri("broker.hivemq.com", 1883), ("broker.hivemq.com", 1883))
        self.assertEqual(dashboard.parse_broker_uri("mqtt://192.168.1.10:1884", 1883), ("192.168.1.10", 1884))
        self.assertEqual(dashboard.parse_broker_uri("mqtt://broker.hivemq.com", 1883), ("broker.hivemq.com", 1883))

    def test_mqtt_messages_status_buffered_event_and_metrics(self):
        ds = dashboard.DashboardState("test")
        ds.handle_mqtt("pdm/001122334455/status",
                       json.dumps({"state": "normal", "health": 98.5, "ts": 0, "uptime_s": 12}))
        self.assertEqual(ds.state, "normal")
        self.assertAlmostEqual(ds.health, 98.5)

        ds.handle_mqtt("pdm/001122334455/event", json.dumps({
            "event": "fault", "class": "imbalance", "confidence": 0.996,
            "health": 42.0, "window_id": 100, "ts": 0, "uptime_s": 40, "buffered": True,
        }))
        self.assertEqual(len(ds.events), 1)
        self.assertTrue(ds.events[0]["buffered"])
        self.assertEqual(ds.events[0]["cls"], "imbalance")

        ds.handle_mqtt("pdm/001122334455/metrics", json.dumps({
            "uptime_s": 60, "rate_hz": 999.3, "windows": 234, "idle": 0,
            "dropped": 0, "overruns": 5, "rssi": -54, "events_buffered": 1,
        }))
        self.assertEqual(ds.metrics["windows"], 234)
        self.assertEqual(ds.metrics["rssi"], -54)

        ds.handle_mqtt("pdm/001122334455/status", json.dumps({"state": "offline"}))
        self.assertEqual(ds.state, "offline")

    def test_replay_live2_csv(self):
        csv_path = os.path.join(REPO_ROOT, "data", "live", "results_live2.csv")
        records = list(dashboard.iter_replay_records(csv_path))
        self.assertEqual(len(records), 180)
        ds = dashboard.DashboardState("replay")
        for rec in records:
            dashboard.apply_replay_record(ds, rec)
        self.assertEqual(ds.metrics["windows"], 180)
        self.assertEqual(ds.metrics["idle"], 10)
        self.assertGreaterEqual(len(ds.events), 2)

    def test_replay_serial_log(self):
        log_text = "\n".join([
            "I (1000) stats: target=1000Hz tick=999.3Hz read=999.3Hz period=990..1011us mean=1001us jitter=10us | dropped=0 overruns=5 read_err=0 q_peak=16/512",
            "I (1000) health: src=mpu6050 windows=10 discarded=0 gap_samples=0 | down=0 down_slots=0 recov=0 i2c_err=0 dup=0 spur=0 sat=0 stuck=0 | feat_us=890/953/1224 (min/avg/max, n=10) infer_us=312/404/1064 (nn) feat_done=10 idle=0 feat_skip=0 | stack_free sampler=2000 window=1700 dsp=2400 console=1900",
            "RESULT,10,imbalance,0.010,0.980,0.010,25.0,880,imbalance,nn,imbalance",
            "EVENT,10,fault,imbalance,25.0",
        ])
        with tempfile.NamedTemporaryFile("w", suffix=".log", delete=False) as tf:
            tf.write(log_text)
            tmp_path = tf.name
        try:
            ds = dashboard.DashboardState("serial")
            for rec in dashboard.iter_replay_records(tmp_path):
                dashboard.apply_replay_record(ds, rec)
            self.assertEqual(ds.state, "imbalance")
            self.assertEqual(ds.metrics["feat_us"], 953)
            self.assertEqual(len(ds.events), 1)
            self.assertEqual(ds.events[0]["event"], "fault")
        finally:
            os.remove(tmp_path)


if __name__ == "__main__":
    unittest.main(verbosity=2)
