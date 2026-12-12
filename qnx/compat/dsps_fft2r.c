/* Radix-2 decimation-in-frequency FFT (natural-order input, bit-reversed output),
 * float32 like esp-dsp's dsps_fft2r_fc32. Twiddles are computed in double and
 * rounded once to float. Max N = 4096. */
#include "dsps_fft2r.h"
#include <math.h>

#define MAX_N 4096
static float s_cos[MAX_N / 2], s_sin[MAX_N / 2];
static int s_n;

esp_err_t dsps_fft2r_init_fc32(float *table, int table_size)
{
    (void)table;
    if (table_size < 2 || table_size > MAX_N || (table_size & (table_size - 1))) {
        return ESP_ERR_INVALID_ARG;
    }
    for (int k = 0; k < table_size / 2; k++) {
        double a = 2.0 * M_PI * (double)k / (double)table_size;
        s_cos[k] = (float)cos(a);
        s_sin[k] = (float)sin(a);
    }
    s_n = table_size;
    return ESP_OK;
}

esp_err_t dsps_fft2r_fc32(float *x, int n)
{
    if (n != s_n) {
        return ESP_ERR_INVALID_STATE;
    }
    for (int len = n; len >= 2; len >>= 1) {
        const int half = len / 2, step = n / len;
        for (int start = 0; start < n; start += len) {
            for (int j = 0; j < half; j++) {
                float *a = &x[2 * (start + j)], *b = &x[2 * (start + j + half)];
                const float ar = a[0], ai = a[1], br = b[0], bi = b[1];
                a[0] = ar + br;
                a[1] = ai + bi;
                const float dr = ar - br, di = ai - bi;
                const float c = s_cos[j * step], s = s_sin[j * step];   /* W = e^{-i a} */
                b[0] = dr * c + di * s;
                b[1] = di * c - dr * s;
            }
        }
    }
    return ESP_OK;
}

esp_err_t dsps_bit_rev_fc32(float *x, int n)
{
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            float t0 = x[2 * i], t1 = x[2 * i + 1];
            x[2 * i] = x[2 * j];
            x[2 * i + 1] = x[2 * j + 1];
            x[2 * j] = t0;
            x[2 * j + 1] = t1;
        }
    }
    return ESP_OK;
}
