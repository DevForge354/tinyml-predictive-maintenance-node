#!/usr/bin/env python3
"""Live MQTT & offline replay dashboard for TinyML Predictive Maintenance Node.

Live mode subscribes ONLY to pdm/<node_id>/# (never '#') on the configured
MQTT broker and displays:
  - Current machine state (normal, imbalance, loose, idle, offline)
  - Health-score trend (0-100 EMA)
  - Fault / cleared event log (highlighting buffered offline events)
  - Latest node telemetry metrics

Offline replay mode reads a saved log so the dashboard can be demonstrated
without hardware:
  - tools/live_eval.py CSV (e.g. data/live/results_live2.csv)
  - Serial console capture containing RESULT / EVENT / stats / health lines
  - JSONL MQTT capture (lines with {"topic": ..., "payload": ...})

Usage:
    python dashboard/dashboard.py --broker broker.hivemq.com --id aabbccddeeff
    python dashboard/dashboard.py --replay data/live/results_live2.csv --speed 4
    python dashboard/dashboard.py --replay data/live/results_live2.csv --speed 0
"""
from __future__ import annotations

import argparse
from collections import deque
import csv
from datetime import datetime, timezone
import json
import os
import queue
import re
import sys
import time
from urllib.parse import urlparse

import matplotlib
import matplotlib.dates as mdates

STATE_COLORS = {
    "normal": "#2ca02c",
    "imbalance": "#ff7f0e",
    "loose": "#d62728",
    "idle": "#6c757d",
    "offline": "#343a40",
    "starting": "#1f77b4",
    "waiting": "#6c757d",
}

STATE_BG = {
    "normal": "#eaf7ea",
    "imbalance": "#fff4e5",
    "loose": "#fdecea",
    "idle": "#f1f3f5",
    "offline": "#e9ecef",
    "starting": "#e7f1ff",
    "waiting": "#f1f3f5",
}

STATS_KV_RE = re.compile(r"([a-zA-Z0-9_]+)=([^\s|]+)")


def parse_broker_uri(broker: str, port: int) -> tuple[str, int]:
    """Parse 'mqtt://host:port' or 'host' into (hostname, port)."""
    raw = broker.strip()
    if "://" in raw:
        parsed = urlparse(raw)
        host = parsed.hostname or raw
        return host, parsed.port or port
    if ":" in raw and raw.count(":") == 1:
        host, p_str = raw.split(":", 1)
        try:
            return host, int(p_str)
        except ValueError:
            pass
    return raw, port


def validate_node_id(node_id: str) -> str:
    """Validate node id so subscription stays strictly scoped to pdm/<id>/#."""
    nid = node_id.strip()
    if not nid:
        raise ValueError("Node id must not be empty.")
    if any(ch in nid for ch in ("#", "+", "/", " ")):
        raise ValueError(
            f"Invalid node id {nid!r}: wildcards (#, +), slashes, and spaces are not allowed."
        )
    return nid


def subscription_topic(node_id: str) -> str:
    return f"pdm/{validate_node_id(node_id)}/#"


def format_ts(ts: int | float | None, uptime_s: int | float | None = None) -> str:
    if ts and ts > 1700000000:
        dt = datetime.fromtimestamp(ts, tz=timezone.utc).astimezone()
        return dt.strftime("%H:%M:%S")
    if uptime_s is not None:
        s = int(uptime_s)
        h, rem = divmod(s, 3600)
        m, sec = divmod(rem, 60)
        return f"+{h:02d}:{m:02d}:{sec:02d}"
    return datetime.now().strftime("%H:%M:%S")


class DashboardState:
    """Holds current state, health trend, event log, and latest metrics."""

    def __init__(self, mode_label: str, history_len: int = 240, max_events: int = 16):
        self.mode_label = mode_label
        self.link_status = "waiting"
        self.state = "waiting"
        self.health = 100.0
        self.last_ts_label = "--:--:--"
        self.uptime_s: int | None = None

        self.trend_x: deque[float] = deque(maxlen=history_len)
        self.trend_y: deque[float] = deque(maxlen=history_len)
        self.trend_states: deque[str] = deque(maxlen=history_len)
        self.event_markers: deque[tuple[float, float, str, bool]] = deque(maxlen=64)
        self.events: deque[dict] = deque(maxlen=max_events)
        self.metrics: dict = {}
        self.step_idx = 0
        self.use_wall_time = False

    def handle_mqtt(self, topic: str, payload: bytes | str) -> None:
        if isinstance(payload, bytes):
            text = payload.decode("utf-8", errors="replace").strip()
        else:
            text = payload.strip()
        if not text:
            return
        try:
            data = json.loads(text)
        except json.JSONDecodeError:
            return

        parts = topic.split("/")
        kind = parts[-1] if len(parts) >= 3 else ""

        if kind == "status":
            self.use_wall_time = True
            self.state = str(data.get("state", self.state))
            if "health" in data:
                self.health = float(data["health"])
            if "uptime_s" in data:
                self.uptime_s = int(data["uptime_s"])
            ts = data.get("ts")
            self.last_ts_label = format_ts(ts, self.uptime_s)
            if self.state != "offline" and "health" in data:
                x = mdates.date2num(
                    datetime.fromtimestamp(ts, tz=timezone.utc).astimezone()
                    if ts and ts > 1700000000
                    else datetime.now()
                )
                self.trend_x.append(x)
                self.trend_y.append(self.health)
                self.trend_states.append(self.state)

        elif kind == "event":
            self.use_wall_time = True
            ts = data.get("ts")
            up = data.get("uptime_s")
            health = float(data.get("health", self.health))
            buffered = bool(data.get("buffered", False))
            ev = {
                "time": format_ts(ts, up),
                "event": str(data.get("event", "?")),
                "cls": str(data.get("class", "?")),
                "conf": float(data.get("confidence", 0.0)),
                "health": health,
                "window_id": data.get("window_id", "-"),
                "buffered": buffered,
            }
            self.events.appendleft(ev)
            self.health = health
            x = mdates.date2num(
                datetime.fromtimestamp(ts, tz=timezone.utc).astimezone()
                if ts and ts > 1700000000
                else datetime.now()
            )
            self.trend_x.append(x)
            self.trend_y.append(health)
            self.trend_states.append(self.state)
            self.event_markers.append((x, health, ev["event"], buffered))

        elif kind == "metrics":
            self.metrics.update(data)
            if "uptime_s" in data:
                self.uptime_s = int(data["uptime_s"])


def iter_replay_records(path: str):
    """Yield normalized replay records from a CSV, serial log, or JSONL capture."""
    if not os.path.exists(path):
        raise FileNotFoundError(f"Replay file not found: {path}")

    with open(path, "r", encoding="utf-8", errors="replace", newline="") as f:
        first_line = f.readline()
        f.seek(0)

        # Case 1: tools/live_eval.py CSV
        if first_line.startswith("window_id,pred,"):
            reader = csv.DictReader(f)
            run_cls = "normal"
            run_len = 0
            reported = "normal"
            for idx, row in enumerate(reader):
                pred = row["pred"]
                health = float(row["health"])
                wid = int(row["window_id"])
                infer_us = int(row["infer_us"])
                t_s = idx * 0.256
                state = reported
                event = None

                if pred == "idle":
                    run_len = 0
                else:
                    if pred == run_cls:
                        run_len += 1
                    else:
                        run_cls = pred
                        run_len = 1
                    if run_len >= 3 and run_cls != reported:
                        reported = run_cls
                        state = reported
                        conf_key = f"p_{reported}"
                        conf = float(row.get(conf_key, 0.0))
                        kind = "cleared" if reported == "normal" else "fault"
                        event = {
                            "time": format_ts(None, t_s),
                            "event": kind,
                            "cls": reported,
                            "conf": conf,
                            "health": health,
                            "window_id": wid,
                            "buffered": False,
                            "note": "derived",
                        }

                yield {
                    "type": "result",
                    "t_s": t_s,
                    "window_id": wid,
                    "state": "idle" if pred == "idle" and state == reported and run_len == 0 else state,
                    "pred": pred,
                    "health": health,
                    "infer_us": infer_us,
                    "event": event,
                }
            return

        # Case 2: JSONL MQTT capture or Serial console log
        win_count = 0
        for raw in f:
            line = raw.strip()
            if not line:
                continue

            if line.startswith("{") and '"topic"' in line and '"payload"' in line:
                try:
                    rec = json.loads(line)
                    yield {"type": "mqtt", "topic": rec["topic"], "payload": json.dumps(rec["payload"]) if isinstance(rec["payload"], dict) else str(rec["payload"])}
                    continue
                except (json.JSONDecodeError, KeyError):
                    pass

            if line.startswith("RESULT,"):
                parts = line.split(",")
                if len(parts) >= 11:
                    try:
                        wid = int(parts[1])
                        pred = parts[2]
                        health = float(parts[6])
                        infer_us = int(parts[7])
                    except ValueError:
                        continue
                    t_s = win_count * 0.256
                    win_count += 1
                    yield {
                        "type": "result",
                        "t_s": t_s,
                        "window_id": wid,
                        "state": pred,
                        "pred": pred,
                        "health": health,
                        "infer_us": infer_us,
                        "event": None,
                    }

            elif line.startswith("EVENT,"):
                parts = line.split(",")
                if len(parts) >= 5:
                    try:
                        wid = int(parts[1])
                        kind = parts[2]
                        cls = parts[3]
                        health = float(parts[4])
                    except ValueError:
                        continue
                    t_s = max(0, win_count - 1) * 0.256
                    yield {
                        "type": "event",
                        "t_s": t_s,
                        "event": {
                            "time": format_ts(None, t_s),
                            "event": kind,
                            "cls": cls,
                            "conf": 0.0,
                            "health": health,
                            "window_id": wid,
                            "buffered": False,
                        },
                    }

            elif "stats:" in line or "health:" in line:
                kvs = dict(STATS_KV_RE.findall(line))
                if kvs:
                    yield {"type": "serial_metrics", "kvs": kvs}


def apply_replay_record(ds: DashboardState, rec: dict) -> None:
    rtype = rec["type"]
    if rtype == "mqtt":
        ds.handle_mqtt(rec["topic"], rec["payload"])
        return
    if rtype == "result":
        t_s = rec["t_s"]
        ds.state = rec["state"]
        ds.health = rec["health"]
        ds.uptime_s = int(t_s)
        ds.last_ts_label = format_ts(None, t_s)
        ds.trend_x.append(t_s)
        ds.trend_y.append(ds.health)
        ds.trend_states.append(ds.state)
        ds.metrics["windows"] = ds.metrics.get("windows", 0) + 1
        if rec["pred"] == "idle":
            ds.metrics["idle"] = ds.metrics.get("idle", 0) + 1
        elif rec["infer_us"] > 0:
            ds.metrics["infer_us"] = rec["infer_us"]
        ds.metrics["uptime_s"] = int(t_s)
        if rec.get("event"):
            ev = rec["event"]
            ds.events.appendleft(ev)
            ds.event_markers.append((t_s, ev["health"], ev["event"], ev["buffered"]))
    elif rtype == "event":
        ev = rec["event"]
        ds.events.appendleft(ev)
        ds.event_markers.append((rec["t_s"], ev["health"], ev["event"], ev["buffered"]))
    elif rtype == "serial_metrics":
        kvs = rec["kvs"]
        if "read" in kvs:
            try:
                ds.metrics["rate_hz"] = float(kvs["read"].rstrip("Hz"))
            except ValueError:
                pass
        for src_k, dst_k in (
            ("windows", "windows"),
            ("dropped", "dropped"),
            ("overruns", "overruns"),
            ("read_err", "read_err"),
            ("down", "sensor_down"),
            ("idle", "idle"),
        ):
            if src_k in kvs:
                try:
                    ds.metrics[dst_k] = int(kvs[src_k])
                except ValueError:
                    pass
        if "feat_us" in kvs and "/" in kvs["feat_us"]:
            try:
                ds.metrics["feat_us"] = int(kvs["feat_us"].split("/")[1])
            except ValueError:
                pass
        if "infer_us" in kvs and "/" in kvs["infer_us"]:
            try:
                ds.metrics["infer_us"] = int(kvs["infer_us"].split("/")[1])
            except ValueError:
                pass


def format_metrics_text(m: dict) -> str:
    if not m:
        return "Waiting for metrics (published every 60 s in live mode)..."

    def g(key, fmt="{}"):
        v = m.get(key)
        if v is None:
            return "-"
        return fmt.format(v)

    lines = [
        f"Rate / Windows   : {g('rate_hz', '{:.1f} Hz')}   |   windows={g('windows')}  idle={g('idle')}",
        f"Pipeline losses  : dropped={g('dropped')}  overruns={g('overruns')}  read_err={g('read_err')}  down={g('sensor_down')}",
        f"DSP latency      : features={g('feat_us', '{} us')}   inference={g('infer_us', '{} us')}",
        f"Heap (free/min)  : {g('free_heap')} B  /  {g('min_free_heap')} B",
        f"Wi-Fi / MQTT     : RSSI={g('rssi', '{} dBm')}  disconnects={g('wifi_disconnects')}  "
        f"reconnect={g('last_wifi_reconnect_ms')}/{g('last_mqtt_reconnect_ms')} ms",
        f"Events           : sent={g('events_sent')}  buffered={g('events_buffered')}  "
        f"dropped={g('events_dropped')}  reports_drop={g('reports_dropped')}",
        f"Uptime           : {g('uptime_s', '{} s')}",
    ]
    return "\n".join(lines)


class DashboardView:
    """Matplotlib 4-panel view updated incrementally."""

    def __init__(self, plt, ds: DashboardState):
        self.plt = plt
        self.ds = ds
        self.fig = plt.figure(figsize=(12.5, 7.2), facecolor="#fafafa")
        gs = self.fig.add_gridspec(2, 2, height_ratios=[1.0, 1.55], width_ratios=[1.0, 1.35],
                                   hspace=0.32, wspace=0.20, left=0.06, right=0.97, top=0.90, bottom=0.08)

        self.ax_state = self.fig.add_subplot(gs[0, 0])
        self.ax_metrics = self.fig.add_subplot(gs[0, 1])
        self.ax_trend = self.fig.add_subplot(gs[1, 0])
        self.ax_events = self.fig.add_subplot(gs[1, 1])

        self.fig.suptitle("TinyML Predictive Maintenance Node — Live Monitor", fontsize=13, fontweight="bold")
        self._init_panels()

    def _init_panels(self) -> None:
        # Current state card
        ax = self.ax_state
        ax.set_xticks([])
        ax.set_yticks([])
        ax.set_title("Current Node State", loc="left", fontsize=10.5, fontweight="bold")
        self.state_title = ax.text(0.5, 0.62, "WAITING", ha="center", va="center",
                                   fontsize=24, fontweight="bold", transform=ax.transAxes)
        self.health_txt = ax.text(0.5, 0.31, "Health: --.- / 100", ha="center", va="center",
                                  fontsize=13, fontweight="bold", transform=ax.transAxes)
        self.meta_txt = ax.text(0.5, 0.11, "", ha="center", va="center",
                                fontsize=8.8, color="#444444", transform=ax.transAxes)

        # Latest metrics card
        ax = self.ax_metrics
        ax.set_xticks([])
        ax.set_yticks([])
        ax.set_facecolor("#ffffff")
        ax.set_title("Latest Metrics", loc="left", fontsize=10.5, fontweight="bold")
        self.metrics_txt = ax.text(0.03, 0.90, "", ha="left", va="top",
                                   family="monospace", fontsize=8.7, color="#222222",
                                   transform=ax.transAxes)

        # Health-score trend
        ax = self.ax_trend
        ax.set_facecolor("#ffffff")
        ax.set_title("Health Score Trend (0–100)", loc="left", fontsize=10.5, fontweight="bold")
        ax.set_ylim(-4, 104)
        ax.set_ylabel("Health Score")
        ax.grid(True, alpha=0.3)
        (self.trend_line,) = ax.plot([], [], color="#1f77b4", linewidth=1.8, label="Health EMA")
        self.fault_pts = ax.scatter([], [], color="#d62728", marker="v", s=55, zorder=5, label="Fault event")
        self.clear_pts = ax.scatter([], [], color="#2ca02c", marker="^", s=55, zorder=5, label="Cleared event")
        self.buf_pts = ax.scatter([], [], facecolors="none", edgecolors="#ff7f0e", linewidths=1.8,
                                  s=110, zorder=6, label="Buffered (offline)")
        ax.legend(loc="lower left", fontsize=8, framealpha=0.85)

        # Event log card
        ax = self.ax_events
        ax.set_xticks([])
        ax.set_yticks([])
        ax.set_facecolor("#ffffff")
        ax.set_title("Event Log (debounced fault / cleared)", loc="left", fontsize=10.5, fontweight="bold")
        self.event_lines = []
        for idx in range(12):
            y = 0.93 - idx * 0.076
            txt = ax.text(0.02, y, "", ha="left", va="top", family="monospace",
                          fontsize=8.3, color="#222222", transform=ax.transAxes)
            self.event_lines.append(txt)

    def redraw(self) -> None:
        ds = self.ds
        st_key = ds.state if ds.state in STATE_COLORS else "waiting"
        self.ax_state.set_facecolor(STATE_BG[st_key])
        self.state_title.set_text(ds.state.upper())
        self.state_title.set_color(STATE_COLORS[st_key])
        self.health_txt.set_text(f"Health: {ds.health:5.1f} / 100")
        self.meta_txt.set_text(f"{ds.mode_label}  |  {ds.link_status}  |  last: {ds.last_ts_label}")

        self.metrics_txt.set_text(format_metrics_text(ds.metrics))

        # Trend plot
        if ds.trend_x:
            xs = list(ds.trend_x)
            ys = list(ds.trend_y)
            self.trend_line.set_data(xs, ys)
            xmin, xmax = min(xs), max(xs)
            if xmin == xmax:
                pad = 0.0005 if ds.use_wall_time else 1.0
                self.ax_trend.set_xlim(xmin - pad, xmax + pad)
            else:
                span = xmax - xmin
                self.ax_trend.set_xlim(xmin - 0.02 * span, xmax + 0.03 * span)

            if ds.use_wall_time:
                # matplotlib stores dates as UTC; without tz= the labels would be UTC too.
                self.ax_trend.xaxis.set_major_formatter(
                    mdates.DateFormatter("%H:%M:%S", tz=datetime.now().astimezone().tzinfo))
                self.ax_trend.set_xlabel("Local time")
            else:
                self.ax_trend.set_xlabel("Elapsed replay time (s)")

            faults = [(x, y) for (x, y, k, _b) in ds.event_markers if k == "fault"]
            clears = [(x, y) for (x, y, k, _b) in ds.event_markers if k == "cleared"]
            bufs = [(x, y) for (x, y, _k, b) in ds.event_markers if b]
            self.fault_pts.set_offsets(faults if faults else [(float("nan"), float("nan"))])
            self.clear_pts.set_offsets(clears if clears else [(float("nan"), float("nan"))])
            self.buf_pts.set_offsets(bufs if bufs else [(float("nan"), float("nan"))])

        # Event log
        if not ds.events:
            self.event_lines[0].set_text("No events yet.")
            self.event_lines[0].set_color("#666666")
            for t in self.event_lines[1:]:
                t.set_text("")
        else:
            ev_list = list(ds.events)
            for idx, txt in enumerate(self.event_lines):
                if idx < len(ev_list):
                    ev = ev_list[idx]
                    tag = " [BUFFERED]" if ev["buffered"] else ""
                    note = f" ({ev['note']})" if ev.get("note") else ""
                    conf = f" p={ev['conf']:.2f}" if ev["conf"] > 0 else ""
                    txt.set_text(
                        f"{ev['time']}  {ev['event'].upper():7s} {ev['cls']:9s} "
                        f"win={ev['window_id']} h={ev['health']:5.1f}{conf}{tag}{note}"
                    )
                    if ev["buffered"]:
                        txt.set_color("#b25900")
                    elif ev["event"] == "fault":
                        txt.set_color("#b02a37")
                    else:
                        txt.set_color("#1e7e34")
                else:
                    txt.set_text("")

        self.fig.canvas.draw_idle()


def run_live(args) -> int:
    try:
        node_id = validate_node_id(args.id or "")
    except ValueError as exc:
        sys.exit(f"Error: {exc} Pass --id <12-hex-mac> (printed in boot log as 'node id ...').")

    import paho.mqtt.client as mqtt

    host, port = parse_broker_uri(args.broker, args.port)
    topic = subscription_topic(node_id)
    ds = DashboardState(mode_label=f"MQTT {topic} @ {host}:{port}")
    msg_q: queue.Queue[tuple[str, bytes]] = queue.Queue(maxsize=512)

    def on_connect(client, userdata, flags, reason_code, properties=None):
        if getattr(reason_code, "is_failure", False) or (isinstance(reason_code, int) and reason_code != 0):
            ds.link_status = f"connect failed ({reason_code})"
            return
        ds.link_status = "connected"
        client.subscribe(topic, qos=1)

    def on_disconnect(client, userdata, *rest):
        ds.link_status = "reconnecting"

    def on_message(client, userdata, msg):
        try:
            msg_q.put_nowait((msg.topic, msg.payload))
        except queue.Full:
            pass

    if hasattr(mqtt, "CallbackAPIVersion"):
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    else:
        client = mqtt.Client()
    client.on_connect = on_connect
    client.on_disconnect = on_disconnect
    client.on_message = on_message

    if args.save_png:
        matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    view = DashboardView(plt, ds)
    client.connect(host, port, keepalive=30)
    client.loop_start()
    print(f"Subscribed to {topic} on {host}:{port} (Ctrl+C or close window to stop)")

    try:
        if args.save_png:
            deadline = time.monotonic() + args.wait_s
            while time.monotonic() < deadline:
                while not msg_q.empty():
                    t, p = msg_q.get_nowait()
                    ds.handle_mqtt(t, p)
                time.sleep(0.1)
            view.redraw()
            view.fig.savefig(args.save_png, dpi=150)
            print(f"Saved snapshot -> {args.save_png}")
            return 0

        plt.ion()
        plt.show(block=False)
        while plt.fignum_exists(view.fig.number):
            dirty = False
            while not msg_q.empty():
                t, p = msg_q.get_nowait()
                ds.handle_mqtt(t, p)
                dirty = True
            if dirty:
                view.redraw()
            plt.pause(0.15)
    except KeyboardInterrupt:
        pass
    finally:
        client.loop_stop()
        client.disconnect()
        plt.close(view.fig)
    return 0


def run_replay(args) -> int:
    records = list(iter_replay_records(args.replay))
    if not records:
        sys.exit(f"No replayable records found in {args.replay}")

    if args.save_png:
        matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    ds = DashboardState(mode_label=f"REPLAY {os.path.basename(args.replay)}")
    ds.link_status = "offline replay"
    view = DashboardView(plt, ds)

    if args.speed <= 0 or args.save_png:
        for rec in records:
            apply_replay_record(ds, rec)
        view.redraw()
        if args.save_png:
            os.makedirs(os.path.dirname(args.save_png) or ".", exist_ok=True)
            view.fig.savefig(args.save_png, dpi=150)
            plt.close(view.fig)
            print(f"Saved replay snapshot -> {args.save_png}")
            return 0
        plt.show()
        return 0

    plt.ion()
    plt.show(block=False)
    step_s = 0.256 / args.speed
    try:
        for rec in records:
            if not plt.fignum_exists(view.fig.number):
                break
            apply_replay_record(ds, rec)
            view.redraw()
            if rec["type"] == "result":
                plt.pause(max(0.01, step_s))
        if plt.fignum_exists(view.fig.number):
            ds.link_status = "replay complete"
            view.redraw()
            plt.ioff()
            plt.show()
    except KeyboardInterrupt:
        pass
    finally:
        plt.close(view.fig)
    return 0


def parse_args(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--broker", default="broker.hivemq.com",
                   help="MQTT broker host or URI (default: broker.hivemq.com)")
    p.add_argument("--port", type=int, default=1883, help="MQTT broker port (default: 1883)")
    p.add_argument("--id", "--node-id", dest="id", default="",
                   help="Node id (12-hex MAC printed at boot); subscribes only to pdm/<id>/#")
    p.add_argument("--replay", default="",
                   help="Path to a saved log/CSV to replay offline without hardware")
    p.add_argument("--speed", type=float, default=2.0,
                   help="Replay speed multiplier (default: 2.0; 0 = instant full plot)")
    p.add_argument("--save-png", default="",
                   help="Save a snapshot PNG and exit (for headless screenshots)")
    p.add_argument("--wait-s", type=float, default=3.0,
                   help="Seconds to collect MQTT messages when using --save-png in live mode")
    return p.parse_args(argv)


def main(argv=None) -> int:
    args = parse_args(argv)
    if args.replay:
        return run_replay(args)
    return run_live(args)


if __name__ == "__main__":
    raise SystemExit(main())
