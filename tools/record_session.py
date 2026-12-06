#!/usr/bin/env python3
"""Record all 3 vibration classes (normal, imbalance, loose) in one serial session.

Wraps tools/log_to_csv.py validation and CSV writing, prompts the user between
classes, switches the firmware's runtime label over UART ("label <class>"), and
saves each class to data/raw/<source>_<label>_<session>.csv.

Usage:
    python tools/record_session.py --port COM7 --windows 150 --session day1
    python tools/record_session.py --port COM7 --windows 150 --rounds 3 --settle 10 --session day1

With --rounds R, each class is recorded in R blocks of windows/R, in rotation
(normal, imbalance, loose, normal, ...), all appended to the same per-class CSV.
Motor speed drifts as it warms up; rotating the classes spreads that drift over
every class so a model cannot learn "time of recording" instead of the fault.

Close `idf.py monitor` first; only one program can open the serial port.
"""
import argparse
from datetime import datetime
import os
import sys
import time

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

from log_to_csv import LABELS, print_summary, record_windows  # noqa: E402


def iter_serial_lines(ser):
    """Yield decoded text lines from an open pyserial port."""
    while True:
        raw = ser.readline()
        if raw:
            yield raw.decode("ascii", errors="replace").strip()


def switch_label(ser, label, timeout_s=2.5):
    """Flush stale RX data, send `label <label>`, and wait for firmware ack."""
    ser.reset_input_buffer()
    cmd = f"label {label}\n".encode("ascii")
    ser.write(cmd)
    ser.flush()

    now = time.monotonic()
    deadline = now + timeout_s
    retry_at = now + timeout_s * 0.5
    retried = False
    while time.monotonic() < deadline:
        if not retried and time.monotonic() >= retry_at:
            # Retry once in case the first command collided with UART startup noise.
            ser.write(cmd)
            ser.flush()
            retried = True
        raw = ser.readline()
        if not raw:
            continue
        line = raw.decode("ascii", errors="replace").strip()
        if not line.startswith("DATA,"):
            if "stats:" in line or "health:" in line or line.startswith(("E (", "W (")):
                print(line)
            if ("Label changed:" in line or "Label set:" in line) and label in line:
                print(line)
                return True
    return False


def settle_stream(ser, settle_s):
    """Read and discard DATA lines for `settle_s` seconds after a label switch."""
    if settle_s <= 0:
        return
    print(f"Settling {settle_s:g} s (fan spin-up)...")
    deadline = time.monotonic() + settle_s
    while time.monotonic() < deadline:
        raw = ser.readline()
        if not raw:
            continue
        line = raw.decode("ascii", errors="replace").strip()
        if not line.startswith("DATA,"):
            if "stats:" in line or "health:" in line or line.startswith(("E (", "W (")):
                print(line)


def parse_args():
    default_session = datetime.now().strftime("%Y%m%d_%H%M%S")
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--port", required=True, help="Serial port, e.g. COM7 or /dev/ttyUSB0")
    p.add_argument("--baud", type=int, default=921600, help="Must match CONFIG_ESP_CONSOLE_UART_BAUDRATE")
    p.add_argument("--windows", type=int, default=150, help="Valid windows to record per class (default: 150)")
    p.add_argument("--rounds", type=int, default=1,
                   help="Split each class into this many rotating blocks (default: 1)")
    p.add_argument("--settle", type=float, default=3.0,
                   help="Seconds to discard DATA lines after each label switch (default: 3)")
    p.add_argument("--session", default=default_session,
                   help="Session tag for output filenames (default: current timestamp)")
    p.add_argument("--out-dir", default="data/raw", help="Output directory (default: data/raw)")
    p.add_argument("--classes", nargs="+", choices=LABELS, default=list(LABELS),
                   help="Record only these classes, e.g. to finish an interrupted session: "
                        "--classes imbalance loose (default: all three)")
    return p.parse_args()


def main():
    args = parse_args()
    if args.windows <= 0:
        sys.exit("--windows must be > 0")
    if args.settle < 0:
        sys.exit("--settle must be >= 0")
    if not 1 <= args.rounds <= args.windows:
        sys.exit("--rounds must be between 1 and --windows")
    classes = [lbl for lbl in LABELS if lbl in args.classes]  # keep the standard order

    # Refuse to append to an earlier run of the same session/class: after a board
    # reset window_id restarts at 0, so two runs in one file would collide. Files of
    # classes not being recorded now are left alone (finishing a session is allowed).
    if os.path.isdir(args.out_dir):
        old = sorted(f for f in os.listdir(args.out_dir)
                     if f.endswith(f"_{args.session}.csv")
                     and any(f"_{lbl}_" in f for lbl in classes))
        if old:
            sys.exit(f"Session '{args.session}' already has files in {args.out_dir}: "
                     f"{', '.join(old)}. Use a new --session name, or delete them first.")

    # Block sizes per round, e.g. 150 windows / 4 rounds -> 38, 38, 37, 37.
    blocks = [args.windows // args.rounds + (1 if r < args.windows % args.rounds else 0)
              for r in range(args.rounds)]

    try:
        import serial
    except ImportError:
        sys.exit("pyserial is missing: run  pip install pyserial")

    ser = serial.Serial(args.port, args.baud, timeout=0.5, write_timeout=2)
    print(f"Connected to {args.port} @ {args.baud} baud (session={args.session}, "
          f"target={args.windows} windows/class in {args.rounds} round(s))")

    saved = {lbl: 0 for lbl in classes}
    paths = {lbl: None for lbl in classes}
    ack_failed = False
    stopped = False
    try:
        for r, block in enumerate(blocks):
            for label in classes:
                prefix = f"Round {r + 1}/{args.rounds}: " if args.rounds > 1 else ""
                input(f"\n{prefix}Set up {label.upper()} ({block} windows), "
                      "press Enter (or Ctrl+C to abort): ")
                if not switch_label(ser, label):
                    print(f"Firmware did not confirm 'label {label}'. "
                          "Is the firmware flashed and the port correct?", file=sys.stderr)
                    ack_failed = True
                    break
                settle_stream(ser, args.settle)
                counts, gaps, out_path = record_windows(
                    iter_serial_lines(ser),
                    expected_label=label,
                    out_path_fn=lambda src, lbl=label: os.path.join(
                        args.out_dir, f"{src}_{lbl}_{args.session}.csv"
                    ),
                    target_windows=block,
                )
                print_summary(counts, gaps)
                saved[label] += counts["saved"]
                paths[label] = paths[label] or out_path
                if counts["saved"] < block:
                    print(f"Stopped early ({counts['saved']}/{block} windows for {label}).")
                    stopped = True
                    break
            if ack_failed or stopped:
                break
    except KeyboardInterrupt:
        print("\nSession aborted by user.")
    finally:
        ser.close()

    print("\nSession summary:")
    saved_paths = []
    for label in classes:
        path = paths[label]
        print(f"  {label:10s}: {saved[label]:4d} windows -> {path or '(none)'}")
        if path and saved[label] > 0:
            saved_paths.append(path)

    if saved_paths:
        print("\nInspect with:")
        print(f"  python tools/inspect_data.py {' '.join(saved_paths)}")

    all_done = not ack_failed and all(saved[lbl] >= args.windows for lbl in classes)
    return 0 if all_done else 1


if __name__ == "__main__":
    sys.exit(main())
