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

- `ml/features.py`: `extract_features(window[256, 3]) -> float32[42]`.
  Per axis (`ax`, `ay`, `az`), after subtracting the window mean:
  - Time domain (5): `rms`, `p2p`, `crest`, `kurtosis` (raw/Pearson), `skewness`.
  - Frequency domain (9): symmetric 256-point Hann window + unnormalised rFFT ->
    sum of `|X[k]|^2` in 8 equal bands over `(0, 500]` Hz (`BAND_EDGES_HZ` with
    62.5 Hz width, `df = 3.90625` Hz, DC bin `k = 0` excluded), plus `dom_freq_hz`.
  - All arithmetic uses `float32` with no hidden normalisation so Phase 3 C firmware
    can copy the formulas identically.
- `ml/dataset.py`: loads `tools/log_to_csv.py` CSVs, groups rows by `(file, window_id)`,
  enforces 256 samples with contiguous `seq` numbers, and refuses mixing `source=mock`
  with `source=mpu6050` unless `--allow-mock` is passed.
- `ml/train.py`:
  - Trains on `data/raw/mpu6050_<label>_day1.csv` (450 windows, 150/class) and evaluates
    on the held-out session `data/raw/mpu6050_<label>_day2.csv` (450 windows, 150/class).
    Subfolders `old_motor/` and `rejected/` are ignored.
  - Tunes hyperparameters via 5-fold stratified CV inside `day1` only.
  - Runs the `dom_freq_hz` ablation (42 vs 39 features) across Model A (Decision Tree,
    `max_depth <= 4`) and Model B (Keras Dense `input -> 16 -> 8 -> 3` + full-integer
    int8 TFLite).
  - Writes `ml/out/model_int8.tflite`, `ml/out/model_float.keras`,
    `ml/out/model_data.h`, `ml/out/norm_params.h`, and `ml/out/training_summary.json`.
- `ml/test_vectors.py`: exports 10 real `day2` windows (4 `normal`, 3 `imbalance`,
  3 `loose`), their 42-element `extract_features()` vectors, and expected float/int8
  model outputs to `ml/out/test_vectors.h` for Phase 3 C parity verification.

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
```

Pass `--export with_dom_freq` or `--export without_dom_freq` to `ml/train.py` to
override the automatic export choice (default `--export auto` selects
`without_dom_freq` when day2 int8 NN accuracy is within 2 percentage points of
`with_dom_freq`, to avoid relying on fan speed).
