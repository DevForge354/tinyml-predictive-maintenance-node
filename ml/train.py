"""Train baseline (Decision Tree) and TinyML (Keras -> int8 TFLite) models.

Leave-One-Session-Out (LOSO) evaluation across all complete sessions discovered
in data/raw/ (`mpu6050_<label>_<session>.csv`, ignoring subdirectories):
  - For each session, train on all other sessions and test on the held-out session.
  - Hyperparameters are tuned by session-grouped CV inside the training sessions only.
  - Standardisation and TFLite int8 calibration use the training sessions only.
  - Runs an ablation across:
      (a) per_axis  (39 features, Phase 2B without_dom_freq)
      (b) ori_indep (17 orientation-independent features)
      (c) both      (56 features, per_axis + ori_indep)
  - Trains the selected feature set on ALL sessions and exports model_int8.tflite,
    model_float.keras, model_data.h, norm_params.h, and training_summary.json.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import json
import os
import sys
from typing import Sequence

# Silence verbose TF C++ logs before importing tensorflow.
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "2")

import numpy as np
from sklearn.metrics import accuracy_score, confusion_matrix, precision_recall_fscore_support
from sklearn.model_selection import LeaveOneGroupOut, StratifiedKFold
from sklearn.tree import DecisionTreeClassifier, export_text
import tensorflow as tf

from dataset import (
    LABELS,
    WindowDataset,
    discover_sessions,
    load_csv_windows,
    session_csv_paths,
)
from features import (
    BOTH_INDICES,
    DOM_FREQ_INDICES,
    FEATURE_NAMES,
    NUM_FEATURES,
    ORI_INDEP_INDICES,
    IDLE_TOTAL_POWER_LOG10,
    PER_AXIS_INDICES,
    extract_features_batch,
    running_mask,
)

SEED = 42

ABLATION_SETS: tuple[tuple[str, tuple[int, ...]], ...] = (
    ("per_axis", PER_AXIS_INDICES),
    ("ori_indep", ORI_INDEP_INDICES),
    ("both", BOTH_INDICES),
)
ABLATION_MAP: dict[str, tuple[int, ...]] = dict(ABLATION_SETS)


@dataclass(frozen=True)
class EvalResult:
    name: str
    accuracy: float
    precisions: tuple[float, ...]
    recalls: tuple[float, ...]
    confusion: list[list[int]]



def c_float(v) -> str:
    """Format a float32 as a C literal: 9 significant digits round-trip exactly,
    and integers get '.0' ("0f" is not valid C, "0.0f" is)."""
    s = f"{float(v):.9g}"
    if not any(ch in s for ch in ".eE"):
        s += ".0"
    return s + "f"

def compute_metrics(name: str, y_true: np.ndarray, y_pred: np.ndarray) -> EvalResult:
    acc = float(accuracy_score(y_true, y_pred))
    prec, rec, _, _ = precision_recall_fscore_support(
        y_true, y_pred, labels=list(range(len(LABELS))), zero_division=0
    )
    cm = confusion_matrix(y_true, y_pred, labels=list(range(len(LABELS))))
    return EvalResult(
        name=name,
        accuracy=acc,
        precisions=tuple(float(v) for v in prec),
        recalls=tuple(float(v) for v in rec),
        confusion=cm.tolist(),
    )


def print_confusion(cm: list[list[int]], indent: str = "    ") -> None:
    print(f"{indent}Confusion matrix (rows=true, cols=pred; order: {', '.join(LABELS)}):")
    for idx, lbl in enumerate(LABELS):
        row = " ".join(f"{v:4d}" for v in cm[idx])
        print(f"{indent}  {lbl:10s} [{row}]")


def print_eval_result(res: EvalResult) -> None:
    print(f"  {res.name}: accuracy = {res.accuracy * 100:.4f}% ({res.accuracy:.6f})")
    for idx, lbl in enumerate(LABELS):
        print(
            f"    {lbl:10s} -> precision={res.precisions[idx]:.6f}, "
            f"recall={res.recalls[idx]:.6f}"
        )
    print_confusion(res.confusion, indent="    ")


def fit_standardiser(X_train: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    mean = np.mean(X_train, axis=0).astype(np.float32)
    std = np.std(X_train, axis=0).astype(np.float32)
    std = np.where(std < np.float32(1e-8), np.float32(1.0), std).astype(np.float32)
    return mean, std


def apply_standardiser(X: np.ndarray, mean: np.ndarray, std: np.ndarray) -> np.ndarray:
    return ((X.astype(np.float32) - mean) / std).astype(np.float32)


def _cv_splits(
    X_train: np.ndarray, y_train: np.ndarray, groups: np.ndarray | None
) -> list[tuple[np.ndarray, np.ndarray]]:
    """Use LeaveOneGroupOut across training sessions when >= 2 sessions exist."""
    if groups is not None and len(np.unique(groups)) >= 2:
        logo = LeaveOneGroupOut()
        return list(logo.split(X_train, y_train, groups))
    skf = StratifiedKFold(n_splits=5, shuffle=True, random_state=SEED)
    return list(skf.split(X_train, y_train))


def tune_decision_tree_cv(
    X_train: np.ndarray, y_train: np.ndarray, groups: np.ndarray | None = None
) -> tuple[dict, float]:
    splits = _cv_splits(X_train, y_train, groups)
    best_params = {"max_depth": 4, "min_samples_leaf": 1}
    best_cv = -1.0

    for max_depth in (2, 3, 4):
        for min_leaf in (1, 3, 5, 10):
            accs = []
            for tr_idx, va_idx in splits:
                clf = DecisionTreeClassifier(
                    max_depth=max_depth,
                    min_samples_leaf=min_leaf,
                    random_state=SEED,
                )
                clf.fit(X_train[tr_idx], y_train[tr_idx])
                pred = clf.predict(X_train[va_idx])
                accs.append(accuracy_score(y_train[va_idx], pred))
            mean_acc = float(np.mean(accs))
            if mean_acc > best_cv:
                best_cv = mean_acc
                best_params = {"max_depth": max_depth, "min_samples_leaf": min_leaf}

    return best_params, best_cv


def build_keras_model(n_features: int, l2_reg: float, lr: float) -> tf.keras.Model:
    reg = tf.keras.regularizers.l2(l2_reg) if l2_reg > 0.0 else None
    model = tf.keras.Sequential(
        [
            tf.keras.layers.Input(shape=(n_features,), dtype=tf.float32),
            tf.keras.layers.Dense(16, activation="relu", kernel_regularizer=reg),
            tf.keras.layers.Dense(8, activation="relu", kernel_regularizer=reg),
            tf.keras.layers.Dense(len(LABELS), activation="softmax"),
        ]
    )
    model.compile(
        optimizer=tf.keras.optimizers.Adam(learning_rate=lr),
        loss="sparse_categorical_crossentropy",
        metrics=["accuracy"],
    )
    return model


def tune_keras_cv(
    X_train: np.ndarray, y_train: np.ndarray, groups: np.ndarray | None = None
) -> tuple[dict, float]:
    splits = _cv_splits(X_train, y_train, groups)
    candidates = [
        {"l2_reg": 0.0, "lr": 1e-3, "epochs": 80, "batch_size": 16},
        {"l2_reg": 1e-3, "lr": 1e-3, "epochs": 80, "batch_size": 16},
        {"l2_reg": 1e-2, "lr": 1e-3, "epochs": 100, "batch_size": 16},
    ]
    best_cfg = candidates[0]
    best_cv = -1.0

    for cfg in candidates:
        accs = []
        for fold_idx, (tr_idx, va_idx) in enumerate(splits):
            tf.keras.backend.clear_session()
            tf.keras.utils.set_random_seed(SEED + fold_idx)
            mean, std = fit_standardiser(X_train[tr_idx])
            X_tr_s = apply_standardiser(X_train[tr_idx], mean, std)
            X_va_s = apply_standardiser(X_train[va_idx], mean, std)

            model = build_keras_model(X_train.shape[1], cfg["l2_reg"], cfg["lr"])
            model.fit(
                X_tr_s,
                y_train[tr_idx],
                epochs=cfg["epochs"],
                batch_size=cfg["batch_size"],
                verbose=0,
            )
            preds = np.argmax(model.predict(X_va_s, verbose=0), axis=1)
            accs.append(accuracy_score(y_train[va_idx], preds))
        mean_acc = float(np.mean(accs))
        if mean_acc > best_cv:
            best_cv = mean_acc
            best_cfg = cfg

    return best_cfg, best_cv


def convert_to_int8_tflite(
    model: tf.keras.Model, X_train_std: np.ndarray
) -> bytes:
    def representative_dataset():
        for i in range(X_train_std.shape[0]):
            yield [X_train_std[i : i + 1].astype(np.float32)]

    converter = tf.lite.TFLiteConverter.from_keras_model(model)
    converter.optimizations = [tf.lite.Optimize.DEFAULT]
    converter.representative_dataset = representative_dataset
    converter.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
    converter.inference_input_type = tf.int8
    converter.inference_output_type = tf.int8
    return converter.convert()


def eval_tflite_int8(
    tflite_bytes: bytes, X_test_std: np.ndarray
) -> tuple[np.ndarray, np.ndarray]:
    interpreter = tf.lite.Interpreter(model_content=tflite_bytes)
    interpreter.allocate_tensors()
    in_det = interpreter.get_input_details()[0]
    out_det = interpreter.get_output_details()[0]

    in_scale, in_zp = in_det["quantization"]
    out_scale, out_zp = out_det["quantization"]
    assert in_det["dtype"] == np.int8
    assert out_det["dtype"] == np.int8

    probs = np.empty((X_test_std.shape[0], len(LABELS)), dtype=np.float32)
    for i in range(X_test_std.shape[0]):
        q_in = np.round(X_test_std[i : i + 1] / in_scale + in_zp)
        q_in = np.clip(q_in, -128, 127).astype(np.int8)
        interpreter.set_tensor(in_det["index"], q_in)
        interpreter.invoke()
        q_out = interpreter.get_tensor(out_det["index"]).astype(np.float32)
        probs[i] = (q_out[0] - out_zp) * out_scale

    preds = np.argmax(probs, axis=1)
    return preds, probs


def run_loso_feature_set(
    tag: str,
    feat_indices: tuple[int, ...],
    sessions: Sequence[str],
    X_all: np.ndarray,
    y_all: np.ndarray,
    session_idx: np.ndarray,
) -> dict:
    """Evaluate one feature set via Leave-One-Session-Out cross-validation."""
    X_sub = X_all[:, feat_indices]
    feat_names = [FEATURE_NAMES[i] for i in feat_indices]

    print(f"\n======================================================================")
    print(f"LOSO Evaluation: {tag} ({len(feat_indices)} features)")
    print(f"======================================================================")

    per_session: dict[str, dict] = {}
    dt_y_true_all, dt_y_pred_all = [], []
    nn_float_pred_all, nn_int8_pred_all = [], []

    for s_idx, held_out in enumerate(sessions):
        tr_mask = session_idx != s_idx
        te_mask = session_idx == s_idx

        X_tr = X_sub[tr_mask]
        y_tr = y_all[tr_mask]
        g_tr = session_idx[tr_mask]
        X_te = X_sub[te_mask]
        y_te = y_all[te_mask]

        print(f"\n--- Held-out session: {held_out} (train={X_tr.shape[0]}, test={X_te.shape[0]}) ---")

        # Model A: Decision Tree (hyperparameters tuned via session CV inside training sessions)
        dt_params, dt_cv = tune_decision_tree_cv(X_tr, y_tr, g_tr)
        dt_clf = DecisionTreeClassifier(**dt_params, random_state=SEED)
        dt_clf.fit(X_tr, y_tr)
        dt_pred = dt_clf.predict(X_te)
        dt_eval = compute_metrics(f"Model A (Tree) [{held_out}]", y_te, dt_pred)
        print(f"  Model A train-CV = {dt_cv * 100:.4f}% params={dt_params}")
        print_eval_result(dt_eval)
        if s_idx == 0:
            print("  Sample Decision Tree rules (fold 0):")
            for line in export_text(dt_clf, feature_names=feat_names).splitlines():
                print(f"    {line}")

        # Model B: Keras Dense NN (tuned inside training sessions; standardiser fit on train only)
        nn_cfg, nn_cv = tune_keras_cv(X_tr, y_tr, g_tr)
        mean, std = fit_standardiser(X_tr)
        X_tr_s = apply_standardiser(X_tr, mean, std)
        X_te_s = apply_standardiser(X_te, mean, std)

        tf.keras.backend.clear_session()
        tf.keras.utils.set_random_seed(SEED)
        nn_model = build_keras_model(len(feat_indices), nn_cfg["l2_reg"], nn_cfg["lr"])
        nn_model.fit(
            X_tr_s,
            y_tr,
            epochs=nn_cfg["epochs"],
            batch_size=nn_cfg["batch_size"],
            verbose=0,
        )
        nn_float_probs = nn_model.predict(X_te_s, verbose=0)
        nn_float_pred = np.argmax(nn_float_probs, axis=1)
        nn_float_eval = compute_metrics(f"Model B (Keras float32) [{held_out}]", y_te, nn_float_pred)
        print(f"  Model B train-CV = {nn_cv * 100:.4f}% cfg={nn_cfg}")
        print_eval_result(nn_float_eval)

        tflite_bytes = convert_to_int8_tflite(nn_model, X_tr_s)
        nn_int8_pred, _ = eval_tflite_int8(tflite_bytes, X_te_s)
        nn_int8_eval = compute_metrics(f"Model B (TFLite int8) [{held_out}]", y_te, nn_int8_pred)
        agreement = float(np.mean(nn_int8_pred == nn_float_pred))
        print(
            f"  TFLite int8 size = {len(tflite_bytes)} bytes, "
            f"float-vs-int8 agreement = {agreement * 100:.4f}%"
        )
        print_eval_result(nn_int8_eval)

        dt_y_true_all.append(y_te)
        dt_y_pred_all.append(dt_pred)
        nn_float_pred_all.append(nn_float_pred)
        nn_int8_pred_all.append(nn_int8_pred)

        per_session[held_out] = {
            "dt_cv_acc": dt_cv,
            "dt_params": dt_params,
            "dt_acc": dt_eval.accuracy,
            "dt_confusion": dt_eval.confusion,
            "nn_cv_acc": nn_cv,
            "nn_cfg": nn_cfg,
            "nn_float_acc": nn_float_eval.accuracy,
            "nn_float_confusion": nn_float_eval.confusion,
            "nn_int8_acc": nn_int8_eval.accuracy,
            "nn_int8_confusion": nn_int8_eval.confusion,
            "nn_int8_agreement": agreement,
            "tflite_size_bytes": len(tflite_bytes),
        }

    y_cat = np.concatenate(dt_y_true_all)
    dt_pooled = compute_metrics(f"{tag} Model A (pooled LOSO)", y_cat, np.concatenate(dt_y_pred_all))
    nn_float_pooled = compute_metrics(
        f"{tag} Model B float32 (pooled LOSO)", y_cat, np.concatenate(nn_float_pred_all)
    )
    nn_int8_pooled = compute_metrics(
        f"{tag} Model B int8 (pooled LOSO)", y_cat, np.concatenate(nn_int8_pred_all)
    )

    dt_mean = float(np.mean([per_session[s]["dt_acc"] for s in sessions]))
    nn_float_mean = float(np.mean([per_session[s]["nn_float_acc"] for s in sessions]))
    nn_int8_mean = float(np.mean([per_session[s]["nn_int8_acc"] for s in sessions]))

    print(f"\n>>> Summary for {tag} ({len(feat_indices)} features):")
    print(f"  Model A (Tree)          mean LOSO acc = {dt_mean * 100:.4f}%")
    print_confusion(dt_pooled.confusion, indent="    ")
    print(f"  Model B (Keras float32) mean LOSO acc = {nn_float_mean * 100:.4f}%")
    print_confusion(nn_float_pooled.confusion, indent="    ")
    print(f"  Model B (TFLite int8)   mean LOSO acc = {nn_int8_mean * 100:.4f}%")
    print_confusion(nn_int8_pooled.confusion, indent="    ")

    return {
        "tag": tag,
        "num_features": len(feat_indices),
        "feat_indices": feat_indices,
        "feat_names": feat_names,
        "per_session": per_session,
        "dt_mean_acc": dt_mean,
        "nn_float_mean_acc": nn_float_mean,
        "nn_int8_mean_acc": nn_int8_mean,
        "dt_pooled_confusion": dt_pooled.confusion,
        "nn_float_pooled_confusion": nn_float_pooled.confusion,
        "nn_int8_pooled_confusion": nn_int8_pooled.confusion,
    }


def train_final_all_sessions(
    tag: str,
    feat_indices: tuple[int, ...],
    X_all: np.ndarray,
    y_all: np.ndarray,
    session_idx: np.ndarray,
) -> dict:
    """Train the chosen feature set on ALL sessions and convert to int8 TFLite."""
    X_sub = X_all[:, feat_indices]
    feat_names = [FEATURE_NAMES[i] for i in feat_indices]

    dt_params, dt_cv = tune_decision_tree_cv(X_sub, y_all, session_idx)
    dt_clf = DecisionTreeClassifier(**dt_params, random_state=SEED)
    dt_clf.fit(X_sub, y_all)

    nn_cfg, nn_cv = tune_keras_cv(X_sub, y_all, session_idx)
    mean, std = fit_standardiser(X_sub)
    X_s = apply_standardiser(X_sub, mean, std)

    tf.keras.backend.clear_session()
    tf.keras.utils.set_random_seed(SEED)
    nn_model = build_keras_model(len(feat_indices), nn_cfg["l2_reg"], nn_cfg["lr"])
    nn_model.fit(
        X_s,
        y_all,
        epochs=nn_cfg["epochs"],
        batch_size=nn_cfg["batch_size"],
        verbose=0,
    )

    float_probs = nn_model.predict(X_s, verbose=0)
    float_pred = np.argmax(float_probs, axis=1)

    tflite_bytes = convert_to_int8_tflite(nn_model, X_s)
    int8_pred, int8_probs = eval_tflite_int8(tflite_bytes, X_s)
    agreement = float(np.mean(int8_pred == float_pred))
    float_train_acc = float(accuracy_score(y_all, float_pred))
    int8_train_acc = float(accuracy_score(y_all, int8_pred))

    print(f"\n=== Final all-sessions export: {tag} ({len(feat_indices)} features) ===")
    print(f"  All-session NN CV accuracy    = {nn_cv * 100:.4f}% cfg={nn_cfg}")
    print(f"  All-session Tree CV accuracy  = {dt_cv * 100:.4f}% params={dt_params}")
    print(f"  Train-set float32 accuracy    = {float_train_acc * 100:.4f}%")
    print(f"  Train-set TFLite int8 acc     = {int8_train_acc * 100:.4f}%")
    print(f"  int8 vs float pred agreement  = {agreement * 100:.4f}% ({int(np.sum(int8_pred == float_pred))}/{len(y_all)})")
    print(f"  TFLite int8 model size        = {len(tflite_bytes)} bytes")

    return {
        "tag": tag,
        "feat_indices": feat_indices,
        "feat_names": feat_names,
        "dt_cv": dt_cv,
        "dt_params": dt_params,
        "nn_cv": nn_cv,
        "nn_cfg": nn_cfg,
        "mean": mean,
        "std": std,
        "nn_model": nn_model,
        "tflite_bytes": tflite_bytes,
        "float_train_acc": float_train_acc,
        "int8_train_acc": int8_train_acc,
        "int8_vs_float_agreement": agreement,
    }


def write_model_data_h(path: str, tflite_bytes: bytes, tag: str) -> None:
    lines = [
        "/* Auto-generated by ml/train.py. Do not edit by hand. */",
        "#pragma once",
        "",
        "#include <stdalign.h>",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "",
        f"/* Exported feature set: {tag} */",
        "alignas(16) static const unsigned char g_model_data[] = {",
    ]
    for offset in range(0, len(tflite_bytes), 12):
        chunk = tflite_bytes[offset : offset + 12]
        hex_str = ", ".join(f"0x{b:02x}" for b in chunk)
        lines.append(f"    {hex_str},")
    lines.extend(
        [
            "};",
            f"static const unsigned int g_model_data_len = {len(tflite_bytes)}u;",
            "",
        ]
    )
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))


def write_norm_params_h(
    path: str,
    mean: np.ndarray,
    std: np.ndarray,
    feat_indices: tuple[int, ...],
    tag: str,
) -> None:
    n = len(feat_indices)
    uses_dom_freq = 1 if any(i in DOM_FREQ_INDICES for i in feat_indices) else 0
    uses_ori = 1 if any(i in ORI_INDEP_INDICES for i in feat_indices) else 0
    lines = [
        "/* Auto-generated by ml/train.py. Do not edit by hand. */",
        "#pragma once",
        "",
        f"/* Feature set: {tag} ({n} of {NUM_FEATURES} extracted features) */",
        f"#define MODEL_NUM_FEATURES {n}",
        f"#define MODEL_TOTAL_EXTRACTED_FEATURES {NUM_FEATURES}",
        f"#define MODEL_USES_DOM_FREQ {uses_dom_freq}",
        f"#define MODEL_USES_ORI_FEATURES {uses_ori}",
        "/* Windows with ori_total_power_log10 below this are reported as idle, not classified. */",
        f"#define MODEL_IDLE_POWER_LOG10 {c_float(IDLE_TOTAL_POWER_LOG10)}",
        "",
        f"/* Indices into the {NUM_FEATURES}-element extract_features() vector. */",
        "static const int g_model_feature_indices[MODEL_NUM_FEATURES] = {",
        "    " + ", ".join(str(i) for i in feat_indices),
        "};",
        "",
        "static const float g_feature_mean[MODEL_NUM_FEATURES] = {",
    ]
    for offset in range(0, n, 6):
        chunk = mean[offset : offset + 6]
        lines.append("    " + ", ".join(c_float(v) for v in chunk) + ",")
    lines.extend(
        [
            "};",
            "",
            "static const float g_feature_std[MODEL_NUM_FEATURES] = {",
        ]
    )
    for offset in range(0, n, 6):
        chunk = std[offset : offset + 6]
        lines.append("    " + ", ".join(c_float(v) for v in chunk) + ",")
    lines.extend(["};", ""])

    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))


def recommend_feature_set(ablation_results: dict[str, dict]) -> tuple[str, str]:
    """Select set from mean held-out int8 NN accuracy, preferring smaller within 2 pp."""
    ranked = sorted(
        ablation_results.values(),
        key=lambda r: (-r["nn_int8_mean_acc"], r["num_features"]),
    )
    best_acc = ranked[0]["nn_int8_mean_acc"]
    within_2pp = [
        r for r in ablation_results.values() if r["nn_int8_mean_acc"] >= best_acc - 0.02
    ]
    chosen = min(within_2pp, key=lambda r: (r["num_features"], -r["nn_int8_mean_acc"]))
    summary_parts = ", ".join(
        f"{tag} ({res['num_features']}): {res['nn_int8_mean_acc'] * 100:.4f}%"
        for tag, res in ablation_results.items()
    )
    reason = (
        f"Mean LOSO TFLite int8 NN accuracies: {summary_parts}. "
        f"Best is {best_acc * 100:.4f}%; choosing smallest set within 2 pp: "
        f"{chosen['tag']} ({chosen['num_features']} features, "
        f"{chosen['nn_int8_mean_acc'] * 100:.4f}%)."
    )
    return chosen["tag"], reason


def print_ablation_table(
    sessions: Sequence[str], ablation_results: dict[str, dict]
) -> None:
    print("\n=== Leave-One-Session-Out Ablation Summary ===")
    header = (
        f"{'Feature set':<14} | {'Feats':>5} | {'Model':<14} | "
        + " | ".join(f"{s:>8}" for s in sessions)
        + f" | {'Mean':>8}"
    )
    print(header)
    print("-" * len(header))
    for tag, _ in ABLATION_SETS:
        res = ablation_results[tag]
        for model_label, key, mean_key in (
            ("Tree", "dt_acc", "dt_mean_acc"),
            ("NN float32", "nn_float_acc", "nn_float_mean_acc"),
            ("NN int8", "nn_int8_acc", "nn_int8_mean_acc"),
        ):
            sess_vals = " | ".join(
                f"{res['per_session'][s][key] * 100:7.3f}%" for s in sessions
            )
            print(
                f"{tag:<14} | {res['num_features']:>5d} | {model_label:<14} | "
                f"{sess_vals} | {res[mean_key] * 100:7.3f}%"
            )
        print("-" * len(header))


def parse_args(argv: Sequence[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--data-dir", default="data/raw", help="Directory containing session CSVs")
    p.add_argument("--out-dir", default="ml/out", help="Directory for exported headers and artifacts")
    p.add_argument(
        "--export",
        choices=("auto", "per_axis", "ori_indep", "both"),
        default="auto",
        help="Feature set to train on all sessions and export (default: auto)",
    )
    return p.parse_args(argv)


def main(argv: Sequence[str] | None = None) -> int:
    args = parse_args(argv)
    os.makedirs(args.out_dir, exist_ok=True)

    sessions = discover_sessions(args.data_dir, source="mpu6050", labels=LABELS)
    print(f"Discovered {len(sessions)} sessions in {args.data_dir}: {sessions}")

    windows_list: list[np.ndarray] = []
    y_list: list[np.ndarray] = []
    sess_idx_list: list[np.ndarray] = []
    for s_idx, sess in enumerate(sessions):
        ds: WindowDataset = load_csv_windows(
            session_csv_paths(args.data_dir, sess), allow_mock=False
        )
        counts = {lbl: int(np.sum(ds.y == i)) for i, lbl in enumerate(LABELS)}
        print(f"  {sess}: {ds.windows.shape[0]} windows {counts}")
        windows_list.append(ds.windows)
        y_list.append(ds.y)
        sess_idx_list.append(np.full(ds.windows.shape[0], s_idx, dtype=np.int64))

    windows_all = np.concatenate(windows_list, axis=0)
    y_all = np.concatenate(y_list, axis=0)
    session_idx = np.concatenate(sess_idx_list, axis=0)
    print(f"Total dataset: {windows_all.shape[0]} windows across {len(sessions)} sessions.")

    X_all = extract_features_batch(windows_all)

    # Drop windows recorded with the motor stopped or stalling (see features.py).
    keep = running_mask(X_all)
    for s_idx, sess in enumerate(sessions):
        for c, lbl in enumerate(LABELS):
            n_drop = int(np.sum(~keep & (session_idx == s_idx) & (y_all == c)))
            if n_drop:
                print(f"  idle filter: dropped {n_drop} {sess}/{lbl} windows (motor not running)")
    X_all, y_all, session_idx = X_all[keep], y_all[keep], session_idx[keep]
    windows_all = windows_all[keep]
    print(f"After idle filter: {X_all.shape[0]} windows "
          f"(dropped {int(np.sum(~keep))}, threshold log10 power < {IDLE_TOTAL_POWER_LOG10}).")

    ablation_results: dict[str, dict] = {}
    for tag, feat_indices in ABLATION_SETS:
        ablation_results[tag] = run_loso_feature_set(
            tag, feat_indices, sessions, X_all, y_all, session_idx
        )

    print_ablation_table(sessions, ablation_results)
    recommended, reason = recommend_feature_set(ablation_results)
    print(f"\nRecommendation: {recommended} -- {reason}")

    chosen_tag = recommended if args.export == "auto" else args.export
    chosen_indices = ABLATION_MAP[chosen_tag]
    final = train_final_all_sessions(chosen_tag, chosen_indices, X_all, y_all, session_idx)

    tflite_path = os.path.join(args.out_dir, "model_int8.tflite")
    with open(tflite_path, "wb") as f:
        f.write(final["tflite_bytes"])

    keras_path = os.path.join(args.out_dir, "model_float.keras")
    final["nn_model"].save(keras_path)

    model_h_path = os.path.join(args.out_dir, "model_data.h")
    norm_h_path = os.path.join(args.out_dir, "norm_params.h")
    write_model_data_h(model_h_path, final["tflite_bytes"], chosen_tag)
    write_norm_params_h(
        norm_h_path, final["mean"], final["std"], final["feat_indices"], chosen_tag
    )

    summary = {
        "sessions": sessions,
        "total_windows": int(windows_all.shape[0]),
        "exported": chosen_tag,
        "recommended": recommended,
        "recommendation_reason": reason,
        "feature_indices": list(final["feat_indices"]),
        "feature_names": final["feat_names"],
        "mean": [float(v) for v in final["mean"]],
        "std": [float(v) for v in final["std"]],
        "tflite_size_bytes": len(final["tflite_bytes"]),
        "final_all_sessions": {
            "dt_cv_acc": final["dt_cv"],
            "dt_params": final["dt_params"],
            "nn_cv_acc": final["nn_cv"],
            "nn_cfg": final["nn_cfg"],
            "float_train_acc": final["float_train_acc"],
            "int8_train_acc": final["int8_train_acc"],
            "int8_vs_float_agreement": final["int8_vs_float_agreement"],
        },
        "ablation_loso": {
            tag: {
                "num_features": res["num_features"],
                "dt_mean_acc": res["dt_mean_acc"],
                "nn_float_mean_acc": res["nn_float_mean_acc"],
                "nn_int8_mean_acc": res["nn_int8_mean_acc"],
                "dt_pooled_confusion": res["dt_pooled_confusion"],
                "nn_float_pooled_confusion": res["nn_float_pooled_confusion"],
                "nn_int8_pooled_confusion": res["nn_int8_pooled_confusion"],
                "per_session": res["per_session"],
            }
            for tag, res in ablation_results.items()
        },
    }
    summary_path = os.path.join(args.out_dir, "training_summary.json")
    with open(summary_path, "w", encoding="utf-8") as f:
        json.dump(summary, f, indent=2)

    print(
        f"\nWrote:\n  {tflite_path} ({len(final['tflite_bytes'])} bytes)\n"
        f"  {keras_path}\n  {model_h_path}\n  {norm_h_path}\n  {summary_path}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
