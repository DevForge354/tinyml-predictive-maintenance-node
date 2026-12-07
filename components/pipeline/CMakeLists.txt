idf_component_register(SRCS "pipeline.c"
                       INCLUDE_DIRS "include"
                       REQUIRES sensor
                       PRIV_REQUIRES esp_timer esp_driver_gpio esp_driver_uart features inference uplink)
