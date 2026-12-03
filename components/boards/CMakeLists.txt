# Board support for the Seeed Studio XIAO ESP32S3 (and compatible ESP32-S3 boards).
idf_component_register(
    SRCS "board.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_driver_gpio
)
