#!/usr/bin/env python3
"""Generate portfolio figures from existing live-test and LOSO training data.

Outputs (by default into docs/figures/):
  - live2_confusion_matrices.png   from data/live/results_live2.csv (NN & Tree)
  - loso_per_session_accuracy.png  from ml/out/training_summary.json

Usage:
    python tools/plot_results.py
"""
from __future__ import annotations

import argparse
import csv
import json
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

LABELS = ("normal", "imbalance", "loose")
PREDS = ("normal", "imbalance", "loose", "idle")


def load_live_csv(path: str) -> list[dict]:
    with open(path, newline="", encoding="utf-8") as f:
        return list(csv.DictReader(f))


def build_confusion(rows: list[dict], key: str) -> np.ndarray:
    mat = np.zeros((len(LABELS), len(PREDS)), dtype=int)
    for r in rows:
        lbl = r["label"]
        pred = r[key]
        if lbl in LABELS and pred in PREDS:
            mat[LABELS.index(lbl), PREDS.index(pred)] += 1
    return mat


def plot_live_confusion(rows: list[dict], out_path: str) -> None:
    primary = rows[0]["model"]
    other = "tree" if primary == "nn" else "nn"
    panels = [
        ("pred" if primary == "nn" else "other_pred", "int8 Neural Network (TFLite Micro, 17 features)"),
        ("other_pred" if other == "tree" else "pred", "Decision Tree Baseline (Model A, depth 3)"),
    ]

    fig, axes = plt.subplots(1, 2, figsize=(11.5, 4.7), sharey=True)
    im = None
    for ax, (col_key, title) in zip(axes, panels):
        mat = build_confusion(rows, col_key)
        row_sums = mat.sum(axis=1, keepdims=True)
        pct = np.where(row_sums > 0, mat / row_sums * 100.0, 0.0)
        total = int(mat.sum())
        correct = int(sum(mat[i, i] for i in range(len(LABELS))))
        acc = correct / total * 100.0 if total else 0.0

        im = ax.imshow(pct, cmap="Blues", vmin=0.0, vmax=100.0, aspect="auto")
        ax.set_xticks(range(len(PREDS)))
        ax.set_xticklabels(PREDS)
        ax.set_yticks(range(len(LABELS)))
        ax.set_yticklabels(LABELS)
        ax.set_xlabel("Predicted class")
        ax.set_title(f"{title}\nAccuracy: {acc:.1f}% ({correct}/{total})", fontsize=10.5, fontweight="bold")

        for i in range(mat.shape[0]):
            for j in range(mat.shape[1]):
                val = mat[i, j]
                p = pct[i, j]
                color = "white" if p >= 55.0 else "#1a1a1a"
                txt = f"{val}\n({p:.1f}%)" if val > 0 else "0"
                ax.text(j, i, txt, ha="center", va="center", color=color, fontsize=9.5,
                        fontweight="bold" if i == j else "normal")

        # Subtle vertical separator before the 'idle' column
        ax.axvline(2.5, color="#888888", linestyle="--", linewidth=1.0)

    axes[0].set_ylabel("True class (60 windows each)")
    fig.suptitle("Live Hardware Classification on Replacement Motor & Rebuild (live2, 180 windows)",
                 fontsize=12, fontweight="bold", y=0.98)
    fig.text(0.5, 0.015,
             "Note: 'idle' windows (motor briefly stalled) are counted as wrong in accuracy; one held-out session (60–99% LOSO spread).",
             ha="center", fontsize=8.5, color="#444444")
    fig.subplots_adjust(left=0.09, right=0.90, top=0.81, bottom=0.17, wspace=0.14)
    cbar_ax = fig.add_axes([0.92, 0.17, 0.018, 0.64])
    fig.colorbar(im, cax=cbar_ax, label="Row recall (%)")

    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    fig.savefig(out_path, dpi=160)
    plt.close(fig)


def plot_loso_accuracy(summary_path: str, out_path: str) -> None:
    with open(summary_path, encoding="utf-8") as f:
        summary = json.load(f)

    sessions = summary["sessions"]
    x_labels = sessions + ["Mean LOSO"]
    loso = summary["ablation_loso"]

    series = [
        ("ori_indep", "nn_int8_acc", "nn_int8_mean_acc", "ori_indep (17) int8 NN [deployed]", "#1f77b4"),
        ("ori_indep", "dt_acc", "dt_mean_acc", "ori_indep (17) Decision Tree", "#ff7f0e"),
        ("per_axis", "nn_int8_acc", "nn_int8_mean_acc", "per_axis (39) int8 NN", "#2ca02c"),
        ("both", "nn_int8_acc", "nn_int8_mean_acc", "both (56) int8 NN", "#9467bd"),
    ]

    x = np.arange(len(x_labels), dtype=float)
    x[-1] += 0.35  # visually separate Mean LOSO from individual sessions
    width = 0.19

    fig, ax = plt.subplots(figsize=(11.0, 5.0))
    offsets = np.linspace(-1.5 * width, 1.5 * width, len(series))

    for idx, (feat_set, sess_key, mean_key, label, color) in enumerate(series):
        blk = loso[feat_set]
        vals = [blk["per_session"][s][sess_key] * 100.0 for s in sessions]
        vals.append(blk[mean_key] * 100.0)
        bars = ax.bar(x + offsets[idx], vals, width=width, label=label, color=color, edgecolor="white", linewidth=0.6)
        for bar, v in zip(bars, vals):
            ax.text(bar.get_x() + bar.get_width() / 2.0, v + 1.2, f"{v:.1f}%",
                    ha="center", va="bottom", fontsize=7.6, rotation=0)

    deployed_mean = loso["ori_indep"]["nn_int8_mean_acc"] * 100.0
    ax.axhline(deployed_mean, color="#1f77b4", linestyle="--", linewidth=1.0, alpha=0.65)
    ax.axvline(len(sessions) - 0.32, color="#aaaaaa", linestyle=":", linewidth=1.2)

    ax.set_xticks(x)
    ax.set_xticklabels(x_labels, fontsize=10)
    ax.set_ylim(0, 110)
    ax.set_ylabel("Held-out Accuracy (%)")
    ax.set_title("Leave-One-Session-Out (LOSO) Held-Out Accuracy Across 4 Independent Rig Rebuilds\n"
                 f"(1,744 running windows after idle filter; deployed int8 NN mean {deployed_mean:.1f}%, range 59.8%–99.3%)",
                 fontsize=11, fontweight="bold")
    ax.grid(axis="y", alpha=0.3)
    ax.legend(loc="upper left", ncol=2, fontsize=8.8, framealpha=0.9)

    fig.tight_layout()
    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    fig.savefig(out_path, dpi=160)
    plt.close(fig)


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--live-csv", default=os.path.join("data", "live", "results_live2.csv"))
    p.add_argument("--summary", default=os.path.join("ml", "out", "training_summary.json"))
    p.add_argument("--out-dir", default=os.path.join("docs", "figures"))
    args = p.parse_args()

    live_out = os.path.join(args.out_dir, "live2_confusion_matrices.png")
    loso_out = os.path.join(args.out_dir, "loso_per_session_accuracy.png")

    rows = load_live_csv(args.live_csv)
    plot_live_confusion(rows, live_out)
    plot_loso_accuracy(args.summary, loso_out)
    print(f"Saved:\n  {live_out}\n  {loso_out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
