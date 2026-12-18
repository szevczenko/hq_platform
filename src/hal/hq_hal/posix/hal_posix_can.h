/**
 * @file hal_posix_can.h
 * @brief Host/POSIX CAN backend selection and test hooks
 *
 * NOT part of the portable HAL API: this header lives in the POSIX backend
 * directory (like hal_posix_inspect.h), so portable code never includes it
 * and the ESP-IDF backend never sees it.
 *
 * Binding a controller to an interface
 * ------------------------------------
 * The POSIX backend maps a controller index to an interface name before
 * hal_can_init():
 *
 *   - "loop" or "loop:<name>"  in-process virtual bus. Controllers bound to
 *                              the same bus see each other's frames, like
 *                              nodes on a real bus; a sender does not receive
 *                              its own frames except in
 *                              #HAL_CAN_MODE_LOOPBACK. Needs no kernel
 *                              support and no hardware: the unit-test
 *                              backend.
 *   - anything else            a Linux SocketCAN interface (`vcan0`, `can0`,
 *                              `slcan0` ...). The interface is configured
 *                              outside the HAL (`ip link ... type can
 *                              bitrate ...`, `slcand -s6 ...`); the bitrate
 *                              in #hal_can_config_t is validated but not
 *                              applied.
 *
 * Without hal_posix_can_bind() the environment variable HQ_CAN<n>_IFACE
 * (for example HQ_CAN0_IFACE=vcan0) selects the interface of controller n,
 * and "loop" is used when it is unset.
 */

#ifndef HAL_POSIX_CAN_H
#define HAL_POSIX_CAN_H

#include <stdbool.h>
#include <stdint.h>

#include "hal_can.h"
#include "hal_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Longest interface name accepted, including the terminating NUL. */
#define HAL_POSIX_CAN_IFACE_MAX 32u

/**
 * @brief Bind @p controller to @p iface; NULL removes the binding.
 * @return #HAL_OK; #HAL_ERR_OUT_OF_RANGE (controller);
 *         #HAL_ERR_INVALID_ARGUMENT (empty or too long name);
 *         #HAL_ERR_ALREADY_INITIALIZED (the controller is open).
 */
hal_status_t hal_posix_can_bind(hal_can_controller_t controller,
				const char *iface);

/**
 * @brief Virtual bus only: hold transmitted frames in the transmit queue.
 *
 * While blocked, hal_can_send() queues frames (tx_pending grows) and
 * returns #HAL_ERR_QUEUE_FULL once the queue is full. Unblocking delivers
 * the queued frames in order. Simulates a bus that cannot take frames.
 */
hal_status_t hal_posix_can_loopback_set_tx_blocked(
	hal_can_controller_t controller, bool blocked);

/**
 * @brief Virtual bus only: force the bus state and error counters.
 *
 * #HAL_CAN_STATE_BUS_OFF makes hal_can_send() fail with
 * #HAL_ERR_PERMISSION until hal_can_recover().
 */
hal_status_t hal_posix_can_loopback_set_bus_state(
	hal_can_controller_t controller, hal_can_state_t state,
	uint32_t tx_error_counter, uint32_t rx_error_counter);

/**
 * @brief Make hal_can_recover() leave a bus-off node in bus-off (virtual bus
 *        only). The flag is cleared when the controller is initialized again.
 */
hal_status_t hal_posix_can_loopback_set_recover_fails(
	hal_can_controller_t controller, bool fails);

#ifdef __cplusplus
}
#endif

#endif /* HAL_POSIX_CAN_H */
