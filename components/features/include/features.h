/**
 * @file features.h
 * @brief (Week 2-3) Feature extraction from one window of accelerometer samples.
 *
 * TODO:
 *  - Per-axis time-domain features: mean (DC removal), RMS, peak, crest factor, kurtosis.
 *  - FFT (ESP-DSP, dsps_fft2r_fc32) over the window, after a Hann window.
 *  - Band energies, e.g. 8 bands from 0 to 500 Hz, per axis.
 *  - The C implementation MUST match the Python training code exactly
 *    (same windowing, scaling and band edges), or on-device accuracy will drop.
 */
#pragma once

#define FEATURES_MAX 64

typedef struct {
    float values[FEATURES_MAX];
    int count;
} feature_vector_t;
