# Board support for ESP32-S3 DevKitC-1 style boards (N16R8).
idf_component_register(
    SRCS "board.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_driver_gpio
)
