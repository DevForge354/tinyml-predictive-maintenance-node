"""Deterministic vibration feature extraction for 256x3 accelerometer windows.

THE FIRMWARE (Phase 3, components/features) MUST COPY THESE FORMULAS EXACTLY.
All computations use IEEE-754 float32 with no hidden normalisation.

Input:
    window: array-like of shape (256, 3), columns [ax_g, ay_g, az_g] in g.

Output:
    1-D numpy.ndarray of shape (59,) and dtype float32.

    Part 1 — Per-axis features (indices 0..41; 14 per axis c in ax, ay, az):
        [0]     rms             sqrt( (1/N) * sum_{n=0}^{N-1} x[n]^2 )
        [1]     p2p             max(x) - min(x)
        [2]     crest           max(|x|) / rms                     (0 if rms <= eps)
        [3]     kurtosis        ((1/N) * sum x[n]^4) / rms^4       (0 if rms <= eps; raw/Pearson)
        [4]     skewness        ((1/N) * sum x[n]^3) / rms^3       (0 if rms <= eps)
        [5..12] band_0..7       sum of |rFFT(x * hann)[k]|^2 in 8 equal bands over (0, 500] Hz
        [13]    dom_freq_hz     k_max * (FS_HZ / N), where k_max = argmax_{k=1..N/2} |X[k]|^2

    Part 2 — Orientation-independent features (indices 42..58; 17 features):
        P_sum[k] = sum_{c in ax,ay,az} |rFFT(x_c * hann)[k]|^2   (bins k = 0..128)
        total_power = sum_{k=1..128} P_sum[k]                     (DC bin k=0 excluded)
        [42]     ori_total_power_log10   log10(max(total_power, EPS))
        [43..50] ori_band_share_0..7     sum_{k in band b} P_sum[k] / total_power (0 if total_power <= EPS)
        Let k0 = argmax_{k in 13..30} P_sum[k]   (50.78..117.19 Hz, largest bin in [50, 120] Hz),
        and for each m in (0.5, 1.0, 1.5, 2.0, 3.0):
            k_c = floor(m * k0 + 0.5)   (half-up rounding, matches C `(int)(m * (float)k0 + 0.5f)`)
            share_m = sum_{k=max(1, k_c-1)..min(128, k_c+1)} P_sum[k] / total_power
        [51]     ori_harm_0_5x_share     share_{0.5}
        [52]     ori_harm_1x_share       share_{1.0}
        [53]     ori_harm_1_5x_share     share_{1.5}
        [54]     ori_harm_2x_share       share_{2.0}
        [55]     ori_harm_3x_share       share_{3.0}
        [56]     ori_broadband_share     max(0, 1 - sum(harmonic shares)) (0 if total_power <= EPS)
        [57]     ori_max_kurtosis        max(ax_kurtosis, ay_kurtosis, az_kurtosis)
        [58]     ori_max_crest           max(ax_crest, ay_crest, az_crest)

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
PER_AXIS_NUM_FEATURES = NUM_AXES * FEATURES_PER_AXIS  # 42

ORI_F0_MIN_HZ = np.float32(50.0)
ORI_F0_MAX_HZ = np.float32(120.0)
ORI_HARMONIC_MULTS: tuple[float, ...] = (0.5, 1.0, 1.5, 2.0, 3.0)
ORI_HARMONIC_NAMES: tuple[str, ...] = (
    "ori_harm_0_5x_share",
    "ori_harm_1x_share",
    "ori_harm_1_5x_share",
    "ori_harm_2x_share",
    "ori_harm_3x_share",
)
# 1 total_power_log10 + 8 band shares + 5 harmonic shares + 1 broadband share + 2 max stats = 17
ORI_NUM_FEATURES = 1 + NUM_BANDS + len(ORI_HARMONIC_MULTS) + 1 + 2
NUM_FEATURES = PER_AXIS_NUM_FEATURES + ORI_NUM_FEATURES  # 59

# Motor-running gate on ori_total_power_log10 (feature 42). Measured on the rig:
# motor off = -0.33..1.79; motor running, every class and session = 2.87 and up.
# Windows below this are "idle": excluded from training (they were recorded while
# the motor had stopped or stalled, so their fault label is wrong) and reported as
# "idle" by the firmware instead of being classified (exported to norm_params.h).
IDLE_TOTAL_POWER_LOG10 = 2.5

# Symmetric Hann window precomputed in float32.
_N_IDX = np.arange(WINDOW_SIZE, dtype=np.float64)
HANN_WINDOW: np.ndarray = (
    0.5 * (1.0 - np.cos(2.0 * np.pi * _N_IDX / float(WINDOW_SIZE - 1)))
).astype(np.float32)

# Frequency grid for bins k = 0..128 in float32.
FFT_FREQS_HZ: np.ndarray = (
    np.arange(WINDOW_SIZE // 2 + 1, dtype=np.float32) * FREQ_RES_HZ
)

# Exact f0 search bin bounds for [50, 120] Hz: k = 13..30 (50.78125..117.1875 Hz).
_F0_BINS = np.flatnonzero((FFT_FREQS_HZ >= ORI_F0_MIN_HZ) & (FFT_FREQS_HZ <= ORI_F0_MAX_HZ))
ORI_F0_MIN_BIN = int(_F0_BINS[0])
ORI_F0_MAX_BIN = int(_F0_BINS[-1])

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

PER_AXIS_FEATURE_NAMES: tuple[str, ...] = tuple(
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
ORI_FEATURE_NAMES: tuple[str, ...] = (
    "ori_total_power_log10",
    *(f"ori_band_share_{b}" for b in range(NUM_BANDS)),
    *ORI_HARMONIC_NAMES,
    "ori_broadband_share",
    "ori_max_kurtosis",
    "ori_max_crest",
)
FEATURE_NAMES: tuple[str, ...] = PER_AXIS_FEATURE_NAMES + ORI_FEATURE_NAMES

DOM_FREQ_INDICES: tuple[int, ...] = tuple(
    i for i, name in enumerate(PER_AXIS_FEATURE_NAMES) if name.endswith("_dom_freq_hz")
)
NO_DOM_FREQ_INDICES: tuple[int, ...] = tuple(
    i for i in range(PER_AXIS_NUM_FEATURES) if i not in DOM_FREQ_INDICES
)
PER_AXIS_ALL_INDICES: tuple[int, ...] = tuple(range(PER_AXIS_NUM_FEATURES))
PER_AXIS_INDICES: tuple[int, ...] = NO_DOM_FREQ_INDICES  # 39-feature Phase 2B per-axis set
ORI_INDEP_INDICES: tuple[int, ...] = tuple(range(PER_AXIS_NUM_FEATURES, NUM_FEATURES))
BOTH_INDICES: tuple[int, ...] = PER_AXIS_INDICES + ORI_INDEP_INDICES


def extract_features(window: np.ndarray) -> np.ndarray:
    """Extract 59 float32 vibration features (42 per-axis + 17 orientation-independent)."""
    w = np.asarray(window, dtype=np.float32)
    if w.shape != (WINDOW_SIZE, NUM_AXES):
        raise ValueError(f"Expected window shape {(WINDOW_SIZE, NUM_AXES)}, got {w.shape}")

    out = np.empty(NUM_FEATURES, dtype=np.float32)
    n_f32 = np.float32(WINDOW_SIZE)
    p_sum = np.zeros(WINDOW_SIZE // 2 + 1, dtype=np.float32)
    max_kurtosis = np.float32(0.0)
    max_crest = np.float32(0.0)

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

        if c == 0 or kurtosis > max_kurtosis:
            max_kurtosis = kurtosis
        if c == 0 or crest > max_crest:
            max_crest = crest

        xw = (x * HANN_WINDOW).astype(np.float32)
        # Cast FFT output components to float32 so power matches C float32 arithmetic.
        spec = np.fft.rfft(xw)
        re = spec.real.astype(np.float32)
        im = spec.imag.astype(np.float32)
        power = (re * re + im * im).astype(np.float32)
        p_sum = (p_sum + power).astype(np.float32)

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

    # Orientation-independent features (indices 42..58).
    ori_base = PER_AXIS_NUM_FEATURES
    total_power = np.float32(np.sum(p_sum[1:], dtype=np.float32))
    total_power_safe = total_power if total_power > EPS else EPS
    out[ori_base + 0] = np.float32(np.log10(total_power_safe))

    if total_power > EPS:
        for b in range(NUM_BANDS):
            band_p = np.float32(np.sum(p_sum[_BAND_MASKS[b]], dtype=np.float32))
            out[ori_base + 1 + b] = np.float32(band_p / total_power)

        k0 = ORI_F0_MIN_BIN + int(np.argmax(p_sum[ORI_F0_MIN_BIN : ORI_F0_MAX_BIN + 1]))
        harm_sum = np.float32(0.0)
        n_bins_max = WINDOW_SIZE // 2
        for m_idx, mult in enumerate(ORI_HARMONIC_MULTS):
            # Half-up rounding matches C `(int)(mult * (float)k0 + 0.5f)`.
            k_center = int(np.floor(np.float32(mult) * np.float32(k0) + np.float32(0.5)))
            lo = max(1, k_center - 1)
            hi = min(n_bins_max, k_center + 1)
            h_power = np.float32(np.sum(p_sum[lo : hi + 1], dtype=np.float32))
            h_share = np.float32(h_power / total_power)
            out[ori_base + 1 + NUM_BANDS + m_idx] = h_share
            harm_sum = np.float32(harm_sum + h_share)

        broadband_share = np.float32(np.float32(1.0) - harm_sum)
        if broadband_share < np.float32(0.0):
            broadband_share = np.float32(0.0)
        out[ori_base + 1 + NUM_BANDS + len(ORI_HARMONIC_MULTS)] = broadband_share
    else:
        for idx_off in range(1, 1 + NUM_BANDS + len(ORI_HARMONIC_MULTS) + 1):
            out[ori_base + idx_off] = np.float32(0.0)

    out[ori_base + 1 + NUM_BANDS + len(ORI_HARMONIC_MULTS) + 1] = max_kurtosis
    out[ori_base + 1 + NUM_BANDS + len(ORI_HARMONIC_MULTS) + 2] = max_crest

    return out


def running_mask(features: np.ndarray) -> np.ndarray:
    """True for windows (rows of 59 features) recorded with the motor running."""
    return np.asarray(features)[:, PER_AXIS_NUM_FEATURES] >= np.float32(IDLE_TOTAL_POWER_LOG10)


def extract_features_batch(windows: np.ndarray) -> np.ndarray:
    """Extract features for an array of shape (M, 256, 3) -> (M, 59) float32."""
    arr = np.asarray(windows, dtype=np.float32)
    if arr.ndim != 3 or arr.shape[1:] != (WINDOW_SIZE, NUM_AXES):
        raise ValueError(f"Expected shape (M, {WINDOW_SIZE}, {NUM_AXES}), got {arr.shape}")
    feats = np.empty((arr.shape[0], NUM_FEATURES), dtype=np.float32)
    for i in range(arr.shape[0]):
        feats[i] = extract_features(arr[i])
    return feats
