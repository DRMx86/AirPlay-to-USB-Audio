/**
 * @file board.c
 * @brief ESP32-S3 DevKitC-1 (N16R8) board support.
 *
 * This board needs no board-specific start-up for this firmware: Wi-Fi, PSRAM
 * and the native USB port are all set up by their own components.
 */

#include "iot_board.h"

#include "esp_log.h"

static const char TAG[] = "board";

static bool s_board_initialized;

const char *iot_board_get_info(void) {
  return BOARD_NAME;
}

bool iot_board_is_init(void) {
  return s_board_initialized;
}

esp_err_t iot_board_init(void) {
  if (s_board_initialized) {
    return ESP_OK;
  }
  s_board_initialized = true;
  ESP_LOGI(TAG, "%s ready", BOARD_NAME);
  return ESP_OK;
}
