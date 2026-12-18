/**
 * @file hal_can_twai.c
 * @brief CAN HAL backend on the on-chip TWAI controller (esp_driver_twai)
 *
 * Uses the node API of ESP-IDF 5.5 (twai_new_node_onchip). The driver is
 * callback based, the HAL is polled, so the backend bridges the two:
 *
 *   - on_rx_done runs in the ISR, reads one frame with
 *     twai_node_receive_from_isr() and puts it into an OSAL queue;
 *     hal_can_receive() waits on that queue. A full queue drops the frame and
 *     counts it in rx_overflow_count.
 *   - twai_node_transmit() queues a POINTER to the frame, so the frame must
 *     stay valid until on_tx_done. The backend therefore keeps a pool of
 *     frame slots (tx_queue_len + 1) and returns the slot in on_tx_done. A
 *     full pool or a full driver queue is HAL_ERR_QUEUE_FULL.
 *   - on_state_change keeps the bus state; counters come from
 *     twai_node_get_info().
 *   - Acceptance filters are applied in software on the receive side (the
 *     hardware filter of the classic ESP32 is a single mask, which cannot
 *     express up to HAL_CAN_MAX_FILTERS independent filters).
 *   - A failed frame is retried by the controller up to TWAI_TX_RETRIES
 *     times, then dropped and counted in tx_failed_count, so a bus without a
 *     partner never wedges the transmit queue.
 *
 * Pins come from CONFIG_HQ_HAL_CAN_TWAI_TX_GPIO / _RX_GPIO.
 */

#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_err.h"
#include "esp_twai.h"
#include "esp_twai_onchip.h"
#include "hal_can_esp_internal.h"
#include "hq_config.h"
#include "osal_mutex.h"
#include "osal_queue.h"
#include "osal_task.h"

/* The driver callbacks below call the OSAL queue, which lives in flash. They
 * are safe while the cache is enabled (the ESP-IDF default), not with
 * CONFIG_TWAI_ISR_CACHE_SAFE, where the ISR may run during a flash write. */
#if defined(CONFIG_TWAI_ISR_CACHE_SAFE) && CONFIG_TWAI_ISR_CACHE_SAFE
#error "hal_can_twai: CONFIG_TWAI_ISR_CACHE_SAFE is not supported (callbacks use flash-resident OSAL code)"
#endif

#ifndef CONFIG_HQ_HAL_CAN_TWAI_TX_GPIO
#define CONFIG_HQ_HAL_CAN_TWAI_TX_GPIO 17
#endif
#ifndef CONFIG_HQ_HAL_CAN_TWAI_RX_GPIO
#define CONFIG_HQ_HAL_CAN_TWAI_RX_GPIO 18
#endif

#define TWAI_DEFAULT_TX_QUEUE 16u
#define TWAI_DEFAULT_RX_QUEUE 32u
#define TWAI_TX_RETRIES 3
/* Marker frame (flags value no real frame has) that wakes blocked receivers. */
#define WAKE_MARK 0xFFu

typedef struct tx_slot {
	twai_frame_t frame; /* must stay first: on_tx_done gets its address */
	uint8_t data[HAL_CAN_MAX_DATA_LEN];
	atomic_bool used;
} tx_slot_t;

typedef struct twai_ctx {
	twai_node_handle_t node;
	osal_queue_id_t rx_queue;
	osal_mutex_id_t filter_lock;
	hal_can_filter_t filters[HAL_CAN_MAX_FILTERS];
	size_t filter_count;
	tx_slot_t *tx_pool;
	uint32_t tx_slots;
	atomic_uint rx_overflow;
	atomic_uint tx_failed;
	atomic_int state; /* hal_can_state_t */
	atomic_bool closed;
} twai_ctx_t;

static twai_ctx_t s_ctx;
static bool s_in_use;

static hal_can_state_t map_state(twai_error_state_t state)
{
	switch (state) {
	case TWAI_ERROR_PASSIVE:
		return HAL_CAN_STATE_ERROR_PASSIVE;
	case TWAI_ERROR_BUS_OFF:
		return HAL_CAN_STATE_BUS_OFF;
	case TWAI_ERROR_ACTIVE:
	case TWAI_ERROR_WARNING:
	default:
		return HAL_CAN_STATE_ERROR_ACTIVE;
	}
}

/* ---- ISR callbacks ----------------------------------------------------- */

static bool IRAM_ATTR on_rx_done(twai_node_handle_t handle,
				 const twai_rx_done_event_data_t *edata,
				 void *user_ctx)
{
	twai_ctx_t *ctx = user_ctx;
	uint8_t buffer[HAL_CAN_MAX_DATA_LEN];
	twai_frame_t raw;
	hal_can_frame_t frame;
	uint16_t dlc;

	(void)edata;
	/* One frame per callback, as the driver expects: the frame is read from
	 * the driver's receive buffer here. Reading in a loop would return the
	 * same frame again once the buffer is empty. */
	memset(&raw, 0, sizeof(raw));
	raw.buffer = buffer;
	raw.buffer_len = sizeof(buffer);
	if (twai_node_receive_from_isr(handle, &raw) != ESP_OK)
		return false;

	memset(&frame, 0, sizeof(frame));
	dlc = raw.header.dlc;
	frame.id = raw.header.id;
	frame.extended = raw.header.ide != 0u;
	frame.remote = raw.header.rtr != 0u;
	frame.len = (uint8_t)(dlc > HAL_CAN_MAX_DATA_LEN ? HAL_CAN_MAX_DATA_LEN :
							   dlc);
	if (!frame.remote)
		memcpy(frame.data, buffer, frame.len);

	if (osal_queue_send_from_isr(ctx->rx_queue, &frame) != OSAL_SUCCESS)
		atomic_fetch_add(&ctx->rx_overflow, 1u);
	return false;
}

static bool IRAM_ATTR on_tx_done(twai_node_handle_t handle,
				 const twai_tx_done_event_data_t *edata,
				 void *user_ctx)
{
	twai_ctx_t *ctx = user_ctx;
	tx_slot_t *slot = (tx_slot_t *)edata->done_tx_frame;

	(void)handle;
	if (!edata->is_tx_success)
		atomic_fetch_add(&ctx->tx_failed, 1u);
	atomic_store(&slot->used, false);
	return false;
}

static bool IRAM_ATTR on_state_change(twai_node_handle_t handle,
				      const twai_state_change_event_data_t *edata,
				      void *user_ctx)
{
	twai_ctx_t *ctx = user_ctx;

	(void)handle;
	atomic_store(&ctx->state, (int)map_state(edata->new_sta));
	return false;
}

/* ---- backend operations ------------------------------------------------ */

static hal_status_t map_open_error(esp_err_t err)
{
	switch (err) {
	case ESP_ERR_INVALID_ARG:
		return HAL_ERR_INVALID_ARGUMENT;
	case ESP_ERR_NO_MEM:
	case ESP_ERR_NOT_FOUND:
		return HAL_ERR_NO_RESOURCE;
	case ESP_ERR_NOT_SUPPORTED:
		return HAL_ERR_NOT_SUPPORTED;
	default:
		return HAL_ERROR;
	}
}

static void release_resources(twai_ctx_t *ctx)
{
	if (ctx->rx_queue != NULL)
		(void)osal_queue_delete(ctx->rx_queue);
	if (ctx->filter_lock != NULL)
		(void)osal_mutex_delete(ctx->filter_lock);
	free(ctx->tx_pool);
	memset(ctx, 0, sizeof(*ctx));
	s_in_use = false;
}

static hal_status_t twai_open(void **out, hal_can_controller_t controller,
			      const char *iface, const hal_can_config_t *config)
{
	twai_ctx_t *ctx = &s_ctx;
	twai_onchip_node_config_t node_config;
	twai_event_callbacks_t callbacks;
	uint32_t tx_len;
	uint32_t rx_len;
	esp_err_t err;

	(void)controller;
	(void)iface;
	if (s_in_use)
		return HAL_ERR_ALREADY_INITIALIZED;
	s_in_use = true;
	memset(ctx, 0, sizeof(*ctx));

	tx_len = config->tx_queue_len != 0u ? config->tx_queue_len :
					      TWAI_DEFAULT_TX_QUEUE;
	rx_len = config->rx_queue_len != 0u ? config->rx_queue_len :
					      TWAI_DEFAULT_RX_QUEUE;

	ctx->tx_slots = tx_len + 1u;
	ctx->tx_pool = calloc(ctx->tx_slots, sizeof(*ctx->tx_pool));
	if (ctx->tx_pool == NULL ||
	    osal_mutex_create(&ctx->filter_lock, "can_filter") != OSAL_SUCCESS ||
	    osal_queue_create(&ctx->rx_queue, "can_rx", rx_len,
			      sizeof(hal_can_frame_t)) != OSAL_SUCCESS) {
		release_resources(ctx);
		return HAL_ERR_NO_RESOURCE;
	}
	atomic_store(&ctx->state, (int)HAL_CAN_STATE_ERROR_ACTIVE);

	memset(&node_config, 0, sizeof(node_config));
	node_config.io_cfg.tx = CONFIG_HQ_HAL_CAN_TWAI_TX_GPIO;
	node_config.io_cfg.rx = CONFIG_HQ_HAL_CAN_TWAI_RX_GPIO;
	node_config.io_cfg.quanta_clk_out = -1;
	node_config.io_cfg.bus_off_indicator = -1;
	node_config.bit_timing.bitrate = config->bitrate;
	node_config.fail_retry_cnt = TWAI_TX_RETRIES;
	node_config.tx_queue_depth = tx_len;
	if (config->mode == HAL_CAN_MODE_LISTEN_ONLY) {
		node_config.flags.enable_listen_only = 1;
	} else if (config->mode == HAL_CAN_MODE_LOOPBACK) {
		/* Own frames come back; self test so no partner has to ACK. */
		node_config.flags.enable_loopback = 1;
		node_config.flags.enable_self_test = 1;
	}

	err = twai_new_node_onchip(&node_config, &ctx->node);
	if (err != ESP_OK) {
		release_resources(ctx);
		return map_open_error(err);
	}

	memset(&callbacks, 0, sizeof(callbacks));
	callbacks.on_rx_done = on_rx_done;
	callbacks.on_tx_done = on_tx_done;
	callbacks.on_state_change = on_state_change;
	err = twai_node_register_event_callbacks(ctx->node, &callbacks, ctx);
	if (err == ESP_OK)
		err = twai_node_enable(ctx->node);
	if (err != ESP_OK) {
		(void)twai_node_delete(ctx->node);
		release_resources(ctx);
		return map_open_error(err);
	}

	*out = ctx;
	return HAL_OK;
}

static void twai_wake(void *context)
{
	twai_ctx_t *ctx = context;
	hal_can_frame_t mark;

	atomic_store(&ctx->closed, true);
	memset(&mark, 0, sizeof(mark));
	mark.flags = WAKE_MARK;
	(void)osal_queue_send(ctx->rx_queue, &mark, 0u);
}

static void twai_close(void *context)
{
	twai_ctx_t *ctx = context;

	(void)twai_node_disable(ctx->node);
	(void)twai_node_delete(ctx->node);
	release_resources(ctx);
}

static hal_status_t twai_send(void *context, const hal_can_frame_t *frame)
{
	twai_ctx_t *ctx = context;
	tx_slot_t *slot = NULL;
	esp_err_t err;
	uint32_t i;

	if (atomic_load(&ctx->state) == (int)HAL_CAN_STATE_BUS_OFF)
		return HAL_ERR_PERMISSION;

	for (i = 0; i < ctx->tx_slots; i++) {
		if (!atomic_exchange(&ctx->tx_pool[i].used, true)) {
			slot = &ctx->tx_pool[i];
			break;
		}
	}
	if (slot == NULL)
		return HAL_ERR_QUEUE_FULL;

	memset(&slot->frame, 0, sizeof(slot->frame));
	memset(slot->data, 0, sizeof(slot->data));
	slot->frame.header.id = frame->id;
	slot->frame.header.dlc = frame->len;
	slot->frame.header.ide = frame->extended ? 1u : 0u;
	slot->frame.header.rtr = frame->remote ? 1u : 0u;
	if (!frame->remote)
		memcpy(slot->data, frame->data, frame->len);
	slot->frame.buffer = slot->data;
	slot->frame.buffer_len = frame->remote ? 0u : frame->len;

	err = twai_node_transmit(ctx->node, &slot->frame, 0);
	if (err == ESP_OK)
		return HAL_OK;

	atomic_store(&slot->used, false);
	switch (err) {
	case ESP_ERR_TIMEOUT:
		return HAL_ERR_QUEUE_FULL;
	case ESP_ERR_INVALID_STATE:
		return HAL_ERR_PERMISSION;
	case ESP_ERR_INVALID_ARG:
		return HAL_ERR_INVALID_ARGUMENT;
	default:
		return HAL_ERROR;
	}
}

static hal_status_t twai_receive(void *context, hal_can_frame_t *frame,
				 uint32_t timeout_ms)
{
	twai_ctx_t *ctx = context;
	const uint32_t start = osal_task_get_time_ms();
	uint32_t remaining = timeout_ms;

	for (;;) {
		hal_can_filter_t filters[HAL_CAN_MAX_FILTERS];
		hal_can_frame_t item;
		size_t count;
		uint32_t elapsed;

		if (atomic_load(&ctx->closed))
			return HAL_ERR_NOT_INITIALIZED;
		if (osal_queue_receive(ctx->rx_queue, &item, remaining) !=
		    OSAL_SUCCESS)
			return atomic_load(&ctx->closed) ?
				       HAL_ERR_NOT_INITIALIZED :
				       HAL_ERR_TIMEOUT;
		if (item.flags == WAKE_MARK) {
			/* Leave the mark for the next blocked receiver. */
			(void)osal_queue_send(ctx->rx_queue, &item, 0u);
			return HAL_ERR_NOT_INITIALIZED;
		}

		(void)osal_mutex_take(ctx->filter_lock);
		count = ctx->filter_count;
		memcpy(filters, ctx->filters, sizeof(filters));
		(void)osal_mutex_give(ctx->filter_lock);

		if (hal_can_filters_accept(filters, count, &item)) {
			*frame = item;
			return HAL_OK;
		}

		if (timeout_ms != UINT32_MAX) {
			elapsed = osal_task_get_time_ms() - start;
			if (elapsed >= timeout_ms)
				return HAL_ERR_TIMEOUT;
			remaining = timeout_ms - elapsed;
		}
	}
}

static hal_status_t twai_set_filters(void *context,
				     const hal_can_filter_t *filters,
				     size_t count)
{
	twai_ctx_t *ctx = context;

	(void)osal_mutex_take(ctx->filter_lock);
	if (count != 0u)
		memcpy(ctx->filters, filters, count * sizeof(*filters));
	ctx->filter_count = count;
	(void)osal_mutex_give(ctx->filter_lock);
	return HAL_OK;
}

static hal_status_t twai_get_status(void *context, hal_can_status_t *status)
{
	twai_ctx_t *ctx = context;
	twai_node_status_t node_status;
	uint32_t pending = 0;
	uint32_t i;

	memset(status, 0, sizeof(*status));
	if (twai_node_get_info(ctx->node, &node_status, NULL) != ESP_OK)
		return HAL_ERROR;

	for (i = 0; i < ctx->tx_slots; i++) {
		if (atomic_load(&ctx->tx_pool[i].used))
			pending++;
	}
	status->state = map_state(node_status.state);
	status->tx_error_counter = node_status.tx_error_count;
	status->rx_error_counter = node_status.rx_error_count;
	status->tx_pending = pending;
	status->rx_overflow_count = atomic_load(&ctx->rx_overflow);
	status->tx_failed_count = atomic_load(&ctx->tx_failed);
	return HAL_OK;
}

static hal_status_t twai_recover(void *context)
{
	twai_ctx_t *ctx = context;
	twai_node_status_t node_status;
	esp_err_t err;

	if (twai_node_get_info(ctx->node, &node_status, NULL) != ESP_OK)
		return HAL_ERROR;
	if (node_status.state != TWAI_ERROR_BUS_OFF)
		return HAL_OK;

	err = twai_node_recover(ctx->node);
	if (err == ESP_OK || err == ESP_ERR_INVALID_STATE)
		return HAL_OK;
	return err == ESP_ERR_NOT_SUPPORTED ? HAL_ERR_NOT_SUPPORTED : HAL_ERROR;
}

const hal_can_backend_ops_t hal_can_twai_ops = {
	.open = twai_open,
	.close = twai_close,
	.wake = twai_wake,
	.send = twai_send,
	.receive = twai_receive,
	.set_filters = twai_set_filters,
	.get_status = twai_get_status,
	.recover = twai_recover,
};
