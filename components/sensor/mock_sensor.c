/**
 * @file mock_sensor.c
 * @brief Synthetic fan-vibration generator. See mock_sensor.h for the signal model.
 *
 * Time advances by exactly 1/sample_rate per read. Rotation is tracked as a
 * phase accumulator, so speed drift never causes phase jumps.
 */
#include "mock_sensor.h"

#include <math.h>
#include <stdint.h>
#include "esp_log.h"

static const char *TAG = "mock_sensor";

#define TWO_PI      6.28318530718f
#define FOUR_PI     (2.0f * TWO_PI)
#define FULL_SCALE_G 4.0f            // same +-4 g limit as the real sensor

/* Amplitudes in g. Rough orders of magnitude for a small USB fan. */
#define NORMAL_1X_G      0.030f
#define NORMAL_2X_G      0.008f
#define IMBALANCE_1X_G   0.120f
#define LOOSE_1X_G       0.045f
#define LOOSE_HALF_X_G   0.025f      // 0.5X sub-harmonic, typical of looseness
#define LOOSE_2X_G       0.040f
#define LOOSE_3X_G       0.030f
#define LOOSE_4X_G       0.020f
#define IMPACT_G         0.300f      // rattle impact peak amplitude
#define IMPACT_RING_HZ   300.0f      // structural ringing frequency after an impact
#define IMPACT_TAU_S     0.004f      // ring-down time constant

#define SPEED_DRIFT_FRAC 0.02f       // +-2 % rotation speed wander

static float s_dt;
static float s_rot_hz;
static float s_noise_g;
static float s_phase;                // rotation phase in [0, 4*pi) so 0.5X stays continuous
static float s_speed_mult = 1.0f;    // slow random walk around 1.0
static float s_t_since_impact = 1.0f;
static volatile mock_mode_t s_mode;
static uint32_t s_rng = 0x12345678u;
static sensor_diag_t s_diag;

/* xorshift32: tiny, fast, deterministic. Returns uniform [-1, 1). */
static float rand_pm1(void)
{
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return (float)(s_rng & 0xFFFF) / 32768.0f - 1.0f;
}

static float clamp_fs(float g)
{
    if (g >= FULL_SCALE_G || g <= -FULL_SCALE_G) {
        s_diag.saturated++;
        return g > 0 ? FULL_SCALE_G : -FULL_SCALE_G;
    }
    return g;
}

esp_err_t mock_sensor_init(int sample_rate_hz, int rotation_hz, int noise_mg)
{
    if (sample_rate_hz <= 0 || rotation_hz <= 0 || noise_mg < 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (rotation_hz * 4 * 2 > sample_rate_hz) {
        // 4X harmonic must stay below Nyquist or it aliases.
        ESP_LOGW(TAG, "rotation %d Hz: 4X harmonic is above Nyquist (%d Hz) and will alias",
                 rotation_hz, sample_rate_hz / 2);
    }
    s_dt = 1.0f / (float)sample_rate_hz;
    s_rot_hz = (float)rotation_hz;
    s_noise_g = noise_mg / 1000.0f;
    s_phase = 0.0f;
    ESP_LOGW(TAG, "SIMULATED DATA: rotation %d Hz, noise +-%d mg", rotation_hz, noise_mg);
    return ESP_OK;
}

esp_err_t mock_sensor_read_accel(float *ax, float *ay, float *az)
{
    // Slow speed wander: a bounded random walk, about 1 % per second at most.
    s_speed_mult += rand_pm1() * 0.0005f;
    if (s_speed_mult > 1.0f + SPEED_DRIFT_FRAC) s_speed_mult = 1.0f + SPEED_DRIFT_FRAC;
    if (s_speed_mult < 1.0f - SPEED_DRIFT_FRAC) s_speed_mult = 1.0f - SPEED_DRIFT_FRAC;

    float prev_phase = s_phase;
    s_phase += TWO_PI * s_rot_hz * s_speed_mult * s_dt;
    if (s_phase >= FOUR_PI) {
        s_phase -= FOUR_PI;
    }
    // One revolution completed when the phase crosses a multiple of 2*pi.
    bool new_rev = (s_phase < prev_phase) || (prev_phase < TWO_PI && s_phase >= TWO_PI);

    const float p = s_phase;
    float x = 0.0f, y = 0.0f, z = 1.0f;  // gravity on Z, sensor lying flat

    switch (s_mode) {
    case MOCK_MODE_NORMAL:
        x = NORMAL_1X_G * sinf(p) + NORMAL_2X_G * sinf(2.0f * p);
        y = 0.6f * NORMAL_1X_G * cosf(p);
        break;

    case MOCK_MODE_IMBALANCE:
        // Rotating force: same magnitude on X and Y, 90 degrees apart.
        x = IMBALANCE_1X_G * sinf(p) + NORMAL_2X_G * sinf(2.0f * p);
        y = IMBALANCE_1X_G * cosf(p);
        z += 0.1f * IMBALANCE_1X_G * sinf(p);
        break;

    case MOCK_MODE_LOOSE: {
        float h = LOOSE_HALF_X_G * sinf(0.5f * p)
                + LOOSE_1X_G * sinf(p)
                + LOOSE_2X_G * sinf(2.0f * p + 0.7f)
                + LOOSE_3X_G * sinf(3.0f * p + 1.9f)
                + LOOSE_4X_G * sinf(4.0f * p + 0.3f);
        if (new_rev) {
            s_t_since_impact = 0.0f;
        }
        float impact = IMPACT_G * expf(-s_t_since_impact / IMPACT_TAU_S)
                     * sinf(TWO_PI * IMPACT_RING_HZ * s_t_since_impact);
        s_t_since_impact += s_dt;
        x = h + 0.3f * impact;
        y = 0.5f * h;
        z += 0.5f * h + impact;  // a loose base rattles vertically
        break;
    }
    }

    *ax = clamp_fs(x + s_noise_g * rand_pm1());
    *ay = clamp_fs(y + s_noise_g * rand_pm1());
    *az = clamp_fs(z + s_noise_g * rand_pm1());
    return ESP_OK;
}

void mock_sensor_set_mode(mock_mode_t mode)
{
    static const char *names[] = { "normal", "imbalance", "loose" };
    s_mode = mode;
    ESP_LOGI(TAG, "Mock fault mode: %s", names[mode]);
}

mock_mode_t mock_sensor_get_mode(void)
{
    return s_mode;
}

void mock_sensor_get_diag(sensor_diag_t *out)
{
    *out = s_diag;
}
