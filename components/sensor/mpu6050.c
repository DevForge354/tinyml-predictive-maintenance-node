/**
 * @file mpu6050.c
 * @brief MPU6050 accelerometer driver using the ESP-IDF v5 i2c_master API.
 *
 * Compiled to nothing when CONFIG_PROJECT_USE_MOCK_SENSOR is on.
 *
 * Fault detection:
 *  - I2C errors are returned to the caller (the sampler decides when to recover).
 *  - "Duplicate" = all 6 accel bytes identical to the previous read. A real,
 *    noisy accelerometer almost never repeats all 48 bits, so an isolated
 *    duplicate means we read before the chip produced a new sample. That happens
 *    because the ESP32 timer and the MPU6050's internal 1 kHz clock are not
 *    synchronised (see README, Known limitations).
 *  - "Stuck" = STUCK_LIMIT duplicates in a row: the chip has stopped updating
 *    (brown-out, lost configuration, or a bus returning constant data).
 *  - "Spurious" (data-ready sampling only): INT_STATUS (0x3A, directly before the
 *    accel registers, so it comes in the same burst read) says no new sample.
 *    Measured with the motor running: noise on the INT wire produced extra pulses
 *    (tick rate up to 1,017 Hz, periods down to 0 us). Reading INT_STATUS also
 *    clears it, so the next real sample sets it again.
 */
#include "sdkconfig.h"

#if !CONFIG_PROJECT_USE_MOCK_SENSOR

#include <string.h>
#include "mpu6050.h"
#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "mpu6050";

/* Register map (MPU-6000/6050 Register Map, rev 4.2) */
#define REG_SMPLRT_DIV   0x19
#define REG_CONFIG       0x1A
#define REG_ACCEL_CONFIG 0x1C
#define REG_INT_PIN_CFG  0x37
#define REG_INT_ENABLE   0x38
#define REG_INT_STATUS   0x3A   // bit 0: new data ready; cleared by reading it
#define REG_ACCEL_XOUT_H 0x3B
#define REG_PWR_MGMT_1   0x6B
#define REG_WHO_AM_I     0x75

/* ACCEL_CONFIG AFS_SEL=1: +-4 g, 8192 LSB/g (matches SENSOR_LSB_PER_G) */
#define ACCEL_FS_4G      (1 << 3)
#define ACCEL_LSB_PER_G  ((float)SENSOR_LSB_PER_G)

/* DLPF_CFG=1: accel bandwidth 184 Hz, 2 ms delay. Anti-aliasing for 1 kHz
 * sampling (Nyquist = 500 Hz) that still keeps the fan's main harmonics.
 * ASSUMPTION: the fault signatures of interest are below about 180 Hz. */
#define DLPF_CFG_184HZ   0x01
#define PWR_CLK_PLL_X    0x01
#define PWR_DEVICE_RESET 0x80

/* A 7-byte read at 400 kHz takes about 0.2 ms. 5 ms is generous and still
 * limits a hung transfer to 5 missed sample slots instead of tens. */
#define I2C_TIMEOUT_MS   5

#define STUCK_LIMIT      100   // 100 identical reads = 100 ms frozen at 1 kHz

/* WHO_AM_I values of parts that share the MPU6050 accel register layout.
 * 0x68 MPU6050, 0x70 MPU6500, 0x71 MPU9250, 0x73 MPU9255, 0x72/0x98 common clones. */
static const uint8_t KNOWN_IDS[] = { 0x68, 0x70, 0x71, 0x72, 0x73, 0x98 };

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;

static uint8_t s_last_raw[6];
static uint32_t s_same_count;
static sensor_diag_t s_diag;

static esp_err_t write_reg(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_dev, buf, sizeof(buf), I2C_TIMEOUT_MS);
}

static esp_err_t read_regs(uint8_t reg, uint8_t *out, size_t len)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, out, len, I2C_TIMEOUT_MS);
}

/* Write a register and read it back. Catches clones or half-dead chips that
 * ACK writes but ignore them. */
static esp_err_t write_verify(uint8_t reg, uint8_t val, const char *what)
{
    ESP_RETURN_ON_ERROR(write_reg(reg, val), TAG, "%s: write failed", what);
    uint8_t rb = 0;
    ESP_RETURN_ON_ERROR(read_regs(reg, &rb, 1), TAG, "%s: read-back failed", what);
    ESP_RETURN_ON_FALSE(rb == val, ESP_ERR_INVALID_RESPONSE, TAG,
                        "%s: wrote 0x%02X, read back 0x%02X", what, val, rb);
    return ESP_OK;
}

static esp_err_t check_who_am_i(void)
{
    uint8_t who = 0;
    ESP_RETURN_ON_ERROR(read_regs(REG_WHO_AM_I, &who, 1), TAG, "WHO_AM_I read failed");
    for (size_t i = 0; i < sizeof(KNOWN_IDS); i++) {
        if (who == KNOWN_IDS[i]) {
            if (who == 0x68) {
                ESP_LOGI(TAG, "WHO_AM_I = 0x68 (MPU6050)");
            } else {
                ESP_LOGW(TAG, "WHO_AM_I = 0x%02X: compatible part or clone, continuing", who);
            }
            return ESP_OK;
        }
    }
    // 0x00 / 0xFF usually mean a floating or shorted bus, not a real chip.
    ESP_LOGE(TAG, "WHO_AM_I = 0x%02X is not an MPU6050-family ID", who);
    return ESP_ERR_NOT_FOUND;
}

/* Chip configuration shared by first init and recovery. */
static esp_err_t configure(void)
{
    ESP_RETURN_ON_ERROR(check_who_am_i(), TAG, "identity check failed");

    ESP_RETURN_ON_ERROR(write_reg(REG_PWR_MGMT_1, PWR_DEVICE_RESET), TAG, "reset failed");
    vTaskDelay(pdMS_TO_TICKS(100));  // datasheet: wait for the reset to complete
    ESP_RETURN_ON_ERROR(write_verify(REG_PWR_MGMT_1, PWR_CLK_PLL_X, "wake"), TAG, "");
    vTaskDelay(pdMS_TO_TICKS(10));   // let the PLL settle
    ESP_RETURN_ON_ERROR(write_verify(REG_CONFIG, DLPF_CFG_184HZ, "DLPF"), TAG, "");
    // Internal rate = 1 kHz / (1 + SMPLRT_DIV) when the DLPF is on.
    ESP_RETURN_ON_ERROR(write_verify(REG_SMPLRT_DIV,
                                     (uint8_t)(1000 / CONFIG_PROJECT_SAMPLE_RATE_HZ - 1),
                                     "sample rate"), TAG, "");
#if CONFIG_PROJECT_SAMPLING_DRDY
    // INT pin: active high, push-pull, 50 us pulse per new sample (no latch).
    // The device reset above clears these, so they are re-applied on every recovery.
    ESP_RETURN_ON_ERROR(write_verify(REG_INT_PIN_CFG, 0x00, "INT pin config"), TAG, "");
    ESP_RETURN_ON_ERROR(write_verify(REG_INT_ENABLE, 0x01, "data-ready interrupt"), TAG, "");
#endif
    ESP_RETURN_ON_ERROR(write_verify(REG_ACCEL_CONFIG, ACCEL_FS_4G, "range"), TAG, "");
    vTaskDelay(pdMS_TO_TICKS(5));    // allow the first samples through the filter

    memset(s_last_raw, 0, sizeof(s_last_raw));
    s_same_count = 0;
    return ESP_OK;
}

/* Safe to call again after a failure: the bus and device handles are created
 * once and reused, so app_main can simply retry until the sensor appears. */
esp_err_t mpu6050_init(void)
{
    if (s_bus == NULL) {
        i2c_master_bus_config_t bus_cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = CONFIG_PROJECT_I2C_SDA_GPIO,
            .scl_io_num = CONFIG_PROJECT_I2C_SCL_GPIO,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            // Most GY-521 breakouts already have 4.7k pull-ups. The weak internal
            // ones (about 45k) are enabled only as a fallback.
            .flags.enable_internal_pullup = true,
        };
        ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_bus), TAG, "I2C bus create failed");
    }

    // The ESP32 can reset while the sensor is mid-byte (reflash, RESET button,
    // wires moved with power on). The sensor does not reset with it and can keep
    // holding SDA low, so the first probe times out. This was seen on hardware
    // after re-wiring. Clocking the bus free (9 SCL pulses) clears that state,
    // so do it before giving up.
    esp_err_t err = i2c_master_probe(s_bus, CONFIG_PROJECT_MPU6050_ADDR, 50);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "probe failed (%s), clearing the I2C bus and retrying", esp_err_to_name(err));
        i2c_master_bus_reset(s_bus);
        err = i2c_master_probe(s_bus, CONFIG_PROJECT_MPU6050_ADDR, 50);
    }
    ESP_RETURN_ON_ERROR(err, TAG,
                        "No device at 0x%02X. Check wiring: SDA=GPIO%d, SCL=GPIO%d, VCC=3.3V, GND",
                        CONFIG_PROJECT_MPU6050_ADDR, CONFIG_PROJECT_I2C_SDA_GPIO,
                        CONFIG_PROJECT_I2C_SCL_GPIO);

    if (s_dev == NULL) {
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = CONFIG_PROJECT_MPU6050_ADDR,
            .scl_speed_hz = CONFIG_PROJECT_I2C_FREQ_HZ,
        };
        ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev), TAG,
                            "add device failed");
    }

    ESP_RETURN_ON_ERROR(configure(), TAG, "configuration failed");
    ESP_LOGI(TAG, "Configured and verified: +-4 g, DLPF 184 Hz, I2C %d Hz",
             CONFIG_PROJECT_I2C_FREQ_HZ);
    return ESP_OK;
}

esp_err_t mpu6050_recover(void)
{
    if (s_bus == NULL || s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    // Clocks out up to 9 SCL pulses to free a slave stuck holding SDA low.
    esp_err_t err = i2c_master_bus_reset(s_bus);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "bus reset failed: %s", esp_err_to_name(err));
    }
    err = configure();
    if (err == ESP_OK) {
        s_diag.recoveries++;
        ESP_LOGI(TAG, "sensor recovered");
    }
    return err;
}

esp_err_t mpu6050_read_accel(float *ax, float *ay, float *az)
{
    uint8_t buf[7];   // INT_STATUS + 6 accel bytes in one transfer
    esp_err_t err = read_regs(REG_INT_STATUS, buf, sizeof(buf));
    if (err != ESP_OK) {
        s_diag.i2c_errors++;
        return err;
    }
#if CONFIG_PROJECT_SAMPLING_DRDY
    if ((buf[0] & 0x01) == 0) {
        s_diag.spurious++;
        return ESP_ERR_NOT_FINISHED;   // woken by noise: no new sample
    }
#endif
    const uint8_t *raw = buf + 1;

    if (memcmp(raw, s_last_raw, sizeof(s_last_raw)) == 0) {
        s_diag.duplicates++;
        if (++s_same_count == STUCK_LIMIT) {
            s_diag.stuck_events++;
        }
        if (s_same_count >= STUCK_LIMIT) {
            return ESP_ERR_INVALID_RESPONSE;
        }
    } else {
        s_same_count = 0;
        memcpy(s_last_raw, raw, sizeof(s_last_raw));
    }

    // Each axis is a big-endian two's-complement 16-bit value. The cast to
    // int16_t gives the correct sign (GCC defines the narrowing as modulo 2^16).
    int16_t x = (int16_t)((raw[0] << 8) | raw[1]);
    int16_t y = (int16_t)((raw[2] << 8) | raw[3]);
    int16_t z = (int16_t)((raw[4] << 8) | raw[5]);

    if (x == INT16_MAX || x == INT16_MIN || y == INT16_MAX || y == INT16_MIN ||
        z == INT16_MAX || z == INT16_MIN) {
        s_diag.saturated++;  // vibration exceeds +-4 g: consider the +-8 g range
    }

    *ax = x / ACCEL_LSB_PER_G;
    *ay = y / ACCEL_LSB_PER_G;
    *az = z / ACCEL_LSB_PER_G;
    return ESP_OK;
}

void mpu6050_get_diag(sensor_diag_t *out)
{
    *out = s_diag;
}

#endif /* !CONFIG_PROJECT_USE_MOCK_SENSOR */
