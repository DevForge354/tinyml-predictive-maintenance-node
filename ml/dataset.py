"""Load and validate labeled vibration CSVs produced by tools/log_to_csv.py.

Groups rows by (file, window_id), validates that each window contains exactly
256 samples with contiguous seq numbers, and refuses to mix source=mock with
source=mpu6050 unless --allow-mock / allow_mock=True is passed.
"""

from __future__ import annotations

import argparse
from collections import defaultdict
import csv
from dataclasses import dataclass
import glob
import os
import re
import sys
from typing import Iterable, Sequence

import numpy as np

from features import NUM_AXES, WINDOW_SIZE

LABELS: tuple[str, ...] = ("normal", "imbalance", "loose")
LABEL_TO_INDEX: dict[str, int] = {lbl: idx for idx, lbl in enumerate(LABELS)}
VALID_SOURCES: tuple[str, ...] = ("mpu6050", "mock")
EXPECTED_HEADER: list[str] = [
    "source",
    "label",
    "window_id",
    "sample_idx",
    "seq",
    "t_us",
    "ax_g",
    "ay_g",
    "az_g",
]


@dataclass(frozen=True)
class WindowDataset:
    """Validated vibration windows and labels."""

    windows: np.ndarray        # shape (M, 256, 3), float32
    y: np.ndarray              # shape (M,), int64 (index in LABELS)
    labels: tuple[str, ...]    # length M
    sources: tuple[str, ...]   # length M
    files: tuple[str, ...]     # length M
    window_ids: np.ndarray     # shape (M,), int64


def load_csv_windows(
    csv_paths: Iterable[str | os.PathLike[str]],
    *,
    allow_mock: bool = False,
    expected_window_size: int = WINDOW_SIZE,
) -> WindowDataset:
    """Load one or more CSVs, group by (file, window_id), and validate contiguity.

    Raises ValueError if:
      - No paths or no windows are found
      - Any file header mismatches EXPECTED_HEADER
      - Any window has != expected_window_size samples or non-contiguous seq
      - Both source=mock and source=mpu6050 are present and allow_mock is False
    """
    paths = [os.fspath(p) for p in csv_paths]
    if not paths:
        raise ValueError("No CSV paths provided.")

    grouped: dict[tuple[str, int], list[tuple[str, str, int, int, float, float, float]]] = defaultdict(list)
    seen_sources: set[str] = set()

    for path in paths:
        if not os.path.isfile(path):
            raise FileNotFoundError(f"CSV file not found: {path}")
        abs_path = os.path.abspath(path)
        with open(abs_path, newline="", encoding="utf-8") as f:
            reader = csv.reader(f)
            header = next(reader, None)
            if header != EXPECTED_HEADER:
                raise ValueError(
                    f"{path}: unexpected header {header!r}, expected {EXPECTED_HEADER!r}"
                )
            for line_no, row in enumerate(reader, start=2):
                if not row:
                    continue
                if len(row) != len(EXPECTED_HEADER):
                    raise ValueError(f"{path}:{line_no}: expected 9 columns, got {len(row)}")
                src, lbl = row[0], row[1]
                if src not in VALID_SOURCES:
                    raise ValueError(f"{path}:{line_no}: unknown source {src!r}")
                if lbl not in LABEL_TO_INDEX:
                    raise ValueError(f"{path}:{line_no}: unknown label {lbl!r}")
                win_id = int(row[2])
                sample_idx = int(row[3])
                seq = int(row[4])
                ax = float(row[6])
                ay = float(row[7])
                az = float(row[8])
                seen_sources.add(src)
                grouped[(abs_path, win_id)].append((src, lbl, sample_idx, seq, ax, ay, az))

    if not grouped:
        raise ValueError("No windows found in provided CSVs.")

    if "mock" in seen_sources and "mpu6050" in seen_sources and not allow_mock:
        raise ValueError(
            "Refusing to mix source=mock and source=mpu6050 in the same dataset "
            "(pass --allow-mock to override)."
        )

    windows_list: list[np.ndarray] = []
    y_list: list[int] = []
    label_list: list[str] = []
    source_list: list[str] = []
    file_list: list[str] = []
    win_id_list: list[int] = []

    for (file_path, win_id), rows in grouped.items():
        if len(rows) != expected_window_size:
            raise ValueError(
                f"{file_path} window_id={win_id}: expected {expected_window_size} samples, "
                f"found {len(rows)}"
            )

        rows.sort(key=lambda r: r[2])  # sort by sample_idx
        win_sources = {r[0] for r in rows}
        win_labels = {r[1] for r in rows}
        if len(win_sources) != 1 or len(win_labels) != 1:
            raise ValueError(
                f"{file_path} window_id={win_id}: inconsistent source/label within window"
            )

        sample_indices = [r[2] for r in rows]
        if sample_indices != list(range(expected_window_size)):
            raise ValueError(
                f"{file_path} window_id={win_id}: sample_idx must be 0..{expected_window_size - 1}"
            )

        seqs = [r[3] for r in rows]
        seq0 = seqs[0]
        if seqs != [seq0 + i for i in range(expected_window_size)]:
            raise ValueError(
                f"{file_path} window_id={win_id}: non-contiguous seq numbers"
            )

        arr = np.array([[r[4], r[5], r[6]] for r in rows], dtype=np.float32)
        if arr.shape != (expected_window_size, NUM_AXES):
            raise AssertionError(f"Unexpected window shape {arr.shape}")

        lbl = next(iter(win_labels))
        src = next(iter(win_sources))
        windows_list.append(arr)
        y_list.append(LABEL_TO_INDEX[lbl])
        label_list.append(lbl)
        source_list.append(src)
        file_list.append(file_path)
        win_id_list.append(win_id)

    return WindowDataset(
        windows=np.stack(windows_list, axis=0).astype(np.float32),
        y=np.array(y_list, dtype=np.int64),
        labels=tuple(label_list),
        sources=tuple(source_list),
        files=tuple(file_list),
        window_ids=np.array(win_id_list, dtype=np.int64),
    )


def session_csv_paths(
    data_dir: str | os.PathLike[str],
    session: str,
    *,
    source: str = "mpu6050",
    labels: Sequence[str] = LABELS,
) -> list[str]:
    """Return top-level CSV paths `<data_dir>/<source>_<label>_<session>.csv`.

    Never recurses into subdirectories such as old_motor/ or rejected/.
    """
    base = os.fspath(data_dir)
    paths = [os.path.join(base, f"{source}_{lbl}_{session}.csv") for lbl in labels]
    return paths


def _natural_sort_key(text: str) -> list[tuple[int, int | str]]:
    parts = re.split(r"(\d+)", text)
    return [(0, int(p)) if p.isdigit() else (1, p) for p in parts if p]


def discover_sessions(
    data_dir: str | os.PathLike[str],
    *,
    source: str = "mpu6050",
    labels: Sequence[str] = LABELS,
) -> list[str]:
    """Discover complete top-level `<source>_<label>_<session>.csv` sessions.

    Scans only regular files directly inside `data_dir` (ignoring subdirectories
    such as old_motor/ and rejected/) and returns session names that have all
    requested labels, sorted naturally.
    """
    base = os.fspath(data_dir)
    if not os.path.isdir(base):
        raise FileNotFoundError(f"Data directory not found: {base}")

    label_alt = "|".join(re.escape(lbl) for lbl in labels)
    pattern = re.compile(rf"^{re.escape(source)}_({label_alt})_(.+)\.csv$")
    found: dict[str, set[str]] = defaultdict(set)

    with os.scandir(base) as entries:
        for entry in entries:
            if not entry.is_file():
                continue
            m = pattern.match(entry.name)
            if m:
                found[m.group(2)].add(m.group(1))

    required = set(labels)
    complete = [sess for sess, lbls in found.items() if required.issubset(lbls)]
    if not complete:
        raise ValueError(
            f"No complete {source}_<label>_<session>.csv sessions found in {base}"
        )
    return sorted(complete, key=_natural_sort_key)


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csvs", nargs="+", help="CSV file paths to validate and inspect")
    parser.add_argument(
        "--allow-mock",
        action="store_true",
        help="Allow mixing source=mock with source=mpu6050",
    )
    args = parser.parse_args(argv)

    expanded: list[str] = []
    for pat in args.csvs:
        matched = sorted(glob.glob(pat))
        expanded.extend(matched if matched else [pat])

    ds = load_csv_windows(expanded, allow_mock=args.allow_mock)
    counts = {lbl: int(np.sum(ds.y == idx)) for idx, lbl in enumerate(LABELS)}
    print(
        f"Loaded {ds.windows.shape[0]} valid windows of shape {ds.windows.shape[1:]} "
        f"(sources={sorted(set(ds.sources))}, counts={counts})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
