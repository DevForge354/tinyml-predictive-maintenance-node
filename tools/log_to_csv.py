#!/usr/bin/env python3
"""Record DATA windows from the ESP32 into a labeled, validated CSV file.

Firmware line format (version 2, see components/pipeline/include/pipeline.h):
    DATA,2,<source>,<label>,<window_id>,<first_seq>,<n>,<t_first_us>,<t_last_us>,<lsb_per_g>,
         ax0,ay0,az0,...,*<CRC32>

Every window is checked before it is written:
  * CRC32 must match       -> otherwise "corrupt" (UART noise, partial line)
  * value count == 3 * n   -> otherwise "malformed"
  * label == --label       -> otherwise "wrong_label" (you forgot to re-flash)
  * source must match the source already in the output file (mock vs real are
    never mixed in one file)
Rejected windows are counted and NOT written. Windows are gap-free by
construction (the firmware discards windows with lost samples); a jump in
first_seq between windows is reported as a gap but both windows remain valid.

CSV output, long format, one row per sample:
    source,label,window_id,sample_idx,seq,t_us,ax_g,ay_g,az_g
  t_us is interpolated linearly between the measured first and last sample
  timestamps of the window (the firmware does not send all 256 timestamps).

Usage:
    pip install pyserial
    python tools/log_to_csv.py --port COM7 --label normal --out data/raw/real_normal_day1.csv --windows 150
    python tools/log_to_csv.py --replay monitor_capture.txt --label normal --out test.csv

Close `idf.py monitor` first; only one program can open the serial port.
"""
import argparse
import csv
import os
import sys
import time
import zlib

LABELS = ("normal", "imbalance", "loose")
SOURCES = ("mock", "mpu6050")
FORMAT_VERSION = "2"
HEADER = ["source", "label", "window_id", "sample_idx", "seq", "t_us", "ax_g", "ay_g", "az_g"]


class Reject(Exception):
    """A DATA line that must not be written. .reason is a counter key."""

    def __init__(self, reason, detail=""):
        super().__init__(detail)
        self.reason = reason


def parse_data_line(line):
    """Parse and validate one DATA line. Returns a dict or raises Reject."""
    star = line.rfind(",*")
    if star < 0:
        raise Reject("corrupt", "no CRC field")
    body, crc_txt = line[:star], line[star + 2:]
    try:
        crc = int(crc_txt, 16)
    except ValueError:
        raise Reject("corrupt", f"bad CRC text {crc_txt!r}")
    if zlib.crc32(body.encode("ascii", errors="replace")) != crc:
        raise Reject("corrupt", "CRC mismatch")

    p = body.split(",")
    if len(p) < 10 or p[0] != "DATA":
        raise Reject("malformed", "short header")
    if p[1] != FORMAT_VERSION:
        raise Reject("malformed", f"format version {p[1]}, expected {FORMAT_VERSION}")
    try:
        w = {
            "source": p[2],
            "label": p[3],
            "window_id": int(p[4]),
            "first_seq": int(p[5]),
            "n": int(p[6]),
            "t_first_us": int(p[7]),
            "t_last_us": int(p[8]),
            "lsb_per_g": int(p[9]),
            "values": [int(v) for v in p[10:]],
        }
    except ValueError as e:
        raise Reject("malformed", str(e))
    if w["source"] not in SOURCES:
        raise Reject("malformed", f"unknown source {w['source']!r}")
    if w["n"] < 2 or len(w["values"]) != 3 * w["n"] or w["lsb_per_g"] <= 0:
        raise Reject("malformed", f"{len(w['values'])} values for n={w['n']}")
    if w["t_last_us"] <= w["t_first_us"]:
        raise Reject("malformed", "timestamps not increasing")
    return w


def existing_source(path):
    """Source recorded in an existing output file, or None for a new/empty file."""
    if not os.path.exists(path) or os.path.getsize(path) == 0:
        return None
    with open(path, newline="") as f:
        r = csv.reader(f)
        head = next(r, None)
        if head != HEADER:
            sys.exit(f"{path} exists but has a different column layout. Use a new file.")
        row = next(r, None)
        return row[0] if row else None


def line_source(args):
    """Yield text lines from the serial port or a replay file."""
    if args.replay:
        with open(args.replay, encoding="ascii", errors="replace") as f:
            for line in f:
                yield line.strip()
        return
    try:
        import serial
    except ImportError:
        sys.exit("pyserial is missing: run  pip install pyserial")
    ser = serial.Serial(args.port, args.baud, timeout=1)
    print(f"Listening on {args.port} @ {args.baud} baud")
    try:
        while True:
            raw = ser.readline()
            if raw:
                yield raw.decode("ascii", errors="replace").strip()
    finally:
        ser.close()


def parse_args():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    src = p.add_mutually_exclusive_group(required=True)
    src.add_argument("--port", help="Serial port, e.g. COM7 or /dev/ttyUSB0")
    src.add_argument("--replay", help="Parse a saved text capture instead of a live port")
    p.add_argument("--baud", type=int, default=921600, help="Must match CONFIG_ESP_CONSOLE_UART_BAUDRATE")
    p.add_argument("--label", required=True, choices=LABELS, help="Class you are recording right now")
    p.add_argument("--out", required=True, help="Output CSV (appended to if it exists)")
    p.add_argument("--windows", type=int, default=0, help="Stop after N valid windows (0 = until Ctrl+C)")
    return p.parse_args()


def write_window_rows(writer, win):
    """Write all samples of one validated window to a CSV writer."""
    n = win["n"]
    scale = win["lsb_per_g"]
    t0_us, span = win["t_first_us"], win["t_last_us"] - win["t_first_us"]
    v = win["values"]
    for i in range(n):
        writer.writerow([
            win["source"], win["label"], win["window_id"], i,
            win["first_seq"] + i, t0_us + round(i * span / (n - 1)),
            f"{v[3 * i] / scale:.6f}", f"{v[3 * i + 1] / scale:.6f}",
            f"{v[3 * i + 2] / scale:.6f}",
        ])


def record_windows(lines, expected_label, out_path=None, out_path_fn=None, target_windows=0):
    """Validate and write DATA windows matching `expected_label` from `lines`.

    Provide either `out_path` or `out_path_fn(source)` (resolved from the first
    accepted window's source). Returns (counts, seq_gap_samples, resolved_path).
    """
    if (out_path is None) == (out_path_fn is None):
        raise ValueError("Specify exactly one of out_path or out_path_fn")

    counts = {"saved": 0, "corrupt": 0, "malformed": 0, "wrong_label": 0, "wrong_source": 0}
    seq_gap_samples = 0
    next_seq = None
    announced = False
    t0 = time.time()

    file_handle = None
    writer = None
    file_source = None
    resolved_path = out_path

    def open_output(path):
        nonlocal file_handle, writer, file_source, resolved_path
        resolved_path = path
        out_dir = os.path.dirname(os.path.abspath(path))
        os.makedirs(out_dir, exist_ok=True)
        file_source = existing_source(path)
        file_handle = open(path, "a", newline="")
        writer = csv.writer(file_handle)
        if file_source is None and file_handle.tell() == 0:
            writer.writerow(HEADER)

    if out_path is not None:
        open_output(out_path)

    try:
        for line in lines:
            if not line.startswith("DATA,"):
                if "stats:" in line or "health:" in line or line.startswith(("E (", "W (")):
                    print(line)
                continue
            try:
                win = parse_data_line(line)
                if win["label"] != expected_label:
                    raise Reject("wrong_label", f"firmware says {win['label']!r}, expected {expected_label!r}")
                if resolved_path is None:
                    open_output(out_path_fn(win["source"]))
                if file_source and win["source"] != file_source:
                    raise Reject("wrong_source",
                                 f"{resolved_path} holds {file_source!r} data, this is {win['source']!r}")
            except Reject as r:
                counts[r.reason] += 1
                if r.reason in ("wrong_label", "wrong_source") and counts[r.reason] == 1:
                    print(f"REJECTED: {r}. Fix this, these windows are not being saved.")
                continue

            if not announced:
                kind = "SIMULATED (mock)" if win["source"] == "mock" else "REAL sensor (mpu6050)"
                print(f"Recording {kind} data, label={win['label']} -> {resolved_path}")
                announced = True
            file_source = file_source or win["source"]

            if next_seq is not None and win["first_seq"] != next_seq:
                gap = win["first_seq"] - next_seq
                seq_gap_samples += gap
                print(f"note: {gap} samples missing before window {win['window_id']} "
                      "(windows themselves are intact)")
            next_seq = win["first_seq"] + win["n"]

            write_window_rows(writer, win)
            counts["saved"] += 1
            if counts["saved"] % 10 == 0:
                rate = counts["saved"] / max(time.time() - t0, 1e-6)
                print(f"  {counts['saved']} windows saved ({rate:.1f}/s)")
            if target_windows and counts["saved"] >= target_windows:
                break
    except KeyboardInterrupt:
        pass
    finally:
        if file_handle is not None:
            file_handle.close()

    return counts, seq_gap_samples, resolved_path


def print_summary(counts, seq_gap_samples):
    rejected = sum(v for k, v in counts.items() if k != "saved")
    print(f"Done: {counts['saved']} windows saved, {rejected} rejected "
          f"(corrupt={counts['corrupt']} malformed={counts['malformed']} "
          f"wrong_label={counts['wrong_label']} wrong_source={counts['wrong_source']}), "
          f"{seq_gap_samples} samples missing between windows.")


def main():
    args = parse_args()
    counts, seq_gap_samples, _ = record_windows(
        line_source(args),
        expected_label=args.label,
        out_path=args.out,
        target_windows=args.windows,
    )
    print_summary(counts, seq_gap_samples)
    return 0 if counts["saved"] else 1


if __name__ == "__main__":
    sys.exit(main())
