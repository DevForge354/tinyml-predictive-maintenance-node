idf_component_register(SRCS "sensor.c" "mpu6050.c" "mock_sensor.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES esp_driver_i2c)
