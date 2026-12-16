/**
 * @file hal_can_posix_internal.h
 * @brief Internal contract between the POSIX CAN dispatcher and its backends
 *
 * Private to src/hal/hq_hal/posix. hal_can_posix.c validates arguments,
 * keeps one slot per controller and forwards to one of two backends through
 * this table: the in-process virtual bus (hal_can_loopback.c) and Linux
 * SocketCAN (hal_can_socketcan.c).
 *
 * Every call receives only arguments the dispatcher already validated. The
 * dispatcher guarantees that open() and close() never overlap another call on
 * the same context; close() is preceded by wake() so a blocked receive()
 * returns #HAL_ERR_NOT_INITIALIZED first.
 */

#ifndef HAL_CAN_POSIX_INTERNAL_H
#define HAL_CAN_POSIX_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "hal_can.h"
#include "hal_types.h"

typedef struct hal_can_backend_ops {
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

extern const hal_can_backend_ops_t hal_can_loopback_ops;
extern const hal_can_backend_ops_t hal_can_socketcan_ops;

/** Default queue bounds used when the configuration passes 0. */
#define HAL_CAN_DEFAULT_TX_QUEUE 32u
#define HAL_CAN_DEFAULT_RX_QUEUE 64u
/** Upper bound accepted for either queue. */
#define HAL_CAN_MAX_QUEUE 1024u

/** Frame acceptance test shared by the backends. */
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

#endif /* HAL_CAN_POSIX_INTERNAL_H */
