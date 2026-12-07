idf_component_register(SRCS "app_main.c"
                       INCLUDE_DIRS "."
                       REQUIRES sensor pipeline features inference uplink esp_driver_uart)
