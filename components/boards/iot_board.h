#pragma once

#include "esp_err.h"
#include <stdbool.h>

/**
 * Board support for ESP32-S3 DevKitC-1 style boards with an
 * ESP32-S3-WROOM-1-N16R8 module (16 MB flash, 8 MB octal PSRAM).
 *
 * Pin facts that matter for this firmware:
 *   - GPIO19 / GPIO20 (USB D- / D+) are the native USB port; the USB host
 *     drives the DAC dongle through it.
 *   - GPIO43 / GPIO44 are UART0 TX / RX: the serial log (UART port).
 *   - GPIO26-37 are used by the flash and octal PSRAM; GPIO22-25 do not exist.
 */
#define BOARD_NAME "ESP32-S3 DevKitC-1 (N16R8)"

/** Initialize board-specific hardware. Safe to call more than once. */
esp_err_t iot_board_init(void);

/** @return true once iot_board_init() has run. */
bool iot_board_is_init(void);

/** @return the board name (never NULL). */
const char *iot_board_get_info(void);
