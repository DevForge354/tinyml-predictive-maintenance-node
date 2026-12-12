#!/usr/bin/env python3
"""Replay recorded accelerometer windows to MQTT in the gateway's binary format.

Reads CSVs from data/raw/ (columns: source,label,window_id,sample_idx,...,ax_g,ay_g,az_g),
packs each 256-sample window as described in qnx/src/pdm_wire.h and publishes it
to pdm/<node>/raw at the node's real rate (one window per 256 ms). Lets the QNX
gateway be tested and demonstrated without the ESP32.

Examples:
    python tools/replay_raw.py --node test000qnx01 data/raw/mpu6050_normal_day1.csv
    python tools/replay_raw.py --node test000qnx01 --max 40 \
        data/raw/mpu6050_normal_day2.csv data/raw/mpu6050_imbalance_day2.csv
"""
from __future__ import annotations

import argparse
import csv
import struct
import sys
import time

import paho.mqtt.client as mqtt

N = 256
AXES = 3
LSB_PER_G = 8192   # components/sensor/include/sensor.h: SENSOR_LSB_PER_G
RATE_HZ = 1000


def load_windows(path: str):
    """Yield (label, samples) per complete window, in file order."""
    current, label, rows = None, None, []
    with open(path, newline="") as fh:
        for rec in csv.DictReader(fh):
            wid = rec["window_id"]
            if wid != current:
                if len(rows) == N:
                    yield label, rows
                current, label, rows = wid, rec["label"], []
            rows.append((float(rec["ax_g"]), float(rec["ay_g"]), float(rec["az_g"])))
    if len(rows) == N:
        yield label, rows


def pack(window_id: int, rows) -> bytes:
    def counts(g: float) -> int:
        return max(-32768, min(32767, round(g * LSB_PER_G)))

    flat = [counts(v) for row in rows for v in row]
    return (b"PDMW" + struct.pack("<BBHIHH", 1, AXES, N, window_id, LSB_PER_G, RATE_HZ)
            + struct.pack(f"<{N * AXES}h", *flat))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("csv", nargs="+", help="recorded CSV files (data/raw/*.csv)")
    ap.add_argument("--node", required=True, help="node id used in the topic pdm/<node>/raw")
    ap.add_argument("--broker", default="broker.emqx.io")
    ap.add_argument("--port", type=int, default=1883)
    ap.add_argument("--max", type=int, default=0, help="windows per file (0 = all)")
    ap.add_argument("--period", type=float, default=N / RATE_HZ, help="seconds between windows")
    args = ap.parse_args()

    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=f"pdm-replay-{args.node}")
    client.connect(args.broker, args.port, keepalive=30)
    client.loop_start()
    topic = f"pdm/{args.node}/raw"
    window_id = 0
    t_next = time.monotonic()
    try:
        for path in args.csv:
            sent = 0
            for label, rows in load_windows(path):
                client.publish(topic, pack(window_id, rows), qos=1)
                print(f"\r{path}: window {window_id} ({label})   ", end="", flush=True)
                window_id += 1
                sent += 1
                t_next += args.period
                time.sleep(max(0.0, t_next - time.monotonic()))
                if args.max and sent >= args.max:
                    break
            print()
    except KeyboardInterrupt:
        print()
    client.loop_stop()
    client.disconnect()
    print(f"published {window_id} windows to {topic}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
