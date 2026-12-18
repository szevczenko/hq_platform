/**
 * @file hal_can_esp_internal.h
 * @brief Backends of the ESP CAN HAL dispatcher (private)
 */

#ifndef HAL_CAN_ESP_INTERNAL_H
#define HAL_CAN_ESP_INTERNAL_H

#include "../hal_can_backend.h"

/** On-chip TWAI controller (esp_driver_twai), controller 0. */
extern const hal_can_backend_ops_t hal_can_twai_ops;

#endif /* HAL_CAN_ESP_INTERNAL_H */
