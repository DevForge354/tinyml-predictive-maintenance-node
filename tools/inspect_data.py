#!/usr/bin/env python3
"""Inspect recorded vibration CSVs and plot per-class time series and FFT spectra.

For one or more CSV files produced by tools/log_to_csv.py or tools/record_session.py:
  * Prints window counts, sample counts, window length, and estimated sample rate per label.
  * Plots one example time series per axis per class.
  * Plots the average single-sided FFT magnitude spectrum (Hann window, 0-500 Hz) per axis per class.
  * Saves PNGs to docs/figures/.

Usage:
    python tools/inspect_data.py data/raw/mpu6050_*_day1.csv
    python tools/inspect_data.py data/raw/mock_normal_test.csv data/raw/mock_imbalance_test.csv data/raw/mock_loose_test.csv
"""
import argparse
from collections import defaultdict
import csv
import glob
import os
import sys

import matplotlib
import numpy as np

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

from log_to_csv import HEADER, LABELS  # noqa: E402

AXES = ("ax_g", "ay_g", "az_g")
CLASS_COLORS = {
    "normal": "#1f77b4",
    "imbalance": "#d62728",
    "loose": "#2ca02c",
}


def expand_paths(patterns):
    paths = []
    for pat in patterns:
        matched = sorted(glob.glob(pat))
        paths.extend(matched if matched else [pat])
    seen = set()
    unique = []
    for p in paths:
        norm = os.path.normpath(p)
        if norm not in seen:
            seen.add(norm)
            unique.append(p)
    return unique


def load_windows(paths):
    """Load complete windows grouped by label from one or more CSV files."""
    grouped = defaultdict(list)  # (source, label, file_idx, window_id) -> list of rows
    sources = set()

    for file_idx, path in enumerate(paths):
        if not os.path.exists(path):
            sys.exit(f"File not found: {path}")
        with open(path, newline="") as f:
            r = csv.reader(f)
            head = next(r, None)
            if head != HEADER:
                sys.exit(f"{path}: unexpected header {head!r}, expected {HEADER!r}")
            for row in r:
                if not row:
                    continue
                src, label = row[0], row[1]
                win_id = int(row[2])
                sample_idx = int(row[3])
                t_us = int(row[5])
                ax, ay, az = float(row[6]), float(row[7]), float(row[8])
                sources.add(src)
                grouped[(src, label, file_idx, win_id)].append((sample_idx, t_us, ax, ay, az))

    if len(sources) > 1:
        print(f"WARNING: multiple sources found in input ({sorted(sources)}). "
              "Mock and real data should be inspected separately.")

    by_label = defaultdict(list)
    expected_n = None
    incomplete = 0

    for (src, label, _file_idx, win_id), rows in grouped.items():
        rows.sort(key=lambda x: x[0])
        n = len(rows)
        if expected_n is None:
            expected_n = n
        if n != expected_n or n < 4:
            incomplete += 1
            continue
        arr = np.array(rows, dtype=np.float64)
        t_us = arr[:, 1]
        dt_s = (t_us[-1] - t_us[0]) / 1e6
        fs_hz = (n - 1) / dt_s if dt_s > 0 else 1000.0
        by_label[label].append({
            "source": src,
            "window_id": win_id,
            "t_ms": (t_us - t_us[0]) / 1000.0,
            "axes": arr[:, 2:5],  # shape (N, 3)
            "fs_hz": fs_hz,
        })

    if incomplete:
        print(f"WARNING: skipped {incomplete} incomplete window(s) (length != {expected_n}).")

    return by_label, sorted(sources)


def compute_avg_fft(windows):
    """Compute average single-sided Hann-windowed FFT magnitude (0-500 Hz) per axis."""
    n = windows[0]["axes"].shape[0]
    fs_mean = float(np.mean([w["fs_hz"] for w in windows]))
    hann = np.hanning(n)
    scale = 2.0 / np.sum(hann)

    mags = np.zeros((len(windows), n // 2 + 1, 3), dtype=np.float64)
    for wi, w in enumerate(windows):
        sig = w["axes"] - np.mean(w["axes"], axis=0, keepdims=True)
        windowed = sig * hann[:, None]
        spec = np.abs(np.fft.rfft(windowed, axis=0)) * scale
        spec[0, :] *= 0.5
        if n % 2 == 0:
            spec[-1, :] *= 0.5
        mags[wi] = spec

    freqs = np.fft.rfftfreq(n, d=1.0 / fs_mean)
    mask = freqs <= 500.0
    return freqs[mask], np.mean(mags, axis=0)[mask], fs_mean


def infer_prefix(paths, sources):
    stems = [os.path.splitext(os.path.basename(p))[0] for p in paths]
    if len(stems) == 1:
        return stems[0]
    if len(sources) == 1:
        src = sources[0]
        sessions = set()
        for st in stems:
            parts = st.split("_", 2)
            if len(parts) == 3 and parts[0] == src and parts[1] in LABELS:
                sessions.add(parts[2])
        if len(sessions) == 1:
            return f"{src}_{next(iter(sessions))}"
        return f"{src}_combined"
    return "combined"


def ordered_labels(by_label):
    ordered = [lbl for lbl in LABELS if lbl in by_label]
    for lbl in sorted(by_label):
        if lbl not in ordered:
            ordered.append(lbl)
    return ordered


def plot_timeseries(plt, by_label, labels, out_path):
    n_cls = len(labels)
    fig, axes = plt.subplots(n_cls, 3, figsize=(13, 3.0 * n_cls), sharex=True, squeeze=False)

    col_lims = [[np.inf, -np.inf] for _ in range(3)]
    for row, lbl in enumerate(labels):
        ex = by_label[lbl][0]
        color = CLASS_COLORS.get(lbl, "#333333")
        for col in range(3):
            ax = axes[row, col]
            y = ex["axes"][:, col]
            ax.plot(ex["t_ms"], y, color=color, linewidth=0.9)
            ax.grid(True, alpha=0.3)
            col_lims[col][0] = min(col_lims[col][0], float(np.min(y)))
            col_lims[col][1] = max(col_lims[col][1], float(np.max(y)))
            if row == 0:
                ax.set_title(AXES[col])
            if col == 0:
                ax.set_ylabel(f"{lbl}\naccel (g)")
            if row == n_cls - 1:
                ax.set_xlabel("Time (ms)")

    for col in range(3):
        lo, hi = col_lims[col]
        pad = max((hi - lo) * 0.1, 0.02)
        for row in range(n_cls):
            axes[row, col].set_ylim(lo - pad, hi + pad)

    fig.suptitle("Example time series per class and axis", fontsize=12)
    fig.tight_layout()
    fig.savefig(out_path, dpi=150)
    plt.close(fig)


def plot_fft_grid(plt, fft_data, labels, out_path):
    n_cls = len(labels)
    fig, axes = plt.subplots(n_cls, 3, figsize=(13, 3.0 * n_cls), sharex=True, squeeze=False)

    col_max = [0.0, 0.0, 0.0]
    for row, lbl in enumerate(labels):
        freqs, avg_mag, _fs = fft_data[lbl]
        color = CLASS_COLORS.get(lbl, "#333333")
        for col in range(3):
            ax = axes[row, col]
            y = avg_mag[:, col]
            ax.plot(freqs, y, color=color, linewidth=1.0)
            ax.set_xlim(0, 500)
            ax.grid(True, alpha=0.3)
            col_max[col] = max(col_max[col], float(np.max(y)))
            pk_idx = int(np.argmax(y))
            ax.annotate(f"{freqs[pk_idx]:.0f} Hz",
                        xy=(freqs[pk_idx], y[pk_idx]),
                        xytext=(6, -4), textcoords="offset points",
                        fontsize=8, color=color)
            if row == 0:
                ax.set_title(AXES[col])
            if col == 0:
                ax.set_ylabel(f"{lbl}\n|FFT| (g)")
            if row == n_cls - 1:
                ax.set_xlabel("Frequency (Hz)")

    for col in range(3):
        ymax = max(col_max[col] * 1.15, 0.01)
        for row in range(n_cls):
            axes[row, col].set_ylim(0, ymax)

    fig.suptitle("Average FFT magnitude per class and axis (Hann window, 0-500 Hz)", fontsize=12)
    fig.tight_layout()
    fig.savefig(out_path, dpi=150)
    plt.close(fig)


def plot_fft_overlay(plt, fft_data, labels, out_path):
    fig, axes = plt.subplots(1, 3, figsize=(14, 4.0), sharex=True)
    for col in range(3):
        ax = axes[col]
        for lbl in labels:
            freqs, avg_mag, _fs = fft_data[lbl]
            ax.plot(freqs, avg_mag[:, col], label=lbl,
                    color=CLASS_COLORS.get(lbl, None), linewidth=1.1, alpha=0.85)
        ax.set_title(AXES[col])
        ax.set_xlim(0, 500)
        ax.set_xlabel("Frequency (Hz)")
        if col == 0:
            ax.set_ylabel("Mean |FFT| (g)")
        ax.grid(True, alpha=0.3)
        ax.legend(fontsize=8)

    fig.suptitle("Average FFT magnitude overlay (Hann window, 0-500 Hz)", fontsize=12)
    fig.tight_layout()
    fig.savefig(out_path, dpi=150)
    plt.close(fig)


def parse_args():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("csvs", nargs="+", help="One or more CSV paths (globs allowed)")
    p.add_argument("--out-dir", default="docs/figures", help="Output directory for PNGs (default: docs/figures)")
    p.add_argument("--prefix", default="", help="Filename prefix for saved PNGs")
    p.add_argument("--show", action="store_true", help="Display plots interactively as well as saving")
    return p.parse_args()


def main():
    args = parse_args()
    if not args.show:
        matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    paths = expand_paths(args.csvs)
    by_label, sources = load_windows(paths)
    if not by_label:
        sys.exit("No complete windows found.")

    labels = ordered_labels(by_label)
    print(f"Source(s): {', '.join(sources)}")
    print("Windows per label:")

    fft_data = {}
    for lbl in labels:
        wins = by_label[lbl]
        n = wins[0]["axes"].shape[0]
        freqs, avg_mag, fs_mean = compute_avg_fft(wins)
        fft_data[lbl] = (freqs, avg_mag, fs_mean)
        peaks = []
        for col, ax_name in enumerate(AXES):
            pk = int(np.argmax(avg_mag[:, col]))
            peaks.append(f"{ax_name}={freqs[pk]:.1f}Hz ({avg_mag[pk, col]:.4f}g)")
        print(f"  {lbl:10s}: {len(wins):4d} windows ({len(wins) * n} samples, "
              f"N={n}, fs={fs_mean:.1f} Hz) | peaks: {', '.join(peaks)}")

    os.makedirs(args.out_dir, exist_ok=True)
    prefix = args.prefix or infer_prefix(paths, sources)
    ts_path = os.path.join(args.out_dir, f"{prefix}_timeseries.png")
    fft_path = os.path.join(args.out_dir, f"{prefix}_fft.png")
    overlay_path = os.path.join(args.out_dir, f"{prefix}_fft_overlay.png")

    plot_timeseries(plt, by_label, labels, ts_path)
    plot_fft_grid(plt, fft_data, labels, fft_path)
    plot_fft_overlay(plt, fft_data, labels, overlay_path)

    print(f"Saved figures:\n  {ts_path}\n  {fft_path}\n  {overlay_path}")
    if args.show:
        plt.show()
    return 0


if __name__ == "__main__":
    sys.exit(main())
