# ML Pipeline (Phase 2B)

Host-side feature extraction, session-split training, ablation, int8 TFLite export,
and C test-vector generation for the `tinyml-predictive-maintenance-node`.

## Environment setup

TensorFlow requires Python 3.12 on this machine (Python 3.13 is not supported by all
wheels). Create the virtual environment in `ml/.venv` and install pinned dependencies:

```powershell
py -3.12 -m venv ml\.venv
ml\.venv\Scripts\python.exe -m pip install --upgrade pip
ml\.venv\Scripts\python.exe -m pip install -r ml\requirements.txt
```

## Files

- `ml/features.py`: `extract_features(window[256, 3]) -> float32[59]`.
  - Per axis (`ax`, `ay`, `az`), after subtracting the window mean (42 features, `0..41`):
    - Time domain (5): `rms`, `p2p`, `crest`, `kurtosis` (raw/Pearson), `skewness`.
    - Frequency domain (9): symmetric 256-point Hann window + unnormalised rFFT ->
      sum of `|X[k]|^2` in 8 equal bands over `(0, 500]` Hz (`BAND_EDGES_HZ` with
      62.5 Hz width, `df = 3.90625` Hz, DC bin `k = 0` excluded), plus `dom_freq_hz`.
  - Orientation-independent group (17 features, `42..58`):
    - Summed spectrum `P[k] = sum_c |X_c[k]|^2`, `total_power = sum_{k=1..128} P[k]`:
      `ori_total_power_log10` (`log10(max(total_power, 1e-12))`), 8 band shares
      `ori_band_share_0..7` (`band_power / total_power`), harmonic shares at
      `0.5x, 1x, 1.5x, 2x, 3x` `f0` (`+-1` bin) where `f0` is the peak in `50–120 Hz`
      (`k = 13..30`), `ori_broadband_share = max(0, 1 - sum(harmonic shares))`,
      `ori_max_kurtosis`, and `ori_max_crest`.
  - All arithmetic uses `float32` with no hidden normalisation so Phase 3 C firmware
    can copy the formulas identically.
- `ml/dataset.py`: loads `tools/log_to_csv.py` CSVs, discovers complete top-level
  `mpu6050_<label>_<session>.csv` sessions via `discover_sessions()` (ignoring
  `old_motor/` and `rejected/`), groups rows by `(file, window_id)`, enforces 256
  samples with contiguous `seq` numbers, and refuses mixing `source=mock` with
  `source=mpu6050` unless `--allow-mock` is passed.
- `ml/train.py`:
  - Automatically discovers all complete `mpu6050_<label>_<session>.csv` sessions in
    `data/raw/` (`day1`–`day4`, 1,800 windows total). Subfolders `old_motor/` and
    `rejected/` are ignored.
  - Runs Leave-One-Session-Out (LOSO) evaluation across all sessions, tuning
    hyperparameters via session-grouped CV (`LeaveOneGroupOut`) inside each fold's
    training sessions only.
  - Compares `(a) per_axis` (39 features, Phase 2B `without_dom_freq`),
    `(b) ori_indep` (17 orientation-independent features), and `(c) both` (56 features)
    across Model A (Decision Tree, `max_depth <= 4`) and Model B (Keras Dense
    `input -> 16 -> 8 -> 3` + full-integer int8 TFLite), choosing the smallest feature
    set within 2 percentage points of the best mean held-out int8 NN accuracy.
  - Trains the selected set on all sessions and writes `ml/out/model_int8.tflite`,
    `ml/out/model_float.keras`, `ml/out/model_data.h`, `ml/out/norm_params.h`, and
    `ml/out/training_summary.json`.
- `ml/test_vectors.py`: exports 10 real windows across the discovered sessions
  (4 `normal`, 3 `imbalance`, 3 `loose`), their full 59-element `extract_features()`
  vectors (`g_test_features`), and expected float/int8 model outputs to
  `ml/out/test_vectors.h` for Phase 3 C parity verification.
- `ml/export_tree.py`: trains the baseline decision tree (Model A) on the same features
  and data as the exported NN and writes `ml/out/tree_model.h` (node arrays + expected
  predictions for the test vectors) for the firmware. Run it after `test_vectors.py`.
- **Idle filter:** windows with `ori_total_power_log10 < IDLE_TOTAL_POWER_LOG10` (2.5,
  in `features.py`) were recorded with the motor stopped or stalling; all scripts drop
  them, and `norm_params.h` exports the threshold so the firmware reports them as `idle`.

## How to run

From the repository root:

```powershell
# 1. Validate CSVs (optional check)
ml\.venv\Scripts\python.exe ml\dataset.py data\raw\mpu6050_*_day1.csv
ml\.venv\Scripts\python.exe ml\dataset.py data\raw\mpu6050_*_day2.csv

# 2. Train, run ablation, and export model_data.h + norm_params.h
ml\.venv\Scripts\python.exe ml\train.py

# 3. Export 10 real test vectors to ml/out/test_vectors.h
ml\.venv\Scripts\python.exe ml\test_vectors.py

# 4. Export the decision tree baseline to ml/out/tree_model.h
ml\.venv\Scripts\python.exe ml\export_tree.py
```

Pass `--export per_axis`, `--export ori_indep`, or `--export both` to `ml/train.py` to
override the automatic export choice (default `--export auto` selects the smallest
feature set within 2 percentage points of the best mean held-out LOSO int8 NN accuracy).
