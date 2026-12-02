/**
 * @file sensor.c
 * @brief Dispatches the common sensor API to the backend chosen in Kconfig.
 */
#include "sensor.h"
#include <string.h>
#include "sdkconfig.h"
#include "esp_log.h"

#if CONFIG_PROJECT_USE_MOCK_SENSOR
#include "mock_sensor.h"
#else
#include "mpu6050.h"
#endif

static const char *TAG = "sensor";

esp_err_t sensor_init(void)
{
    ESP_LOGI(TAG, "Backend: %s", sensor_backend_name());
#if CONFIG_PROJECT_USE_MOCK_SENSOR
    esp_err_t err = mock_sensor_init(CONFIG_PROJECT_SAMPLE_RATE_HZ,
                                     CONFIG_PROJECT_MOCK_ROTATION_HZ,
                                     CONFIG_PROJECT_MOCK_NOISE_MG);
    if (err != ESP_OK) {
        return err;
    }
    // The recording label selects the simulated fault, so each class really differs.
    // Updated at runtime via sensor_notify_label() when the UART 'label' command runs.
#if CONFIG_PROJECT_LABEL_IMBALANCE
    mock_sensor_set_mode(MOCK_MODE_IMBALANCE);
#elif CONFIG_PROJECT_LABEL_LOOSE
    mock_sensor_set_mode(MOCK_MODE_LOOSE);
#else
    mock_sensor_set_mode(MOCK_MODE_NORMAL);
#endif
    return ESP_OK;
#else
    return mpu6050_init();
#endif
}

esp_err_t sensor_read_accel(float *ax, float *ay, float *az)
{
#if CONFIG_PROJECT_USE_MOCK_SENSOR
    return mock_sensor_read_accel(ax, ay, az);
#else
    return mpu6050_read_accel(ax, ay, az);
#endif
}

esp_err_t sensor_recover(void)
{
#if CONFIG_PROJECT_USE_MOCK_SENSOR
    return ESP_OK;  // the mock cannot fail
#else
    return mpu6050_recover();
#endif
}

void sensor_get_diag(sensor_diag_t *out)
{
#if CONFIG_PROJECT_USE_MOCK_SENSOR
    mock_sensor_get_diag(out);
#else
    mpu6050_get_diag(out);
#endif
}

const char *sensor_backend_name(void)
{
#if CONFIG_PROJECT_USE_MOCK_SENSOR
    return "mock";
#else
    return "mpu6050";
#endif
}

bool sensor_is_simulated(void)
{
#if CONFIG_PROJECT_USE_MOCK_SENSOR
    return true;
#else
    return false;
#endif
}

void sensor_notify_label(const char *label)
{
#if CONFIG_PROJECT_USE_MOCK_SENSOR
    if (label == NULL) {
        return;
    }
    if (strcmp(label, "imbalance") == 0) {
        mock_sensor_set_mode(MOCK_MODE_IMBALANCE);
    } else if (strcmp(label, "loose") == 0) {
        mock_sensor_set_mode(MOCK_MODE_LOOSE);
    } else if (strcmp(label, "normal") == 0) {
        mock_sensor_set_mode(MOCK_MODE_NORMAL);
    }
#else
    (void)label;
#endif
}
