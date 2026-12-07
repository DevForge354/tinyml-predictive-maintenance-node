#!/usr/bin/env python3
"""Live test of the on-device classifiers on the real fan (Phase 3B).

For each class it asks you to set the fan up, switches the firmware's label over
UART (the label is only the ground truth here; the firmware does not use it to
classify), waits --settle seconds, then collects --windows RESULT lines. Every
RESULT line carries the primary model's class AND the other model's class
(CONFIG_PROJECT_COMPARE_MODELS), so both models are scored on the same windows.

Prints per-class accuracy, confusion matrices for both models, fault EVENTs per
class, and latency; saves every RESULT line to a CSV.

Usage:
    py tools/live_eval.py --port COM3 --windows 60 --settle 10 --session live1

Close `idf.py monitor` first. Use a session the model was NOT trained on (a new
rebuild of the rig), or the accuracy is not a held-out result.
"""
import argparse
import csv
import os
import sys
import time

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

from record_session import switch_label  # noqa: E402

LABELS = ("normal", "imbalance", "loose")
PREDS = LABELS + ("idle",)   # "idle": the firmware saw no running motor (counts as wrong here)
FIELDS = ("window_id", "pred", "p_normal", "p_imbalance", "p_loose", "health",
          "infer_us", "label", "model", "other_pred")


def parse_result_line(line):
    """RESULT,<id>,<class>,<p0>,<p1>,<p2>,<health>,<us>,<label>,<model>,<other> -> dict or None."""
    parts = line.strip().split(",")
    if len(parts) != 11 or parts[0] != "RESULT":
        return None
    try:
        row = dict(zip(FIELDS, parts[1:]))
        row["window_id"] = int(row["window_id"])
        for k in ("p_normal", "p_imbalance", "p_loose", "health"):
            row[k] = float(row[k])
        row["infer_us"] = int(row["infer_us"])
    except ValueError:
        return None
    if row["pred"] not in PREDS or row["label"] not in LABELS:
        return None
    return row


def confusion(rows, key):
    m = [[0] * len(PREDS) for _ in LABELS]
    for r in rows:
        if r[key] in PREDS:
            m[LABELS.index(r["label"])][PREDS.index(r[key])] += 1
    return m


def print_report(rows, events):
    if not rows:
        print("No RESULT lines collected.")
        return
    model = rows[0]["model"]
    other = "tree" if model == "nn" else "nn"
    for key, name in (("pred", model), ("other_pred", other)):
        m = confusion(rows, key)
        n = sum(map(sum, m))
        if n == 0:
            print(f"\n{name}: no predictions (is CONFIG_PROJECT_COMPARE_MODELS on?)")
            continue
        acc = sum(m[i][i] for i in range(3)) / n
        print(f"\nModel {name}: accuracy {acc * 100:.1f} % ({sum(m[i][i] for i in range(3))}/{n})")
        print("  true \\ pred    " + "".join(f"{l:>11s}" for l in PREDS) + "   recall")
        for i, lbl in enumerate(LABELS):
            tot = sum(m[i])
            rec = f"{m[i][i] / tot * 100:6.1f} %" if tot else "     -"
            print(f"  {lbl:14s}" + "".join(f"{v:11d}" for v in m[i]) + f"   {rec}")
    us = sorted(r["infer_us"] for r in rows if r["pred"] != "idle") or [0]
    print(f"\n{model} latency: min {us[0]} / median {us[len(us) // 2]} / max {us[-1]} us")
    for lbl in LABELS:
        h = [r["health"] for r in rows if r["label"] == lbl]
        if h:
            print(f"  {lbl:10s}: mean health {sum(h) / len(h):5.1f}, events {events.get(lbl, [])}")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--port", required=True)
    p.add_argument("--baud", type=int, default=921600)
    p.add_argument("--windows", type=int, default=60, help="RESULT lines per class (default 60, ~15 s)")
    p.add_argument("--settle", type=float, default=10.0, help="Seconds ignored after each switch")
    p.add_argument("--session", required=True, help="Name for the output CSV, e.g. live1")
    p.add_argument("--out-dir", default=os.path.join("data", "live"))
    args = p.parse_args()

    import serial  # pyserial

    os.makedirs(args.out_dir, exist_ok=True)
    out_path = os.path.join(args.out_dir, f"results_{args.session}.csv")
    if os.path.exists(out_path):
        sys.exit(f"{out_path} already exists. Use a new --session name.")

    ser = serial.Serial(args.port, args.baud, timeout=0.5)
    rows, events = [], {}
    try:
        for lbl in LABELS:
            input(f"\nSet up {lbl.upper()}, switch the fan on, press Enter (Ctrl+C aborts): ")
            if not switch_label(ser, lbl):
                sys.exit(f"Firmware did not confirm 'label {lbl}'. Is the new firmware flashed?")
            # Settle, but keep EVENT lines: a real fault event fires ~3 windows (<1 s)
            # after the switch, i.e. inside the settle time.
            deadline = time.monotonic() + args.settle
            while time.monotonic() < deadline:
                raw = ser.readline()
                line = raw.decode("ascii", errors="replace").strip() if raw else ""
                if line.startswith("EVENT,"):
                    events.setdefault(lbl, []).append(",".join(line.split(",")[2:4]))
            got = 0
            last = time.monotonic()
            while got < args.windows:
                raw = ser.readline()
                if not raw:
                    if time.monotonic() - last > 5:
                        sys.exit("No RESULT lines for 5 s: is the sensor running? (check 'health' lines)")
                    continue
                line = raw.decode("ascii", errors="replace").strip()
                if line.startswith("EVENT,"):
                    events.setdefault(lbl, []).append(",".join(line.split(",")[2:4]))
                    continue
                row = parse_result_line(line)
                if row is None or row["label"] != lbl:
                    continue
                rows.append(row)
                got += 1
                last = time.monotonic()
                print(f"\r  {lbl}: {got}/{args.windows}  last={row['pred']:9s} health={row['health']:5.1f}",
                      end="", flush=True)
            print()
    except KeyboardInterrupt:
        print("\nAborted; reporting what was collected.")
    finally:
        ser.close()

    with open(out_path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=FIELDS)
        w.writeheader()
        w.writerows(rows)
    print(f"\nSaved {len(rows)} results -> {out_path}")
    print_report(rows, events)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
