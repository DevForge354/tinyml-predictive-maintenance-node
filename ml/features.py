"""Deterministic vibration feature extraction for 256x3 accelerometer windows.

THE FIRMWARE (Phase 3, components/features) MUST COPY THESE FORMULAS EXACTLY.
All computations use IEEE-754 float32 with no hidden normalisation.

Input:
    window: array-like of shape (256, 3), columns [ax_g, ay_g, az_g] in g.

Output:
    1-D numpy.ndarray of shape (42,) and dtype float32.
    For each axis c in (ax, ay, az) -> 14 features (42 total):
        [0]  rms            sqrt( (1/N) * sum_{n=0}^{N-1} x[n]^2 )
        [1]  p2p            max(x) - min(x)
        [2]  crest          max(|x|) / rms                     (0 if rms <= eps)
        [3]  kurtosis       ((1/N) * sum x[n]^4) / rms^4       (0 if rms <= eps; raw/Pearson)
        [4]  skewness       ((1/N) * sum x[n]^3) / rms^3       (0 if rms <= eps)
        [5..12] band_0..7   sum of |rFFT(x * hann)[k]|^2 in 8 equal bands over (0, 500] Hz
        [13] dom_freq_hz    k_max * (FS_HZ / N), where k_max = argmax_{k=1..N/2} |X[k]|^2

Exact definitions:
    1. DC removal per axis:
         mean = (1/N) * sum_{n=0}^{N-1} w[n, c]
         x[n] = w[n, c] - mean
    2. Symmetric Hann window (matches np.hanning(256)):
         hann[n] = 0.5 * (1.0 - cos(2 * pi * n / (N - 1))),  n = 0..255
         xw[n]   = x[n] * hann[n]
    3. Unnormalised real-to-complex DFT (N = 256, bins k = 0..128):
         X[k] = sum_{n=0}^{N-1} xw[n] * exp(-j * 2 * pi * k * n / N)
         P[k] = Re(X[k])^2 + Im(X[k])^2
    4. Band edges (Hz), bin width df = 1000.0 / 256.0 = 3.90625 Hz:
         BAND_EDGES_HZ = (0.0, 62.5, 125.0, 187.5, 250.0, 312.5, 375.0, 437.5, 500.0)
       DC bin k = 0 is excluded. For bins k = 1..128 with f_k = k * df:
         - Bands b = 0..6: BAND_EDGES_HZ[b] <= f_k < BAND_EDGES_HZ[b + 1]
         - Band  b = 7:    BAND_EDGES_HZ[7] <= f_k <= BAND_EDGES_HZ[8]
       Because 62.5 / 3.90625 = 16 exactly, bin boundaries are exact in float32:
         band 0: k=1..15,  band 1: k=16..31, band 2: k=32..47, band 3: k=48..63,
         band 4: k=64..79, band 5: k=80..95, band 6: k=96..111, band 7: k=112..128.
    5. Dominant frequency:
         k_max = argmax_{k in 1..128} P[k]  (lowest index on ties)
         dom_freq_hz = float32(k_max) * (FS_HZ / float32(N))
"""

from __future__ import annotations

import numpy as np

WINDOW_SIZE = 256
NUM_AXES = 3
AXIS_NAMES = ("ax", "ay", "az")
SAMPLE_RATE_HZ = np.float32(1000.0)
FREQ_RES_HZ = np.float32(SAMPLE_RATE_HZ / np.float32(WINDOW_SIZE))  # 3.90625 Hz exact
EPS = np.float32(1e-12)

# 8 equal bands covering 0..500 Hz (edges are exact multiples of 3.90625 Hz).
BAND_EDGES_HZ: tuple[float, ...] = (
    0.0,
    62.5,
    125.0,
    187.5,
    250.0,
    312.5,
    375.0,
    437.5,
    500.0,
)
NUM_BANDS = len(BAND_EDGES_HZ) - 1
FEATURES_PER_AXIS = 5 + NUM_BANDS + 1  # 14
NUM_FEATURES = NUM_AXES * FEATURES_PER_AXIS  # 42

# Symmetric Hann window precomputed in float32.
_N_IDX = np.arange(WINDOW_SIZE, dtype=np.float64)
HANN_WINDOW: np.ndarray = (
    0.5 * (1.0 - np.cos(2.0 * np.pi * _N_IDX / float(WINDOW_SIZE - 1)))
).astype(np.float32)

# Frequency grid for bins k = 0..128 in float32.
FFT_FREQS_HZ: np.ndarray = (
    np.arange(WINDOW_SIZE // 2 + 1, dtype=np.float32) * FREQ_RES_HZ
)

# Precomputed bin masks for k = 1..128 (DC bin k=0 is always False).
_BAND_MASKS: list[np.ndarray] = []
for _b in range(NUM_BANDS):
    _lo = np.float32(BAND_EDGES_HZ[_b])
    _hi = np.float32(BAND_EDGES_HZ[_b + 1])
    _mask = (np.arange(WINDOW_SIZE // 2 + 1) >= 1) & (FFT_FREQS_HZ >= _lo)
    if _b < NUM_BANDS - 1:
        _mask = _mask & (FFT_FREQS_HZ < _hi)
    else:
        _mask = _mask & (FFT_FREQS_HZ <= _hi)
    _BAND_MASKS.append(_mask)

FEATURE_NAMES: tuple[str, ...] = tuple(
    f"{ax}_{feat}"
    for ax in AXIS_NAMES
    for feat in (
        "rms",
        "p2p",
        "crest",
        "kurtosis",
        "skewness",
        *(f"band_{b}" for b in range(NUM_BANDS)),
        "dom_freq_hz",
    )
)

DOM_FREQ_INDICES: tuple[int, ...] = tuple(
    i for i, name in enumerate(FEATURE_NAMES) if name.endswith("_dom_freq_hz")
)
NO_DOM_FREQ_INDICES: tuple[int, ...] = tuple(
    i for i in range(NUM_FEATURES) if i not in DOM_FREQ_INDICES
)


def extract_features(window: np.ndarray) -> np.ndarray:
    """Extract 42 float32 vibration features from one (256, 3) window."""
    w = np.asarray(window, dtype=np.float32)
    if w.shape != (WINDOW_SIZE, NUM_AXES):
        raise ValueError(f"Expected window shape {(WINDOW_SIZE, NUM_AXES)}, got {w.shape}")

    out = np.empty(NUM_FEATURES, dtype=np.float32)
    n_f32 = np.float32(WINDOW_SIZE)

    for c in range(NUM_AXES):
        raw = w[:, c]
        mean = np.float32(np.sum(raw, dtype=np.float32) / n_f32)
        x = (raw - mean).astype(np.float32)

        x2 = (x * x).astype(np.float32)
        m2 = np.float32(np.sum(x2, dtype=np.float32) / n_f32)
        rms = np.float32(np.sqrt(m2))

        x_min = np.float32(np.min(x))
        x_max = np.float32(np.max(x))
        p2p = np.float32(x_max - x_min)
        peak_abs = np.float32(max(abs(x_min), abs(x_max)))

        if rms > EPS:
            crest = np.float32(peak_abs / rms)
            x3 = (x2 * x).astype(np.float32)
            x4 = (x2 * x2).astype(np.float32)
            m3 = np.float32(np.sum(x3, dtype=np.float32) / n_f32)
            m4 = np.float32(np.sum(x4, dtype=np.float32) / n_f32)
            rms3 = np.float32(m2 * rms)
            rms4 = np.float32(m2 * m2)
            skewness = np.float32(m3 / rms3)
            kurtosis = np.float32(m4 / rms4)
        else:
            crest = np.float32(0.0)
            skewness = np.float32(0.0)
            kurtosis = np.float32(0.0)

        xw = (x * HANN_WINDOW).astype(np.float32)
        # Cast FFT output components to float32 so power matches C float32 arithmetic.
        spec = np.fft.rfft(xw)
        re = spec.real.astype(np.float32)
        im = spec.imag.astype(np.float32)
        power = (re * re + im * im).astype(np.float32)

        base = c * FEATURES_PER_AXIS
        out[base + 0] = rms
        out[base + 1] = p2p
        out[base + 2] = crest
        out[base + 3] = kurtosis
        out[base + 4] = skewness

        for b in range(NUM_BANDS):
            out[base + 5 + b] = np.float32(np.sum(power[_BAND_MASKS[b]], dtype=np.float32))

        dom_bin = 1 + int(np.argmax(power[1:]))
        out[base + 5 + NUM_BANDS] = np.float32(dom_bin) * FREQ_RES_HZ

    return out


def extract_features_batch(windows: np.ndarray) -> np.ndarray:
    """Extract features for an array of shape (M, 256, 3) -> (M, 42) float32."""
    arr = np.asarray(windows, dtype=np.float32)
    if arr.ndim != 3 or arr.shape[1:] != (WINDOW_SIZE, NUM_AXES):
        raise ValueError(f"Expected shape (M, {WINDOW_SIZE}, {NUM_AXES}), got {arr.shape}")
    feats = np.empty((arr.shape[0], NUM_FEATURES), dtype=np.float32)
    for i in range(arr.shape[0]):
        feats[i] = extract_features(arr[i])
    return feats
