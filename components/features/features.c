/**
 * @file features.c
 * @brief C port of ml/features.py (see that file for the full specification).
 *
 * Every step mirrors the Python order of operations in float32:
 *   DC removal -> time-domain stats -> symmetric Hann -> unnormalised FFT ->
 *   power per bin -> 8 bands + dominant bin per axis -> summed spectrum ->
 *   orientation-independent features.
 *
 * Python sums with numpy's pairwise float32 summation, this code sums
 * sequentially in float32. The difference is ~1e-6 relative, far below the
 * self-test tolerance (1e-3).
 */
#include "features.h"

#include <math.h>
#include <string.h>
#include "esp_log.h"
#include "dsps_fft2r.h"
#include "norm_params.h"   // ml/out: the exported model's feature indices, mean, std

static const char *TAG = "features";

#define N               FEATURES_WINDOW_SIZE
#define N_BINS          (N / 2 + 1)            // rFFT bins k = 0..128
#define NUM_BANDS       8
#define BINS_PER_BAND   16                     // 62.5 Hz / (1000 / 256 Hz) = 16 exactly
#define PER_AXIS        (5 + NUM_BANDS + 1)    // 14
#define PER_AXIS_TOTAL  (FEATURES_NUM_AXES * PER_AXIS)  // 42
#define FS_HZ           1000.0f
#define DF_HZ           (FS_HZ / (float)N)     // 3.90625 Hz, exact in float32
#define EPS             1e-12f

/* f0 search range: bins with 50 Hz <= k * df <= 120 Hz, i.e. k = 13..30. */
#define F0_MIN_BIN      13
#define F0_MAX_BIN      30
#define NUM_HARMONICS   5
static const float HARMONIC_MULTS[NUM_HARMONICS] = { 0.5f, 1.0f, 1.5f, 2.0f, 3.0f };

_Static_assert(MODEL_TOTAL_EXTRACTED_FEATURES == FEATURES_NUM,
               "ml/out/norm_params.h was exported for a different feature count");
_Static_assert(FEATURES_NUM <= FEATURES_MAX, "feature_vector_t too small");
_Static_assert(PER_AXIS_TOTAL + 1 + NUM_BANDS + NUM_HARMONICS + 1 + 2 == FEATURES_NUM,
               "feature layout does not add up to 59");

/* Static work buffers (16-byte alignment for the esp-dsp assembly FFT). */
static float s_fft_table[N] __attribute__((aligned(16)));
static float s_fft_buf[2 * N] __attribute__((aligned(16)));
static float s_hann[N];
static float s_x[N];
static float s_power[N_BINS];
static float s_psum[N_BINS];
static bool s_ready;

esp_err_t features_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    esp_err_t err = dsps_fft2r_init_fc32(s_fft_table, N);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "FFT init failed: 0x%x", err);
        return err;
    }
    /* Symmetric Hann, computed in double and rounded to float32 exactly as
     * np.hanning(256).astype(np.float32). (esp-dsp's dsps_wind_hann_f32 computes
     * in float, which can differ in the last bit, so it is not used here.) */
    for (int n = 0; n < N; n++) {
        s_hann[n] = (float)(0.5 * (1.0 - cos(2.0 * M_PI * (double)n / (double)(N - 1))));
    }
    s_ready = true;
    return ESP_OK;
}

/* Power spectrum of s_x * hann into s_power[0..128]. */
static void power_spectrum(void)
{
    for (int n = 0; n < N; n++) {
        s_fft_buf[2 * n] = s_x[n] * s_hann[n];
        s_fft_buf[2 * n + 1] = 0.0f;
    }
    dsps_fft2r_fc32(s_fft_buf, N);
    dsps_bit_rev_fc32(s_fft_buf, N);
    for (int k = 0; k < N_BINS; k++) {
        float re = s_fft_buf[2 * k];
        float im = s_fft_buf[2 * k + 1];
        s_power[k] = re * re + im * im;
    }
}

/* Bins of band b (DC excluded): b=0 -> 1..15, b=1..6 -> 16b..16b+15, b=7 -> 112..128. */
static inline int band_lo(int b) { return b == 0 ? 1 : b * BINS_PER_BAND; }
static inline int band_hi(int b) { return b == NUM_BANDS - 1 ? N_BINS - 1 : (b + 1) * BINS_PER_BAND - 1; }

static float sum_bins(const float *p, int lo, int hi)
{
    float s = 0.0f;
    for (int k = lo; k <= hi; k++) {
        s += p[k];
    }
    return s;
}

esp_err_t features_compute(const float win[][FEATURES_NUM_AXES], int n, feature_vector_t *out)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (win == NULL || out == NULL || n != N) {
        return ESP_ERR_INVALID_ARG;
    }

    float *f = out->values;
    float max_kurtosis = 0.0f;
    float max_crest = 0.0f;
    memset(s_psum, 0, sizeof(s_psum));

    for (int c = 0; c < FEATURES_NUM_AXES; c++) {
        /* 1. DC removal */
        float sum = 0.0f;
        for (int i = 0; i < N; i++) {
            sum += win[i][c];
        }
        const float mean = sum / (float)N;

        float s2 = 0.0f, s3 = 0.0f, s4 = 0.0f;
        float x_min = INFINITY, x_max = -INFINITY;
        for (int i = 0; i < N; i++) {
            const float x = win[i][c] - mean;
            const float x2 = x * x;
            s_x[i] = x;
            s2 += x2;
            s3 += x2 * x;
            s4 += x2 * x2;
            if (x < x_min) x_min = x;
            if (x > x_max) x_max = x;
        }

        /* 2. Time-domain statistics */
        const float m2 = s2 / (float)N;
        const float rms = sqrtf(m2);
        const float p2p = x_max - x_min;
        const float peak_abs = fmaxf(fabsf(x_min), fabsf(x_max));
        float crest = 0.0f, kurtosis = 0.0f, skewness = 0.0f;
        if (rms > EPS) {
            crest = peak_abs / rms;
            const float m3 = s3 / (float)N;
            const float m4 = s4 / (float)N;
            skewness = m3 / (m2 * rms);
            kurtosis = m4 / (m2 * m2);
        }
        if (c == 0 || kurtosis > max_kurtosis) max_kurtosis = kurtosis;
        if (c == 0 || crest > max_crest) max_crest = crest;

        /* 3. Spectrum */
        power_spectrum();
        int dom_bin = 1;
        for (int k = 1; k < N_BINS; k++) {
            s_psum[k] += s_power[k];
            if (s_power[k] > s_power[dom_bin]) {
                dom_bin = k;   // strict '>' keeps the lowest index on ties, like np.argmax
            }
        }
        s_psum[0] += s_power[0];

        float *a = f + c * PER_AXIS;
        a[0] = rms;
        a[1] = p2p;
        a[2] = crest;
        a[3] = kurtosis;
        a[4] = skewness;
        for (int b = 0; b < NUM_BANDS; b++) {
            a[5 + b] = sum_bins(s_power, band_lo(b), band_hi(b));
        }
        a[5 + NUM_BANDS] = (float)dom_bin * DF_HZ;
    }

    /* 4. Orientation-independent features from the summed spectrum */
    float *o = f + PER_AXIS_TOTAL;
    const float total = sum_bins(s_psum, 1, N_BINS - 1);
    o[0] = log10f(total > EPS ? total : EPS);

    if (total > EPS) {
        for (int b = 0; b < NUM_BANDS; b++) {
            o[1 + b] = sum_bins(s_psum, band_lo(b), band_hi(b)) / total;
        }
        int k0 = F0_MIN_BIN;
        for (int k = F0_MIN_BIN + 1; k <= F0_MAX_BIN; k++) {
            if (s_psum[k] > s_psum[k0]) {
                k0 = k;
            }
        }
        float harm_sum = 0.0f;
        for (int h = 0; h < NUM_HARMONICS; h++) {
            const int kc = (int)floorf(HARMONIC_MULTS[h] * (float)k0 + 0.5f);
            const int lo = kc - 1 < 1 ? 1 : kc - 1;
            const int hi = kc + 1 > N_BINS - 1 ? N_BINS - 1 : kc + 1;
            const float share = sum_bins(s_psum, lo, hi) / total;
            o[1 + NUM_BANDS + h] = share;
            harm_sum += share;
        }
        const float broadband = 1.0f - harm_sum;
        o[1 + NUM_BANDS + NUM_HARMONICS] = broadband < 0.0f ? 0.0f : broadband;
    } else {
        for (int i = 1; i <= NUM_BANDS + NUM_HARMONICS + 1; i++) {
            o[i] = 0.0f;
        }
    }
    o[1 + NUM_BANDS + NUM_HARMONICS + 1] = max_kurtosis;
    o[1 + NUM_BANDS + NUM_HARMONICS + 2] = max_crest;

    out->count = FEATURES_NUM;
    return ESP_OK;
}

int features_model_input_len(void)
{
    return MODEL_NUM_FEATURES;
}

esp_err_t features_model_input(const feature_vector_t *in, float *out, int out_len)
{
    if (in == NULL || out == NULL || in->count != FEATURES_NUM || out_len < MODEL_NUM_FEATURES) {
        return ESP_ERR_INVALID_ARG;
    }
    for (int i = 0; i < MODEL_NUM_FEATURES; i++) {
        out[i] = (in->values[g_model_feature_indices[i]] - g_feature_mean[i]) / g_feature_std[i];
    }
    return ESP_OK;
}
