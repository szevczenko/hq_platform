/**
 * @file hq_can.c
 * @brief CAN service: controller ownership, dispatch, serialised transmit,
 *        bus-off recovery policy. See include/hq_can.h for the contract.
 */

#include "hq_can.h"

#include <stdatomic.h>
#include <string.h>

#define CAN_UNUSED 0
#define CAN_READY 1
#define CAN_RUNNING 2

#define CAN_DEFAULT_RETRIES 5u
#define CAN_DEFAULT_BACKOFF_MS 100u
#define CAN_DEFAULT_STABLE_MS 2000u
#define CAN_DEFAULT_POLL_MS 20u

/* One owner per HAL controller. Lock-free so it needs no initialization. */
static _Atomic(hq_can_t *) s_owner[HAL_CAN_MAX_CONTROLLERS];

static bool time_reached(uint32_t now, uint32_t deadline)
{
	return (int32_t)(now - deadline) >= 0;
}

static void lock(hq_can_t *can)
{
	(void)osal_mutex_take(can->lock);
}

static void unlock(hq_can_t *can)
{
	(void)osal_mutex_give(can->lock);
}

/* Switch health and report the change to the callback with no lock held. */
static void set_health(hq_can_t *can, hq_can_health_t next)
{
	hq_can_health_t previous;

	lock(can);
	previous = can->health;
	can->health = next;
	can->info.health = next;
	unlock(can);

	if (previous != next && can->config.on_health != NULL)
		can->config.on_health(can, previous, next,
				      can->config.on_health_user);
}

static bool filter_matches(const hal_can_filter_t *filter,
			   const hal_can_frame_t *frame)
{
	return filter->extended == frame->extended &&
	       (frame->id & filter->mask) == (filter->id & filter->mask);
}

static void dispatch(hq_can_t *can, const hal_can_frame_t *frame)
{
	struct {
		hq_can_rx_cb_t cb;
		void *user;
	} matched[CONFIG_HQ_CAN_MAX_CONSUMERS];
	size_t count = 0;
	size_t i;

	/* Snapshot under the lock, call outside it: a callback may subscribe,
	 * unsubscribe or send without deadlocking. */
	lock(can);
	can->info.rx_frames++;
	for (i = 0; i < HQ_CAN_MAX_CONSUMERS; i++) {
		if (can->consumers[i].used &&
		    filter_matches(&can->consumers[i].filter, frame)) {
			matched[count].cb = can->consumers[i].cb;
			matched[count].user = can->consumers[i].user;
			count++;
		}
	}
	if (count == 0)
		can->info.rx_unmatched++;
	unlock(can);

	for (i = 0; i < count; i++)
		matched[i].cb(can, frame, matched[i].user);
}

static uint32_t backoff_for(const hq_can_t *can, uint32_t streak)
{
	return can->config.recovery_backoff_ms * (streak + 1u);
}

static void supervise(hq_can_t *can, uint32_t now)
{
	hal_can_status_t status;
	hq_can_health_t health;
	hq_can_health_t next;
	bool attempt = false;

	if (hal_can_get_status(can->config.controller, &status) != HAL_OK)
		return;

	lock(can);
	can->info.hal = status;
	health = can->health;
	next = health;

	if (status.state != HAL_CAN_STATE_BUS_OFF) {
		if (status.state == HAL_CAN_STATE_ERROR_ACTIVE) {
			if (!can->active_seen) {
				can->active_seen = true;
				can->active_since_ms = now;
			}
			if (can->info.recovery_streak != 0u &&
			    now - can->active_since_ms >=
				    can->config.recovery_stable_ms)
				can->info.recovery_streak = 0u;
			next = HQ_CAN_HEALTH_OK;
		} else {
			can->active_seen = false;
			next = HQ_CAN_HEALTH_DEGRADED;
		}
	} else {
		can->active_seen = false;
		if (health != HQ_CAN_HEALTH_RECOVERING &&
		    health != HQ_CAN_HEALTH_FAILED) {
			/* A new bus-off event. Without a retry budget there is
			 * nothing to wait for: report it as failed at once. */
			can->info.bus_off_events++;
			can->next_recovery_ms =
				now + backoff_for(can,
						  can->info.recovery_streak);
			next = can->config.recovery_max_retries == 0u ?
				       HQ_CAN_HEALTH_FAILED :
				       HQ_CAN_HEALTH_RECOVERING;
		}
		if (next == HQ_CAN_HEALTH_RECOVERING &&
		    time_reached(now, can->next_recovery_ms)) {
			if (can->info.recovery_streak <
			    can->config.recovery_max_retries) {
				can->info.recovery_streak++;
				can->info.recovery_attempts++;
				can->next_recovery_ms =
					now + backoff_for(
						      can,
						      can->info.recovery_streak);
				attempt = true;
			} else {
				next = HQ_CAN_HEALTH_FAILED;
			}
		}
	}
	unlock(can);

	if (attempt)
		(void)hal_can_recover(can->config.controller);
	if (next != health)
		set_health(can, next);
}

static void rx_task(void *arg)
{
	hq_can_t *can = arg;
	hal_can_frame_t frame;
	uint32_t poll = can->config.rx_poll_ms;
	uint32_t last_supervise = osal_task_get_time_ms();

	while (!atomic_load(&can->stop_requested)) {
		hal_status_t st = hal_can_receive(can->config.controller,
						  &frame, poll);
		uint32_t now;

		if (st == HAL_OK)
			dispatch(can, &frame);
		else if (st != HAL_ERR_TIMEOUT)
			(void)osal_task_delay_ms(poll);

		now = osal_task_get_time_ms();
		if (now - last_supervise >= poll) {
			supervise(can, now);
			last_supervise = now;
		}
	}

	(void)osal_bin_sem_give(can->exited);
#ifdef ESP_PLATFORM
	/* A FreeRTOS task must not return: wait for hq_can_stop() to delete it. */
	for (;;)
		(void)osal_task_delay_ms(1000u);
#endif
	/* POSIX: return; osal_task_delete() then only joins the finished thread
	 * (cancelling a sleeping thread would unwind it through the sanitizers'
	 * fake stacks for no benefit). */
}

void hq_can_config_default(hq_can_config_t *config,
			   hal_can_controller_t controller)
{
	if (config == NULL)
		return;
	memset(config, 0, sizeof(*config));
	config->controller = controller;
	config->hal.bitrate = 500000u;
	config->hal.mode = HAL_CAN_MODE_NORMAL;
	config->recovery_max_retries = (uint8_t)CAN_DEFAULT_RETRIES;
	config->recovery_backoff_ms = CAN_DEFAULT_BACKOFF_MS;
	config->recovery_stable_ms = CAN_DEFAULT_STABLE_MS;
	config->rx_poll_ms = CAN_DEFAULT_POLL_MS;
}

hq_can_result_t hq_can_init(hq_can_t *can, const hq_can_config_t *config)
{
	if (can == NULL || config == NULL ||
	    config->controller >= HAL_CAN_MAX_CONTROLLERS ||
	    config->hal.bitrate == 0u || config->rx_poll_ms == 0u)
		return HQ_CAN_ERR_INVALID_ARGUMENT;
	if (can->state != CAN_UNUSED)
		return HQ_CAN_ERR_STATE;

	memset(can, 0, sizeof(*can));
	can->config = *config;

	if (osal_mutex_create(&can->lock, "can_lock") != OSAL_SUCCESS)
		goto fail;
	if (osal_mutex_create(&can->tx_lock, "can_tx") != OSAL_SUCCESS)
		goto fail_lock;
	if (osal_bin_sem_create(&can->exited, "can_exit", 0u) != OSAL_SUCCESS)
		goto fail_tx;

	can->health = HQ_CAN_HEALTH_STOPPED;
	atomic_store(&can->state, CAN_READY);
	return HQ_CAN_OK;

fail_tx:
	(void)osal_mutex_delete(can->tx_lock);
fail_lock:
	(void)osal_mutex_delete(can->lock);
fail:
	memset(can, 0, sizeof(*can));
	return HQ_CAN_ERR_NO_RESOURCE;
}

hq_can_result_t hq_can_start(hq_can_t *can)
{
	hq_can_t *expected = NULL;
	hal_status_t hs;

	if (can == NULL)
		return HQ_CAN_ERR_INVALID_ARGUMENT;
	if (can->state != CAN_READY)
		return HQ_CAN_ERR_STATE;

	if (!atomic_compare_exchange_strong(&s_owner[can->config.controller],
					    &expected, can))
		return HQ_CAN_ERR_STATE;

	hs = hal_can_init(can->config.controller, &can->config.hal);
	if (hs != HAL_OK) {
		atomic_store(&s_owner[can->config.controller], NULL);
		return hs == HAL_ERR_ALREADY_INITIALIZED ? HQ_CAN_ERR_STATE :
							   HQ_CAN_ERR_HAL;
	}

	/* Fresh counters and an empty give-up state for every run. */
	lock(can);
	memset(&can->info, 0, sizeof(can->info));
	atomic_store(&can->stop_requested, false);
	can->active_seen = false;
	can->next_recovery_ms = 0u;
	unlock(can);
	while (osal_bin_sem_timed_wait(can->exited, 0u) == OSAL_SUCCESS)
		;

	/* Running and healthy before the receive task exists: its first
	 * supervision then starts from OK (a bus-off it sees is not overwritten
	 * afterwards), and a consumer callback may send from the first frame. */
	atomic_store(&can->state, CAN_RUNNING);
	set_health(can, HQ_CAN_HEALTH_OK);

	if (osal_task_create(&can->task, "hq_can_rx", rx_task, can, NULL,
			     CONFIG_HQ_CAN_RX_TASK_STACK_SIZE,
			     CONFIG_HQ_CAN_RX_TASK_PRIORITY,
			     NULL) != OSAL_SUCCESS) {
		atomic_store(&can->state, CAN_READY);
		(void)hal_can_deinit(can->config.controller);
		atomic_store(&s_owner[can->config.controller], NULL);
		set_health(can, HQ_CAN_HEALTH_STOPPED);
		return HQ_CAN_ERR_NO_RESOURCE;
	}
	return HQ_CAN_OK;
}

hq_can_result_t hq_can_stop(hq_can_t *can)
{
	if (can == NULL)
		return HQ_CAN_ERR_INVALID_ARGUMENT;
	if (can->state != CAN_RUNNING)
		return HQ_CAN_ERR_STATE;

	atomic_store(&can->stop_requested, true);
	(void)osal_bin_sem_take(can->exited);
	(void)osal_task_delete(can->task);
	(void)hal_can_deinit(can->config.controller);
	atomic_store(&s_owner[can->config.controller], NULL);

	atomic_store(&can->state, CAN_READY);
	set_health(can, HQ_CAN_HEALTH_STOPPED);
	return HQ_CAN_OK;
}

hq_can_result_t hq_can_deinit(hq_can_t *can)
{
	if (can == NULL)
		return HQ_CAN_ERR_INVALID_ARGUMENT;
	if (can->state == CAN_UNUSED)
		return HQ_CAN_ERR_STATE;
	if (can->state == CAN_RUNNING)
		(void)hq_can_stop(can);

	(void)osal_bin_sem_delete(can->exited);
	(void)osal_mutex_delete(can->tx_lock);
	(void)osal_mutex_delete(can->lock);
	memset(can, 0, sizeof(*can));
	return HQ_CAN_OK;
}

static bool filter_valid(const hal_can_filter_t *filter)
{
	uint32_t max = filter->extended ? HAL_CAN_EXT_ID_MAX :
					  HAL_CAN_STD_ID_MAX;

	return filter->id <= max && filter->mask <= max;
}

hq_can_result_t hq_can_subscribe(hq_can_t *can, const hal_can_filter_t *filter,
				 hq_can_rx_cb_t cb, void *user,
				 hq_can_consumer_t *consumer)
{
	size_t i;

	if (can == NULL || filter == NULL || cb == NULL || !filter_valid(filter))
		return HQ_CAN_ERR_INVALID_ARGUMENT;
	if (can->state == CAN_UNUSED)
		return HQ_CAN_ERR_STATE;

	lock(can);
	for (i = 0; i < HQ_CAN_MAX_CONSUMERS; i++) {
		if (!can->consumers[i].used) {
			can->consumers[i].used = true;
			can->consumers[i].filter = *filter;
			can->consumers[i].cb = cb;
			can->consumers[i].user = user;
			unlock(can);
			if (consumer != NULL)
				*consumer = (hq_can_consumer_t)i;
			return HQ_CAN_OK;
		}
	}
	unlock(can);
	return HQ_CAN_ERR_NO_RESOURCE;
}

hq_can_result_t hq_can_unsubscribe(hq_can_t *can, hq_can_consumer_t consumer)
{
	hq_can_result_t result = HQ_CAN_ERR_INVALID_ARGUMENT;

	if (can == NULL)
		return HQ_CAN_ERR_INVALID_ARGUMENT;
	if (can->state == CAN_UNUSED)
		return HQ_CAN_ERR_STATE;
	if (consumer < 0 || (size_t)consumer >= HQ_CAN_MAX_CONSUMERS)
		return HQ_CAN_ERR_INVALID_ARGUMENT;

	lock(can);
	if (can->consumers[consumer].used) {
		memset(&can->consumers[consumer], 0,
		       sizeof(can->consumers[consumer]));
		result = HQ_CAN_OK;
	}
	unlock(can);
	return result;
}

static hq_can_result_t map_send_error(hq_can_t *can, hal_status_t hs)
{
	hal_can_status_t status;

	switch (hs) {
	case HAL_ERR_QUEUE_FULL:
		return HQ_CAN_ERR_QUEUE_FULL;
	case HAL_ERR_INVALID_ARGUMENT:
		return HQ_CAN_ERR_INVALID_ARGUMENT;
	case HAL_ERR_NOT_INITIALIZED:
		return HQ_CAN_ERR_STATE;
	case HAL_ERR_PERMISSION:
		if (hal_can_get_status(can->config.controller, &status) ==
			    HAL_OK &&
		    status.state == HAL_CAN_STATE_BUS_OFF)
			return HQ_CAN_ERR_BUS_OFF;
		return HQ_CAN_ERR_REFUSED;
	default:
		return HQ_CAN_ERR_HAL;
	}
}

hq_can_result_t hq_can_send(hq_can_t *can, const hal_can_frame_t *frame,
			    uint32_t timeout_ms)
{
	hal_status_t hs;
	hq_can_result_t result;
	uint32_t start;

	if (can == NULL || frame == NULL)
		return HQ_CAN_ERR_INVALID_ARGUMENT;
	if (can->state != CAN_RUNNING)
		return HQ_CAN_ERR_STATE;

	start = osal_task_get_time_ms();
	(void)osal_mutex_take(can->tx_lock);
	for (;;) {
		hs = hal_can_send(can->config.controller, frame);
		if (hs != HAL_ERR_QUEUE_FULL || timeout_ms == 0u ||
		    osal_task_get_time_ms() - start >= timeout_ms)
			break;
		(void)osal_task_delay_ms(1u);
	}
	(void)osal_mutex_give(can->tx_lock);

	result = hs == HAL_OK ? HQ_CAN_OK : map_send_error(can, hs);

	lock(can);
	if (result == HQ_CAN_OK)
		can->info.tx_frames++;
	else if (result == HQ_CAN_ERR_QUEUE_FULL)
		can->info.tx_queue_full++;
	else
		can->info.tx_errors++;
	unlock(can);
	return result;
}

hq_can_result_t hq_can_recover(hq_can_t *can)
{
	hal_can_status_t status;
	hq_can_health_t health;
	hal_status_t hs;
	uint32_t now;

	if (can == NULL)
		return HQ_CAN_ERR_INVALID_ARGUMENT;
	if (can->state != CAN_RUNNING)
		return HQ_CAN_ERR_STATE;
	if (hal_can_get_status(can->config.controller, &status) != HAL_OK)
		return HQ_CAN_ERR_HAL;
	if (status.state != HAL_CAN_STATE_BUS_OFF)
		return HQ_CAN_OK;

	now = osal_task_get_time_ms();
	lock(can);
	health = can->health;
	can->info.recovery_streak = 1u;
	can->info.recovery_attempts++;
	can->next_recovery_ms = now + backoff_for(can, 1u);
	unlock(can);

	if (health != HQ_CAN_HEALTH_RECOVERING)
		set_health(can, HQ_CAN_HEALTH_RECOVERING);

	hs = hal_can_recover(can->config.controller);
	return hs == HAL_OK ? HQ_CAN_OK : HQ_CAN_ERR_HAL;
}

hq_can_result_t hq_can_get_info(hq_can_t *can, hq_can_info_t *info)
{
	hal_can_status_t status;
	bool fresh = false;

	if (can == NULL || info == NULL)
		return HQ_CAN_ERR_INVALID_ARGUMENT;
	if (can->state == CAN_UNUSED)
		return HQ_CAN_ERR_STATE;

	if (can->state == CAN_RUNNING &&
	    hal_can_get_status(can->config.controller, &status) == HAL_OK)
		fresh = true;

	lock(can);
	if (fresh)
		can->info.hal = status;
	*info = can->info;
	info->health = can->health;
	unlock(can);
	return HQ_CAN_OK;
}

hq_can_t *hq_can_find(hal_can_controller_t controller)
{
	if (controller >= HAL_CAN_MAX_CONTROLLERS)
		return NULL;
	return atomic_load(&s_owner[controller]);
}

const char *hq_can_health_name(hq_can_health_t health)
{
	switch (health) {
	case HQ_CAN_HEALTH_STOPPED:
		return "stopped";
	case HQ_CAN_HEALTH_OK:
		return "ok";
	case HQ_CAN_HEALTH_DEGRADED:
		return "degraded";
	case HQ_CAN_HEALTH_RECOVERING:
		return "recovering";
	case HQ_CAN_HEALTH_FAILED:
		return "failed";
	}
	return "unknown";
}
