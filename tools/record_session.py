#!/usr/bin/env python3
"""Record all 3 vibration classes (normal, imbalance, loose) in one serial session.

Wraps tools/log_to_csv.py validation and CSV writing, prompts the user between
classes, switches the firmware's runtime label over UART ("label <class>"), and
saves each class to data/raw/<source>_<label>_<session>.csv.

Usage:
    python tools/record_session.py --port COM7 --windows 150 --session day1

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
    p.add_argument("--settle", type=float, default=3.0,
                   help="Seconds to discard DATA lines after each label switch (default: 3)")
    p.add_argument("--session", default=default_session,
                   help="Session tag for output filenames (default: current timestamp)")
    p.add_argument("--out-dir", default="data/raw", help="Output directory (default: data/raw)")
    return p.parse_args()


def main():
    args = parse_args()
    if args.windows <= 0:
        sys.exit("--windows must be > 0")
    if args.settle < 0:
        sys.exit("--settle must be >= 0")

    try:
        import serial
    except ImportError:
        sys.exit("pyserial is missing: run  pip install pyserial")

    ser = serial.Serial(args.port, args.baud, timeout=0.5, write_timeout=2)
    print(f"Connected to {args.port} @ {args.baud} baud (session={args.session}, target={args.windows} windows/class)")

    results = []
    ack_failed = False
    try:
        for label in LABELS:
            input(f"\nSet up {label.upper()}, press Enter (or Ctrl+C to abort): ")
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
                target_windows=args.windows,
            )
            print_summary(counts, gaps)
            results.append((label, counts["saved"], out_path))
            if counts["saved"] < args.windows:
                print(f"Stopped early ({counts['saved']}/{args.windows} windows for {label}).")
                break
    except KeyboardInterrupt:
        print("\nSession aborted by user.")
    finally:
        ser.close()

    print("\nSession summary:")
    saved_paths = []
    for label, saved, path in results:
        print(f"  {label:10s}: {saved:4d} windows -> {path or '(none)'}")
        if path and saved > 0:
            saved_paths.append(path)

    if saved_paths:
        print("\nInspect with:")
        print(f"  python tools/inspect_data.py {' '.join(saved_paths)}")

    all_done = (not ack_failed
                and len(results) == len(LABELS)
                and all(saved >= args.windows for _, saved, _ in results))
    return 0 if all_done else 1


if __name__ == "__main__":
    sys.exit(main())
