/**
 * @file hal_can.h
 * @brief Portable CAN HAL public API (classic CAN)
 *
 * Normative public API contract for a CAN controller. The header is
 * self-contained C99 and exposes no target-specific type: the POSIX backend
 * (Linux SocketCAN or an in-process virtual bus), and later the ESP-IDF TWAI
 * backend, implement exactly this interface.
 *
 * Scope
 * -----
 *   - open/close a controller by index with a bitrate and a mode,
 *   - classic CAN frames with 11-bit and 29-bit identifiers (J1939 needs
 *     29-bit, CANopen 11-bit), data and remote frames,
 *   - non-blocking transmit into a bounded queue ("queue full" is a distinct
 *     result),
 *   - polled receive with a timeout,
 *   - acceptance filters,
 *   - bus state, error counters and a recovery request after bus-off.
 *
 * Receive model (polled, not callback)
 * ------------------------------------
 * Frames are delivered by hal_can_receive(), which blocks up to a timeout.
 * The layer above (the hq_can service) owns one reader task or thread that
 * calls it in a loop. This works the same way on every target: on ESP-IDF the
 * driver fills its queue from the ISR and the call waits on that queue; on
 * POSIX it waits on the socket or on the virtual bus. The HAL therefore never
 * creates a thread and never invokes application code from a driver context.
 *
 * Ownership and threading
 * -----------------------
 *   - A controller is initialized once with hal_can_init() and released with
 *     hal_can_deinit(). Initializing an already initialized controller
 *     returns #HAL_ERR_ALREADY_INITIALIZED and leaves it unchanged;
 *     deinitializing one that is not initialized returns
 *     #HAL_ERR_NOT_INITIALIZED.
 *   - hal_can_init() and hal_can_deinit() must not race with any other call
 *     on the same controller. Between them hal_can_send(),
 *     hal_can_receive(), hal_can_get_status(), hal_can_set_filters() and
 *     hal_can_recover() may be called concurrently from different threads
 *     (a reader thread plus the application is the intended use).
 *
 * CAN FD
 * ------
 * Only classic frames are implemented. #hal_can_frame_t keeps the length in a
 * byte and has a reserved flag field so a later FD extension can widen the
 * payload without changing the meaning of the existing members.
 */

#ifndef HAL_CAN_H
#define HAL_CAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hal_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Number of controllers the HAL addresses (valid indices: 0 .. N-1). */
#define HAL_CAN_MAX_CONTROLLERS 2u

/** Largest 11-bit (standard) identifier. */
#define HAL_CAN_STD_ID_MAX 0x7FFu
/** Largest 29-bit (extended) identifier. */
#define HAL_CAN_EXT_ID_MAX 0x1FFFFFFFu
/** Payload bytes of a classic CAN frame. */
#define HAL_CAN_MAX_DATA_LEN 8u

/** Controller index, 0 .. #HAL_CAN_MAX_CONTROLLERS - 1. */
typedef uint8_t hal_can_controller_t;

/** Operating mode of a controller. */
typedef enum hal_can_mode {
	HAL_CAN_MODE_NORMAL = 0, /**< Transmit and receive; frames are ACKed. */
	HAL_CAN_MODE_LISTEN_ONLY =
		1, /**< Receive only; hal_can_send() returns #HAL_ERR_PERMISSION. */
	HAL_CAN_MODE_LOOPBACK =
		2 /**< Own frames are received back by the sender. Whether the bus is also driven is backend-specific. */
} hal_can_mode_t;

/** Controller state on the bus. */
typedef enum hal_can_state {
	HAL_CAN_STATE_ERROR_ACTIVE = 0, /**< Normal operation. */
	HAL_CAN_STATE_ERROR_PASSIVE = 1, /**< Error counter above 127. */
	HAL_CAN_STATE_BUS_OFF = 2 /**< Disconnected after too many errors. */
} hal_can_state_t;

/** Configuration passed to hal_can_init(). */
typedef struct hal_can_config {
	uint32_t bitrate; /**< Bits per second, nonzero (125000, 250000, 500000, 1000000 ...). */
	hal_can_mode_t mode;
	uint16_t tx_queue_len; /**< Bound of the transmit queue; 0 selects the backend default. */
	uint16_t rx_queue_len; /**< Bound of the receive queue; 0 selects the backend default. */
} hal_can_config_t;

/** One classic CAN frame. */
typedef struct hal_can_frame {
	uint32_t id; /**< 11-bit or 29-bit identifier, see @c extended. */
	bool extended; /**< true: 29-bit identifier. */
	bool remote; /**< true: remote transmission request (no data). */
	uint8_t len; /**< Data length 0 .. #HAL_CAN_MAX_DATA_LEN (DLC for remote frames). */
	uint8_t flags; /**< Reserved for CAN FD; must be 0 today. */
	uint8_t data[HAL_CAN_MAX_DATA_LEN];
} hal_can_frame_t;

/**
 * Acceptance filter: a frame is accepted when
 * `(frame.id & mask) == (id & mask)` and its `extended` flag equals @c
 * extended. A mask of 0 accepts every identifier of that format.
 */
typedef struct hal_can_filter {
	uint32_t id;
	uint32_t mask;
	bool extended;
} hal_can_filter_t;

/** Bus state and counters returned by hal_can_get_status(). */
typedef struct hal_can_status {
	hal_can_state_t state;
	uint32_t tx_error_counter; /**< 0 when the backend cannot report it. */
	uint32_t rx_error_counter; /**< 0 when the backend cannot report it. */
	uint32_t tx_pending; /**< Frames accepted by send but not yet on the bus. */
	uint32_t rx_overflow_count; /**< Received frames dropped because the queue was full. */
	uint32_t tx_failed_count; /**< Frames the controller gave up on (no ACK, bus-off). */
} hal_can_status_t;

/**
 * @brief Open a controller.
 * @return #HAL_OK; #HAL_ERR_INVALID_ARGUMENT (NULL config, bad mode, zero
 *         bitrate); #HAL_ERR_OUT_OF_RANGE (controller index);
 *         #HAL_ERR_ALREADY_INITIALIZED; #HAL_ERR_NOT_SUPPORTED (the backend
 *         cannot provide this controller or mode); #HAL_ERR_NO_RESOURCE;
 *         #HAL_ERROR (the underlying interface cannot be opened).
 */
hal_status_t hal_can_init(hal_can_controller_t controller,
			  const hal_can_config_t *config);

/** @brief Close a controller and drop queued frames. */
hal_status_t hal_can_deinit(hal_can_controller_t controller);

/**
 * @brief Queue one frame for transmission without blocking.
 * @return #HAL_OK when the frame was accepted; #HAL_ERR_QUEUE_FULL when the
 *         transmit queue is full (the frame was not accepted, retry later);
 *         #HAL_ERR_PERMISSION in listen-only mode or while bus-off;
 *         #HAL_ERR_INVALID_ARGUMENT for a malformed frame (identifier too
 *         large for its format, len > 8, remote frame with data, non-zero
 *         flags); #HAL_ERR_NOT_INITIALIZED.
 */
hal_status_t hal_can_send(hal_can_controller_t controller,
			  const hal_can_frame_t *frame);

/**
 * @brief Wait for the next accepted frame.
 * @param timeout_ms 0 polls once, UINT32_MAX waits without a limit.
 * @return #HAL_OK with @p frame filled; #HAL_ERR_TIMEOUT when nothing arrived
 *         in time; #HAL_ERR_NOT_INITIALIZED (also when the controller is
 *         closed while waiting).
 */
hal_status_t hal_can_receive(hal_can_controller_t controller,
			     hal_can_frame_t *frame, uint32_t timeout_ms);

/**
 * @brief Replace the acceptance filters.
 *
 * @p count == 0 (and @p filters may be NULL) accepts every frame. At most
 * #HAL_CAN_MAX_FILTERS filters are supported; more returns
 * #HAL_ERR_OUT_OF_RANGE. Frames already in the receive queue are not
 * re-filtered.
 */
hal_status_t hal_can_set_filters(hal_can_controller_t controller,
				 const hal_can_filter_t *filters, size_t count);

/** Largest number of acceptance filters accepted by hal_can_set_filters(). */
#define HAL_CAN_MAX_FILTERS 8u

/** @brief Read the bus state and counters. */
hal_status_t hal_can_get_status(hal_can_controller_t controller,
				hal_can_status_t *status);

/**
 * @brief Request recovery from bus-off.
 *
 * A controller that is not bus-off is left unchanged and #HAL_OK is
 * returned. Otherwise the backend restarts it; the new state is visible
 * through hal_can_get_status(). #HAL_ERR_NOT_SUPPORTED when the backend
 * cannot restart the interface, #HAL_ERR_PERMISSION when the platform
 * refuses it.
 */
hal_status_t hal_can_recover(hal_can_controller_t controller);

#ifdef __cplusplus
}
#endif

#endif /* HAL_CAN_H */
