/**
 * @file hal_can_esp.c
 * @brief CAN HAL dispatcher for ESP-IDF targets
 *
 * Implements hal_can.h on top of the backend table of hal_can_backend.h:
 * argument and frame validation, per-controller state, and a deinit that is
 * safe while another task is blocked in hal_can_receive(). Backends:
 *
 *   controller 0 - the on-chip TWAI controller (hal_can_twai.c)
 *   controller 1 - reserved for an external controller (MCP2515 over SPI);
 *                  hal_can_init() returns #HAL_ERR_NOT_SUPPORTED until a
 *                  backend is registered for it.
 *
 * The dispatcher is the same logic as posix/hal_can_posix.c, with FreeRTOS
 * friendly synchronisation (atomics and a short sleep instead of a condition
 * variable).
 */

#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

#include "hal_can.h"
#include "hal_can_esp_internal.h"
#include "osal_task.h"

typedef struct can_slot {
	const hal_can_backend_ops_t *ops;
	void *ctx;
	hal_can_mode_t mode;
	atomic_bool open;
	atomic_int in_flight;
} can_slot_t;

static can_slot_t s_slots[HAL_CAN_MAX_CONTROLLERS];

static const hal_can_backend_ops_t *backend_for(hal_can_controller_t controller)
{
	switch (controller) {
	case 0:
		return &hal_can_twai_ops;
	default:
		return NULL;
	}
}

/* Take a reference on an open controller; release() drops it. */
static hal_status_t acquire(hal_can_controller_t controller, can_slot_t **out)
{
	can_slot_t *slot;

	if (controller >= HAL_CAN_MAX_CONTROLLERS)
		return HAL_ERR_OUT_OF_RANGE;
	slot = &s_slots[controller];
	atomic_fetch_add(&slot->in_flight, 1);
	if (!atomic_load(&slot->open)) {
		atomic_fetch_sub(&slot->in_flight, 1);
		return HAL_ERR_NOT_INITIALIZED;
	}
	*out = slot;
	return HAL_OK;
}

static void release(can_slot_t *slot)
{
	atomic_fetch_sub(&slot->in_flight, 1);
}

static bool frame_valid(const hal_can_frame_t *frame)
{
	const uint32_t id_max =
		frame->extended ? HAL_CAN_EXT_ID_MAX : HAL_CAN_STD_ID_MAX;
	size_t i;

	if (frame->id > id_max || frame->len > HAL_CAN_MAX_DATA_LEN ||
	    frame->flags != 0u)
		return false;
	if (frame->remote) {
		for (i = 0; i < HAL_CAN_MAX_DATA_LEN; ++i) {
			if (frame->data[i] != 0u)
				return false;
		}
	}
	return true;
}

hal_status_t hal_can_init(hal_can_controller_t controller,
			  const hal_can_config_t *config)
{
	const hal_can_backend_ops_t *ops;
	hal_status_t status;
	can_slot_t *slot;
	void *ctx = NULL;

	if (config == NULL)
		return HAL_ERR_INVALID_ARGUMENT;
	if (controller >= HAL_CAN_MAX_CONTROLLERS)
		return HAL_ERR_OUT_OF_RANGE;
	if (config->mode != HAL_CAN_MODE_NORMAL &&
	    config->mode != HAL_CAN_MODE_LISTEN_ONLY &&
	    config->mode != HAL_CAN_MODE_LOOPBACK)
		return HAL_ERR_INVALID_ARGUMENT;
	if (config->bitrate == 0u)
		return HAL_ERR_INVALID_ARGUMENT;
	if (config->tx_queue_len > HAL_CAN_MAX_QUEUE ||
	    config->rx_queue_len > HAL_CAN_MAX_QUEUE)
		return HAL_ERR_INVALID_ARGUMENT;

	slot = &s_slots[controller];
	if (atomic_load(&slot->open))
		return HAL_ERR_ALREADY_INITIALIZED;
	ops = backend_for(controller);
	if (ops == NULL)
		return HAL_ERR_NOT_SUPPORTED;

	status = ops->open(&ctx, controller, NULL, config);
	if (status != HAL_OK)
		return status;

	slot->ops = ops;
	slot->ctx = ctx;
	slot->mode = config->mode;
	atomic_store(&slot->open, true);
	return HAL_OK;
}

hal_status_t hal_can_deinit(hal_can_controller_t controller)
{
	can_slot_t *slot;

	if (controller >= HAL_CAN_MAX_CONTROLLERS)
		return HAL_ERR_OUT_OF_RANGE;
	slot = &s_slots[controller];
	if (!atomic_exchange(&slot->open, false))
		return HAL_ERR_NOT_INITIALIZED;

	/* No new call can start; wake the blocked receivers and wait for the
	 * calls already inside the backend before it is torn down. */
	slot->ops->wake(slot->ctx);
	while (atomic_load(&slot->in_flight) != 0)
		(void)osal_task_delay_ms(1u);
	slot->ops->close(slot->ctx);
	slot->ops = NULL;
	slot->ctx = NULL;
	return HAL_OK;
}

hal_status_t hal_can_send(hal_can_controller_t controller,
			  const hal_can_frame_t *frame)
{
	can_slot_t *slot;
	hal_status_t status;

	if (frame == NULL)
		return HAL_ERR_INVALID_ARGUMENT;
	status = acquire(controller, &slot);
	if (status != HAL_OK)
		return status;

	if (!frame_valid(frame))
		status = HAL_ERR_INVALID_ARGUMENT;
	else if (slot->mode == HAL_CAN_MODE_LISTEN_ONLY)
		status = HAL_ERR_PERMISSION;
	else
		status = slot->ops->send(slot->ctx, frame);

	release(slot);
	return status;
}

hal_status_t hal_can_receive(hal_can_controller_t controller,
			     hal_can_frame_t *frame, uint32_t timeout_ms)
{
	can_slot_t *slot;
	hal_status_t status;

	if (frame == NULL)
		return HAL_ERR_INVALID_ARGUMENT;
	status = acquire(controller, &slot);
	if (status != HAL_OK)
		return status;

	status = slot->ops->receive(slot->ctx, frame, timeout_ms);
	release(slot);
	return status;
}

hal_status_t hal_can_set_filters(hal_can_controller_t controller,
				 const hal_can_filter_t *filters, size_t count)
{
	can_slot_t *slot;
	hal_status_t status;
	size_t i;

	if (count != 0u && filters == NULL)
		return HAL_ERR_INVALID_ARGUMENT;
	status = acquire(controller, &slot);
	if (status != HAL_OK)
		return status;

	if (count > HAL_CAN_MAX_FILTERS) {
		status = HAL_ERR_OUT_OF_RANGE;
	} else {
		for (i = 0; i < count; ++i) {
			const uint32_t id_max = filters[i].extended ?
							HAL_CAN_EXT_ID_MAX :
							HAL_CAN_STD_ID_MAX;

			if (filters[i].id > id_max ||
			    filters[i].mask > id_max) {
				status = HAL_ERR_INVALID_ARGUMENT;
				break;
			}
		}
		if (status == HAL_OK)
			status = slot->ops->set_filters(slot->ctx, filters,
							count);
	}

	release(slot);
	return status;
}

hal_status_t hal_can_get_status(hal_can_controller_t controller,
				hal_can_status_t *status_out)
{
	can_slot_t *slot;
	hal_status_t status;

	if (status_out == NULL)
		return HAL_ERR_INVALID_ARGUMENT;
	status = acquire(controller, &slot);
	if (status != HAL_OK)
		return status;

	status = slot->ops->get_status(slot->ctx, status_out);
	release(slot);
	return status;
}

hal_status_t hal_can_recover(hal_can_controller_t controller)
{
	can_slot_t *slot;
	hal_status_t status;

	status = acquire(controller, &slot);
	if (status != HAL_OK)
		return status;

	status = slot->ops->recover(slot->ctx);
	release(slot);
	return status;
}
