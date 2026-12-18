/**
 * @file hal_can_backend.h
 * @brief Private contract between the CAN HAL dispatcher and a CAN backend
 *
 * Every platform has one dispatcher (posix/hal_can_posix.c,
 * esp/hal_can_esp.c) that implements hal_can.h: it validates arguments and
 * frames, tracks the state of each controller and keeps hal_can_deinit() safe
 * while another thread is blocked in hal_can_receive(). What it delegates to a
 * backend is this table. A new transport (SocketCAN, the on-chip TWAI
 * controller, an MCP2515 on SPI ...) is a new table; hal_can.h and every
 * layer above stay unchanged.
 *
 * Not part of the public interface: include it only from HAL sources.
 */

#ifndef HAL_CAN_BACKEND_H
#define HAL_CAN_BACKEND_H

#include <stddef.h>
#include <stdint.h>

#include "hal_can.h"
#include "hal_types.h"

typedef struct hal_can_backend_ops {
	/**
	 * Open the controller. @p iface is the platform's interface name
	 * (POSIX) or NULL when the platform has no such notion (ESP).
	 */
	hal_status_t (*open)(void **ctx, hal_can_controller_t controller,
			     const char *iface, const hal_can_config_t *config);
	void (*close)(void *ctx);
	/** Unblock every receive() in progress; they return NOT_INITIALIZED. */
	void (*wake)(void *ctx);
	hal_status_t (*send)(void *ctx, const hal_can_frame_t *frame);
	hal_status_t (*receive)(void *ctx, hal_can_frame_t *frame,
				uint32_t timeout_ms);
	hal_status_t (*set_filters)(void *ctx, const hal_can_filter_t *filters,
				    size_t count);
	hal_status_t (*get_status)(void *ctx, hal_can_status_t *status);
	hal_status_t (*recover)(void *ctx);
} hal_can_backend_ops_t;

#define HAL_CAN_DEFAULT_TX_QUEUE 32u
#define HAL_CAN_DEFAULT_RX_QUEUE 64u
#define HAL_CAN_MAX_QUEUE 1024u

/** 1 when @p frame passes the filter set (an empty set accepts everything). */
static inline int hal_can_filters_accept(const hal_can_filter_t *filters,
					 size_t count,
					 const hal_can_frame_t *frame)
{
	size_t i;

	if (count == 0u)
		return 1;
	for (i = 0; i < count; ++i) {
		if (filters[i].extended != frame->extended)
			continue;
		if ((frame->id & filters[i].mask) ==
		    (filters[i].id & filters[i].mask))
			return 1;
	}
	return 0;
}

#endif /* HAL_CAN_BACKEND_H */
