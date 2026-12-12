/* Portable replacement for the three esp-dsp FFT calls used by features.c.
 * dsps_fft2r_fc32() leaves the spectrum in bit-reversed order, like esp-dsp;
 * dsps_bit_rev_fc32() puts it in natural order. Data: interleaved re, im floats. */
#pragma once
#include "esp_err.h"
esp_err_t dsps_fft2r_init_fc32(float *table, int table_size);
esp_err_t dsps_fft2r_fc32(float *data, int n);
esp_err_t dsps_bit_rev_fc32(float *data, int n);
