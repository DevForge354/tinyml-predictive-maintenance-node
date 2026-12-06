"""Train baseline (Decision Tree) and TinyML (Keras -> int8 TFLite) models.

Session split:
  - Train on data/raw/mpu6050_<label>_day1.csv
  - Test on data/raw/mpu6050_<label>_day2.csv (held-out session)
  - Cross-validation for hyperparameters runs on day1 ONLY.
  - Runs an ablation comparing all 42 features vs 39 features (without dom_freq_hz).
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
from sklearn.model_selection import StratifiedKFold
from sklearn.tree import DecisionTreeClassifier, export_text
import tensorflow as tf

from dataset import LABELS, WindowDataset, load_csv_windows, session_csv_paths
from features import (
    DOM_FREQ_INDICES,
    FEATURE_NAMES,
    NO_DOM_FREQ_INDICES,
    NUM_FEATURES,
    extract_features_batch,
)

SEED = 42


@dataclass(frozen=True)
class EvalResult:
    name: str
    accuracy: float
    precisions: tuple[float, ...]
    recalls: tuple[float, ...]
    confusion: list[list[int]]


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


def print_eval_result(res: EvalResult) -> None:
    print(f"  {res.name}: accuracy = {res.accuracy * 100:.4f}% ({res.accuracy:.6f})")
    for idx, lbl in enumerate(LABELS):
        print(
            f"    {lbl:10s} -> precision={res.precisions[idx]:.6f}, "
            f"recall={res.recalls[idx]:.6f}"
        )
    print("    Confusion matrix (rows=true, cols=pred; order: normal, imbalance, loose):")
    for idx, lbl in enumerate(LABELS):
        row = " ".join(f"{v:4d}" for v in res.confusion[idx])
        print(f"      {lbl:10s} [{row}]")


def fit_standardiser(X_train: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    mean = np.mean(X_train, axis=0).astype(np.float32)
    std = np.std(X_train, axis=0).astype(np.float32)
    std = np.where(std < np.float32(1e-8), np.float32(1.0), std).astype(np.float32)
    return mean, std


def apply_standardiser(X: np.ndarray, mean: np.ndarray, std: np.ndarray) -> np.ndarray:
    return ((X.astype(np.float32) - mean) / std).astype(np.float32)


def tune_decision_tree_cv(X_train: np.ndarray, y_train: np.ndarray) -> tuple[dict, float]:
    skf = StratifiedKFold(n_splits=5, shuffle=True, random_state=SEED)
    best_params = {"max_depth": 4, "min_samples_leaf": 1}
    best_cv = -1.0

    for max_depth in (2, 3, 4):
        for min_leaf in (1, 3, 5, 10):
            accs = []
            for tr_idx, va_idx in skf.split(X_train, y_train):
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


def tune_keras_cv(X_train: np.ndarray, y_train: np.ndarray) -> tuple[dict, float]:
    skf = StratifiedKFold(n_splits=5, shuffle=True, random_state=SEED)
    candidates = [
        {"l2_reg": 0.0, "lr": 1e-3, "epochs": 80, "batch_size": 16},
        {"l2_reg": 1e-3, "lr": 1e-3, "epochs": 80, "batch_size": 16},
        {"l2_reg": 1e-2, "lr": 1e-3, "epochs": 100, "batch_size": 16},
    ]
    best_cfg = candidates[0]
    best_cv = -1.0

    for cfg in candidates:
        accs = []
        for fold_idx, (tr_idx, va_idx) in enumerate(skf.split(X_train, y_train)):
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


def run_feature_set(
    tag: str,
    feat_indices: tuple[int, ...],
    X_train_all: np.ndarray,
    y_train: np.ndarray,
    X_test_all: np.ndarray,
    y_test: np.ndarray,
) -> dict:
    X_tr = X_train_all[:, feat_indices]
    X_te = X_test_all[:, feat_indices]
    feat_names = [FEATURE_NAMES[i] for i in feat_indices]

    print(f"\n=== Feature set: {tag} ({len(feat_indices)} features) ===")

    # Model A: Decision Tree (tuned inside day1 CV)
    dt_params, dt_cv = tune_decision_tree_cv(X_tr, y_train)
    dt_clf = DecisionTreeClassifier(**dt_params, random_state=SEED)
    dt_clf.fit(X_tr, y_train)
    dt_pred = dt_clf.predict(X_te)
    dt_eval = compute_metrics("Model A (Decision Tree)", y_test, dt_pred)
    print(f"  Model A day1 5-fold CV accuracy = {dt_cv * 100:.4f}% params={dt_params}")
    print_eval_result(dt_eval)
    print("  Decision Tree rules:")
    for line in export_text(dt_clf, feature_names=feat_names).splitlines():
        print(f"    {line}")

    # Model B: Keras Dense NN (tuned inside day1 CV; standardiser fit on day1 only)
    nn_cfg, nn_cv = tune_keras_cv(X_tr, y_train)
    mean, std = fit_standardiser(X_tr)
    X_tr_s = apply_standardiser(X_tr, mean, std)
    X_te_s = apply_standardiser(X_te, mean, std)

    tf.keras.backend.clear_session()
    tf.keras.utils.set_random_seed(SEED)
    nn_model = build_keras_model(len(feat_indices), nn_cfg["l2_reg"], nn_cfg["lr"])
    nn_model.fit(
        X_tr_s,
        y_train,
        epochs=nn_cfg["epochs"],
        batch_size=nn_cfg["batch_size"],
        verbose=0,
    )
    nn_float_probs = nn_model.predict(X_te_s, verbose=0)
    nn_float_pred = np.argmax(nn_float_probs, axis=1)
    nn_float_eval = compute_metrics("Model B (Keras float32)", y_test, nn_float_pred)
    print(f"  Model B day1 5-fold CV accuracy = {nn_cv * 100:.4f}% cfg={nn_cfg}")
    print_eval_result(nn_float_eval)

    # Full-integer int8 TFLite conversion
    tflite_bytes = convert_to_int8_tflite(nn_model, X_tr_s)
    nn_int8_pred, nn_int8_probs = eval_tflite_int8(tflite_bytes, X_te_s)
    nn_int8_eval = compute_metrics("Model B (TFLite int8)", y_test, nn_int8_pred)
    agreement = float(np.mean(nn_int8_pred == nn_float_pred))
    print(f"  TFLite int8 size = {len(tflite_bytes)} bytes, float-vs-int8 pred agreement = {agreement * 100:.4f}%")
    print_eval_result(nn_int8_eval)

    return {
        "tag": tag,
        "feat_indices": feat_indices,
        "feat_names": feat_names,
        "dt_cv": dt_cv,
        "dt_params": dt_params,
        "dt_eval": dt_eval,
        "nn_cv": nn_cv,
        "nn_cfg": nn_cfg,
        "nn_float_eval": nn_float_eval,
        "nn_int8_eval": nn_int8_eval,
        "nn_int8_agreement": agreement,
        "mean": mean,
        "std": std,
        "nn_model": nn_model,
        "tflite_bytes": tflite_bytes,
        "nn_float_probs": nn_float_probs,
        "nn_int8_probs": nn_int8_probs,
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
    lines = [
        "/* Auto-generated by ml/train.py. Do not edit by hand. */",
        "#pragma once",
        "",
        f"/* Feature set: {tag} ({n} of {NUM_FEATURES} extracted features) */",
        f"#define MODEL_NUM_FEATURES {n}",
        f"#define MODEL_TOTAL_EXTRACTED_FEATURES {NUM_FEATURES}",
        f"#define MODEL_USES_DOM_FREQ {1 if tag == 'with_dom_freq' else 0}",
        "",
        "/* Indices into the 42-element extract_features() vector. */",
        "static const int g_model_feature_indices[MODEL_NUM_FEATURES] = {",
        "    " + ", ".join(str(i) for i in feat_indices),
        "};",
        "",
        "static const float g_feature_mean[MODEL_NUM_FEATURES] = {",
    ]
    for offset in range(0, n, 6):
        chunk = mean[offset : offset + 6]
        lines.append("    " + ", ".join(f"{float(v):.9g}f" for v in chunk) + ",")
    lines.extend(
        [
            "};",
            "",
            "static const float g_feature_std[MODEL_NUM_FEATURES] = {",
        ]
    )
    for offset in range(0, n, 6):
        chunk = std[offset : offset + 6]
        lines.append("    " + ", ".join(f"{float(v):.9g}f" for v in chunk) + ",")
    lines.extend(["};", ""])

    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))


def parse_args(argv: Sequence[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--data-dir", default="data/raw", help="Directory containing session CSVs")
    p.add_argument("--out-dir", default="ml/out", help="Directory for exported headers and artifacts")
    p.add_argument(
        "--export",
        choices=("auto", "with_dom_freq", "without_dom_freq"),
        default="auto",
        help="Which feature set to export (auto chooses based on day2 int8 accuracy, preferring without_dom_freq on ties)",
    )
    return p.parse_args(argv)


def main(argv: Sequence[str] | None = None) -> int:
    args = parse_args(argv)
    os.makedirs(args.out_dir, exist_ok=True)

    train_paths = session_csv_paths(args.data_dir, "day1")
    test_paths = session_csv_paths(args.data_dir, "day2")

    ds_train: WindowDataset = load_csv_windows(train_paths, allow_mock=False)
    ds_test: WindowDataset = load_csv_windows(test_paths, allow_mock=False)

    print(
        f"Loaded day1 (train): {ds_train.windows.shape[0]} windows | "
        f"day2 (held-out test): {ds_test.windows.shape[0]} windows"
    )

    X_train_all = extract_features_batch(ds_train.windows)
    X_test_all = extract_features_batch(ds_test.windows)

    all_indices = tuple(range(NUM_FEATURES))
    res_with = run_feature_set(
        "with_dom_freq",
        all_indices,
        X_train_all,
        ds_train.y,
        X_test_all,
        ds_test.y,
    )
    res_without = run_feature_set(
        "without_dom_freq",
        NO_DOM_FREQ_INDICES,
        X_train_all,
        ds_train.y,
        X_test_all,
        ds_test.y,
    )

    print("\n=== Ablation summary (held-out day2 session) ===")
    print(
        f"{'Model':<26} | {'with dom_freq (42)':<20} | {'without dom_freq (39)':<21}"
    )
    print("-" * 73)
    print(
        f"{'Model A (Decision Tree)':<26} | "
        f"{res_with['dt_eval'].accuracy * 100:18.4f}% | "
        f"{res_without['dt_eval'].accuracy * 100:19.4f}%"
    )
    print(
        f"{'Model B (Keras float32)':<26} | "
        f"{res_with['nn_float_eval'].accuracy * 100:18.4f}% | "
        f"{res_without['nn_float_eval'].accuracy * 100:19.4f}%"
    )
    print(
        f"{'Model B (TFLite int8)':<26} | "
        f"{res_with['nn_int8_eval'].accuracy * 100:18.4f}% | "
        f"{res_without['nn_int8_eval'].accuracy * 100:19.4f}%"
    )

    acc_with = res_with["nn_int8_eval"].accuracy
    acc_without = res_without["nn_int8_eval"].accuracy
    if acc_without >= acc_with - 0.02:
        recommended = "without_dom_freq"
        reason = (
            f"Removing dom_freq_hz changed day2 int8 NN accuracy from "
            f"{acc_with * 100:.4f}% to {acc_without * 100:.4f}% (within 2 percentage points "
            "or better), so deploying without dom_freq_hz avoids overfitting to fan speed."
        )
    else:
        recommended = "with_dom_freq"
        reason = (
            f"Removing dom_freq_hz dropped day2 int8 NN accuracy from "
            f"{acc_with * 100:.4f}% to {acc_without * 100:.4f}% (> 2 pp loss); "
            "the classifier relies on peak-frequency position."
        )

    print(f"\nRecommendation: {recommended} -- {reason}")

    chosen_tag = recommended if args.export == "auto" else args.export
    chosen = res_with if chosen_tag == "with_dom_freq" else res_without
    print(f"Exporting: {chosen_tag} -> {args.out_dir}/")

    tflite_path = os.path.join(args.out_dir, "model_int8.tflite")
    with open(tflite_path, "wb") as f:
        f.write(chosen["tflite_bytes"])

    keras_path = os.path.join(args.out_dir, "model_float.keras")
    chosen["nn_model"].save(keras_path)

    model_h_path = os.path.join(args.out_dir, "model_data.h")
    norm_h_path = os.path.join(args.out_dir, "norm_params.h")
    write_model_data_h(model_h_path, chosen["tflite_bytes"], chosen_tag)
    write_norm_params_h(
        norm_h_path, chosen["mean"], chosen["std"], chosen["feat_indices"], chosen_tag
    )

    summary = {
        "exported": chosen_tag,
        "recommended": recommended,
        "recommendation_reason": reason,
        "feature_indices": list(chosen["feat_indices"]),
        "feature_names": chosen["feat_names"],
        "mean": [float(v) for v in chosen["mean"]],
        "std": [float(v) for v in chosen["std"]],
        "tflite_size_bytes": len(chosen["tflite_bytes"]),
        "ablation": {
            "with_dom_freq": {
                "dt_cv_acc": res_with["dt_cv"],
                "dt_day2_acc": res_with["dt_eval"].accuracy,
                "nn_cv_acc": res_with["nn_cv"],
                "nn_float_day2_acc": res_with["nn_float_eval"].accuracy,
                "nn_int8_day2_acc": res_with["nn_int8_eval"].accuracy,
                "tflite_size_bytes": len(res_with["tflite_bytes"]),
            },
            "without_dom_freq": {
                "dt_cv_acc": res_without["dt_cv"],
                "dt_day2_acc": res_without["dt_eval"].accuracy,
                "nn_cv_acc": res_without["nn_cv"],
                "nn_float_day2_acc": res_without["nn_float_eval"].accuracy,
                "nn_int8_day2_acc": res_without["nn_int8_eval"].accuracy,
                "tflite_size_bytes": len(res_without["tflite_bytes"]),
            },
        },
    }
    summary_path = os.path.join(args.out_dir, "training_summary.json")
    with open(summary_path, "w", encoding="utf-8") as f:
        json.dump(summary, f, indent=2)

    print(
        f"Wrote:\n  {tflite_path} ({len(chosen['tflite_bytes'])} bytes)\n"
        f"  {model_h_path}\n  {norm_h_path}\n  {summary_path}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
