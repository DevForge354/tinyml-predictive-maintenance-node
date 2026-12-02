/**
 * @file mpu6050.h
 * @brief Minimal MPU6050 accelerometer driver (ESP-IDF v5 i2c_master API).
 */
#pragma once

#include "esp_err.h"
#include "sensor.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Create the I2C bus, check WHO_AM_I, configure and verify +-4 g and the DLPF. */
esp_err_t mpu6050_init(void);

/** Burst-read the accel registers and convert to g. Also tracks duplicate and stuck output. */
esp_err_t mpu6050_read_accel(float *ax, float *ay, float *az);

/** Reset the I2C bus and re-run the chip configuration. The bus must already exist. */
esp_err_t mpu6050_recover(void);

void mpu6050_get_diag(sensor_diag_t *out);

#ifdef __cplusplus
}
#endif
