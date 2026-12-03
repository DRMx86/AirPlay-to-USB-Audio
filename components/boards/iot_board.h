#pragma once

#include "esp_err.h"
#include <stdbool.h>

/**
 * Board support for the Seeed Studio XIAO ESP32S3 (8 MB flash, 8 MB octal PSRAM).
 *
 * Pin facts that matter for this firmware:
 *   - GPIO19 / GPIO20 (USB D- / D+) are the XIAO's single USB-C port. The USB
 *     host drives the DAC dongle through it.
 *   - GPIO43 / GPIO44 (D6 / D7 pads) are UART0 TX / RX: the serial log.
 *   - GPIO26-37 are used by the flash and octal PSRAM (not on the XIAO pads).
 *   - GPIO0 is the BOOT button and GPIO21 the user LED (active low).
 */
#define BOARD_NAME "Seeed XIAO ESP32S3"

/** Initialize board-specific hardware. Safe to call more than once. */
esp_err_t iot_board_init(void);

/** @return true once iot_board_init() has run. */
bool iot_board_is_init(void);

/** @return the board name (never NULL). */
const char *iot_board_get_info(void);
