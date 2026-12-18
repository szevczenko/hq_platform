/**
 * @file hal_can_loopback.c
 * @brief In-process virtual CAN bus (POSIX HAL backend)
 *
 * Needs no kernel support and no hardware, so unit tests of everything above
 * the HAL run anywhere. Controllers bound to the same bus name ("loop" or
 * "loop:<name>") behave like nodes on one physical bus:
 *
 *   - a frame sent by a node in NORMAL mode is delivered to every other
 *     node of that bus whose acceptance filters match; the sender does not
 *     receive it;
 *   - a node in LOOPBACK mode receives its own frames only (the bus is not
 *     driven);
 *   - a LISTEN_ONLY node never sends (enforced by the dispatcher).
 *
 * Each node has a bounded receive ring (overflow drops the newest frame and
 * counts it) and a bounded transmit queue that is normally empty because
 * delivery is immediate; hal_posix_can_loopback_set_tx_blocked() holds frames
 * there to exercise the queue-full contract. One global mutex and condition
 * variable guard all nodes: the simulation favours obvious correctness over
 * concurrency.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hal_can.h"
#include "hal_can_posix_internal.h"
#include "hal_posix_can.h"

typedef struct ring {
	hal_can_frame_t *frames;
	uint32_t cap;
	uint32_t head;
	uint32_t count;
} ring_t;

typedef struct node {
	bool open;
	bool closed; /* set by wake(): receivers must return */
	char bus[HAL_POSIX_CAN_IFACE_MAX];
	hal_can_mode_t mode;
	hal_can_filter_t filters[HAL_CAN_MAX_FILTERS];
	size_t filter_count;
	ring_t rx;
	ring_t tx;
	bool tx_blocked;
	bool recover_fails; /* test hook: recover() leaves bus-off in place */
	hal_can_status_t status;
} node_t;

static node_t s_nodes[HAL_CAN_MAX_CONTROLLERS];
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cond;
static pthread_once_t s_once = PTHREAD_ONCE_INIT;

static void init_cond(void)
{
	pthread_condattr_t attr;

	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&s_cond, &attr);
	pthread_condattr_destroy(&attr);
}

static bool ring_push(ring_t *ring, const hal_can_frame_t *frame)
{
	if (ring->count == ring->cap)
		return false;
	ring->frames[(ring->head + ring->count) % ring->cap] = *frame;
	ring->count++;
	return true;
}

static bool ring_pop(ring_t *ring, hal_can_frame_t *frame)
{
	if (ring->count == 0u)
		return false;
	*frame = ring->frames[ring->head];
	ring->head = (ring->head + 1u) % ring->cap;
	ring->count--;
	return true;
}

static void deliver_rx(node_t *node, const hal_can_frame_t *frame)
{
	if (!hal_can_filters_accept(node->filters, node->filter_count, frame))
		return;
	if (!ring_push(&node->rx, frame))
		node->status.rx_overflow_count++;
}

/* Put one frame "on the bus". Caller holds s_lock. */
static void transmit(node_t *sender, const hal_can_frame_t *frame)
{
	size_t i;

	if (sender->mode == HAL_CAN_MODE_LOOPBACK) {
		deliver_rx(sender, frame);
		return;
	}
	for (i = 0; i < HAL_CAN_MAX_CONTROLLERS; ++i) {
		node_t *peer = &s_nodes[i];

		if (peer == sender || !peer->open || peer->closed)
			continue;
		if (strcmp(peer->bus, sender->bus) != 0)
			continue;
		deliver_rx(peer, frame);
	}
}

static void flush_tx(node_t *node)
{
	hal_can_frame_t frame;

	while (!node->tx_blocked && ring_pop(&node->tx, &frame))
		transmit(node, &frame);
	node->status.tx_pending = node->tx.count;
}

static hal_status_t lb_open(void **ctx, hal_can_controller_t controller,
			    const char *iface, const hal_can_config_t *config)
{
	node_t *node = &s_nodes[controller];
	const uint32_t rx_cap = config->rx_queue_len ? config->rx_queue_len :
						       HAL_CAN_DEFAULT_RX_QUEUE;
	const uint32_t tx_cap = config->tx_queue_len ? config->tx_queue_len :
						       HAL_CAN_DEFAULT_TX_QUEUE;
	hal_can_frame_t *rx;
	hal_can_frame_t *tx;

	pthread_once(&s_once, init_cond);

	rx = calloc(rx_cap, sizeof(*rx));
	tx = calloc(tx_cap, sizeof(*tx));
	if (rx == NULL || tx == NULL) {
		free(rx);
		free(tx);
		return HAL_ERR_NO_RESOURCE;
	}

	pthread_mutex_lock(&s_lock);
	memset(node, 0, sizeof(*node));
	node->open = true;
	(void)strncpy(node->bus, iface, sizeof(node->bus) - 1u);
	node->mode = config->mode;
	node->rx.frames = rx;
	node->rx.cap = rx_cap;
	node->tx.frames = tx;
	node->tx.cap = tx_cap;
	node->status.state = HAL_CAN_STATE_ERROR_ACTIVE;
	pthread_mutex_unlock(&s_lock);

	*ctx = node;
	return HAL_OK;
}

static void lb_wake(void *ctx)
{
	node_t *node = ctx;

	pthread_mutex_lock(&s_lock);
	node->closed = true;
	pthread_cond_broadcast(&s_cond);
	pthread_mutex_unlock(&s_lock);
}

static void lb_close(void *ctx)
{
	node_t *node = ctx;

	pthread_mutex_lock(&s_lock);
	free(node->rx.frames);
	free(node->tx.frames);
	memset(node, 0, sizeof(*node));
	pthread_mutex_unlock(&s_lock);
}

static hal_status_t lb_send(void *ctx, const hal_can_frame_t *frame)
{
	node_t *node = ctx;
	hal_status_t status = HAL_OK;

	pthread_mutex_lock(&s_lock);
	if (node->status.state == HAL_CAN_STATE_BUS_OFF) {
		status = HAL_ERR_PERMISSION;
	} else if (!ring_push(&node->tx, frame)) {
		status = HAL_ERR_QUEUE_FULL;
	} else {
		flush_tx(node);
		pthread_cond_broadcast(&s_cond);
	}
	node->status.tx_pending = node->tx.count;
	pthread_mutex_unlock(&s_lock);
	return status;
}

static hal_status_t lb_receive(void *ctx, hal_can_frame_t *frame,
			       uint32_t timeout_ms)
{
	node_t *node = ctx;
	struct timespec deadline;
	hal_status_t status = HAL_OK;

	if (timeout_ms != 0u && timeout_ms != UINT32_MAX) {
		clock_gettime(CLOCK_MONOTONIC, &deadline);
		deadline.tv_sec += (time_t)(timeout_ms / 1000u);
		deadline.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec++;
			deadline.tv_nsec -= 1000000000L;
		}
	}

	pthread_mutex_lock(&s_lock);
	for (;;) {
		if (node->closed) {
			status = HAL_ERR_NOT_INITIALIZED;
			break;
		}
		if (ring_pop(&node->rx, frame))
			break;
		if (timeout_ms == 0u) {
			status = HAL_ERR_TIMEOUT;
			break;
		}
		if (timeout_ms == UINT32_MAX) {
			pthread_cond_wait(&s_cond, &s_lock);
		} else if (pthread_cond_timedwait(&s_cond, &s_lock,
						  &deadline) == ETIMEDOUT) {
			/* One last look: a frame may have raced the timeout. */
			status = ring_pop(&node->rx, frame) ? HAL_OK :
							      HAL_ERR_TIMEOUT;
			break;
		}
	}
	pthread_mutex_unlock(&s_lock);
	return status;
}

static hal_status_t lb_set_filters(void *ctx, const hal_can_filter_t *filters,
				   size_t count)
{
	node_t *node = ctx;

	pthread_mutex_lock(&s_lock);
	if (count != 0u)
		memcpy(node->filters, filters, count * sizeof(*filters));
	node->filter_count = count;
	pthread_mutex_unlock(&s_lock);
	return HAL_OK;
}

static hal_status_t lb_get_status(void *ctx, hal_can_status_t *status)
{
	node_t *node = ctx;

	pthread_mutex_lock(&s_lock);
	*status = node->status;
	status->tx_pending = node->tx.count;
	pthread_mutex_unlock(&s_lock);
	return HAL_OK;
}

static hal_status_t lb_recover(void *ctx)
{
	node_t *node = ctx;

	pthread_mutex_lock(&s_lock);
	if (node->status.state == HAL_CAN_STATE_BUS_OFF && !node->recover_fails) {
		node->status.state = HAL_CAN_STATE_ERROR_ACTIVE;
		node->status.tx_error_counter = 0u;
		node->status.rx_error_counter = 0u;
	}
	pthread_mutex_unlock(&s_lock);
	return HAL_OK;
}

const hal_can_backend_ops_t hal_can_loopback_ops = {
	.open = lb_open,
	.close = lb_close,
	.wake = lb_wake,
	.send = lb_send,
	.receive = lb_receive,
	.set_filters = lb_set_filters,
	.get_status = lb_get_status,
	.recover = lb_recover,
};

hal_status_t hal_posix_can_loopback_set_tx_blocked(
	hal_can_controller_t controller, bool blocked)
{
	node_t *node;
	hal_status_t status = HAL_OK;

	if (controller >= HAL_CAN_MAX_CONTROLLERS)
		return HAL_ERR_OUT_OF_RANGE;
	node = &s_nodes[controller];

	pthread_mutex_lock(&s_lock);
	if (!node->open) {
		status = HAL_ERR_NOT_INITIALIZED;
	} else {
		node->tx_blocked = blocked;
		flush_tx(node);
		pthread_cond_broadcast(&s_cond);
	}
	pthread_mutex_unlock(&s_lock);
	return status;
}

hal_status_t hal_posix_can_loopback_set_bus_state(
	hal_can_controller_t controller, hal_can_state_t state,
	uint32_t tx_error_counter, uint32_t rx_error_counter)
{
	node_t *node;
	hal_status_t status = HAL_OK;

	if (controller >= HAL_CAN_MAX_CONTROLLERS)
		return HAL_ERR_OUT_OF_RANGE;
	if (state != HAL_CAN_STATE_ERROR_ACTIVE &&
	    state != HAL_CAN_STATE_ERROR_PASSIVE &&
	    state != HAL_CAN_STATE_BUS_OFF)
		return HAL_ERR_INVALID_ARGUMENT;
	node = &s_nodes[controller];

	pthread_mutex_lock(&s_lock);
	if (!node->open) {
		status = HAL_ERR_NOT_INITIALIZED;
	} else {
		node->status.state = state;
		node->status.tx_error_counter = tx_error_counter;
		node->status.rx_error_counter = rx_error_counter;
	}
	pthread_mutex_unlock(&s_lock);
	return status;
}

hal_status_t hal_posix_can_loopback_set_recover_fails(
	hal_can_controller_t controller, bool fails)
{
	node_t *node;
	hal_status_t status = HAL_OK;

	if (controller >= HAL_CAN_MAX_CONTROLLERS)
		return HAL_ERR_OUT_OF_RANGE;
	node = &s_nodes[controller];

	pthread_mutex_lock(&s_lock);
	if (!node->open)
		status = HAL_ERR_NOT_INITIALIZED;
	else
		node->recover_fails = fails;
	pthread_mutex_unlock(&s_lock);
	return status;
}
