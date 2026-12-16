/**
 * @file hal_can_posix.c
 * @brief POSIX CAN HAL: argument validation, controller slots, dispatch
 *
 * Implements hal_can.h for host builds. One slot per controller holds the
 * selected backend (see hal_posix_can.h and hal_can_posix_internal.h). The
 * slot lock protects only the slot itself; backend calls run outside it so
 * a blocking receive never stalls a send. A call counter lets
 * hal_can_deinit() wake blocked receivers and wait until no call is in
 * flight before the backend context is destroyed.
 */

#define _GNU_SOURCE

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hal_can.h"
#include "hal_can_posix_internal.h"
#include "hal_posix_can.h"

typedef struct can_slot {
	bool initialized;
	bool closing;
	unsigned in_flight;
	const hal_can_backend_ops_t *ops;
	void *ctx;
	hal_can_mode_t mode;
	char bound[HAL_POSIX_CAN_IFACE_MAX];
} can_slot_t;

static can_slot_t s_slots[HAL_CAN_MAX_CONTROLLERS];
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_idle = PTHREAD_COND_INITIALIZER;

static bool is_loop_name(const char *name)
{
	return strcmp(name, "loop") == 0 || strncmp(name, "loop:", 5u) == 0;
}

/* Take a reference on an initialized slot, or return the reason. */
static hal_status_t acquire(hal_can_controller_t controller, can_slot_t **out)
{
	hal_status_t status = HAL_OK;
	can_slot_t *slot;

	if (controller >= HAL_CAN_MAX_CONTROLLERS)
		return HAL_ERR_OUT_OF_RANGE;

	slot = &s_slots[controller];
	pthread_mutex_lock(&s_lock);
	if (!slot->initialized || slot->closing)
		status = HAL_ERR_NOT_INITIALIZED;
	else
		slot->in_flight++;
	pthread_mutex_unlock(&s_lock);

	*out = slot;
	return status;
}

static void release(can_slot_t *slot)
{
	pthread_mutex_lock(&s_lock);
	if (--slot->in_flight == 0u)
		pthread_cond_broadcast(&s_idle);
	pthread_mutex_unlock(&s_lock);
}

static bool frame_valid(const hal_can_frame_t *frame)
{
	const uint32_t id_max =
		frame->extended ? HAL_CAN_EXT_ID_MAX : HAL_CAN_STD_ID_MAX;

	if (frame->id > id_max || frame->len > HAL_CAN_MAX_DATA_LEN ||
	    frame->flags != 0u)
		return false;
	/* A remote frame carries a DLC but no data. */
	if (frame->remote) {
		size_t i;

		for (i = 0; i < HAL_CAN_MAX_DATA_LEN; ++i) {
			if (frame->data[i] != 0u)
				return false;
		}
	}
	return true;
}

hal_status_t hal_posix_can_bind(hal_can_controller_t controller,
				const char *iface)
{
	hal_status_t status = HAL_OK;
	can_slot_t *slot;

	if (controller >= HAL_CAN_MAX_CONTROLLERS)
		return HAL_ERR_OUT_OF_RANGE;
	if (iface != NULL &&
	    (iface[0] == '\0' || strlen(iface) >= HAL_POSIX_CAN_IFACE_MAX))
		return HAL_ERR_INVALID_ARGUMENT;

	slot = &s_slots[controller];
	pthread_mutex_lock(&s_lock);
	if (slot->initialized)
		status = HAL_ERR_ALREADY_INITIALIZED;
	else if (iface == NULL)
		slot->bound[0] = '\0';
	else
		strcpy(slot->bound, iface);
	pthread_mutex_unlock(&s_lock);
	return status;
}

hal_status_t hal_can_init(hal_can_controller_t controller,
			  const hal_can_config_t *config)
{
	char iface[HAL_POSIX_CAN_IFACE_MAX];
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
		return HAL_ERR_OUT_OF_RANGE;

	slot = &s_slots[controller];
	pthread_mutex_lock(&s_lock);
	if (slot->initialized) {
		pthread_mutex_unlock(&s_lock);
		return HAL_ERR_ALREADY_INITIALIZED;
	}
	if (slot->bound[0] != '\0') {
		strcpy(iface, slot->bound);
	} else {
		char var[24];
		const char *env;

		(void)snprintf(var, sizeof(var), "HQ_CAN%u_IFACE",
			       (unsigned)controller);
		env = getenv(var);
		if (env != NULL && env[0] != '\0' &&
		    strlen(env) < sizeof(iface))
			strcpy(iface, env);
		else
			strcpy(iface, "loop");
	}
	/* Reserve the slot while the backend opens, so a concurrent init of
	 * the same controller is rejected. */
	slot->initialized = true;
	slot->closing = true;
	pthread_mutex_unlock(&s_lock);

	ops = is_loop_name(iface) ? &hal_can_loopback_ops :
				    &hal_can_socketcan_ops;
	status = ops->open(&ctx, controller, iface, config);

	pthread_mutex_lock(&s_lock);
	if (status == HAL_OK) {
		slot->ops = ops;
		slot->ctx = ctx;
		slot->mode = config->mode;
		slot->closing = false;
	} else {
		slot->initialized = false;
		slot->closing = false;
	}
	pthread_mutex_unlock(&s_lock);
	return status;
}

hal_status_t hal_can_deinit(hal_can_controller_t controller)
{
	can_slot_t *slot;

	if (controller >= HAL_CAN_MAX_CONTROLLERS)
		return HAL_ERR_OUT_OF_RANGE;

	slot = &s_slots[controller];
	pthread_mutex_lock(&s_lock);
	if (!slot->initialized || slot->closing) {
		pthread_mutex_unlock(&s_lock);
		return HAL_ERR_NOT_INITIALIZED;
	}
	slot->closing = true;
	slot->ops->wake(slot->ctx);
	while (slot->in_flight != 0u)
		pthread_cond_wait(&s_idle, &s_lock);
	pthread_mutex_unlock(&s_lock);

	slot->ops->close(slot->ctx);

	pthread_mutex_lock(&s_lock);
	slot->ops = NULL;
	slot->ctx = NULL;
	slot->initialized = false;
	slot->closing = false;
	pthread_mutex_unlock(&s_lock);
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
