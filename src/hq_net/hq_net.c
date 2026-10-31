/*
 * hq_net: the IP connectivity service.
 *
 * The service owns the lifecycle, callback delivery and the late-event filter;
 * the link itself is provided by a backend selected through Kconfig. This file
 * never includes a backend-specific header.
 */

#include "hq_net.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "hq_config.h"
#include "hq_net_backend.h"
#include "osal_log.h"
#include "osal_mutex.h"
#include "osal_task.h"

typedef struct hq_net_context {
	_Atomic(osal_mutex_id_t) lock;
	hq_net_callbacks_t callbacks;
	const hq_net_backend_ops_t *backend;
	atomic_bool started;
	bool start_inflight;
	uint32_t active_token;
	uint32_t generation;
	uint32_t stop_count;
} hq_net_context_t;

static hq_net_context_t s_ctx = {
	.lock = NULL,
	.callbacks = { NULL, NULL, NULL, NULL },
	.backend = NULL,
	.started = false,
	.start_inflight = false,
	.active_token = 0u,
	.generation = 0u,
	.stop_count = 0u,
};

static const hq_net_backend_ops_t *net_backend_ops(hq_net_backend_t backend)
{
	switch (backend) {
#ifdef CONFIG_HQ_NET_WIFI
	case HQ_NET_BACKEND_WIFI:
		return hq_net_wifi_backend_ops();
#endif
#ifdef CONFIG_HQ_NET_ETH
	case HQ_NET_BACKEND_ETH:
		return hq_net_eth_backend_ops();
#endif
	default:
		return NULL;
	}
}

static bool net_ensure_lock(void)
{
	osal_mutex_id_t current =
		atomic_load_explicit(&s_ctx.lock, memory_order_acquire);
	if (current != NULL) {
		return true;
	}

	osal_mutex_id_t created = NULL;
	if (osal_mutex_create(&created, "hq_net") != OSAL_SUCCESS) {
		return false;
	}

	osal_mutex_id_t expected = NULL;
	if (atomic_compare_exchange_strong_explicit(
		    &s_ctx.lock, &expected, created, memory_order_release,
		    memory_order_acquire)) {
		return true;
	}

	(void)osal_mutex_delete(created);
	return true;
}

static bool net_lock(void)
{
	osal_mutex_id_t lock =
		atomic_load_explicit(&s_ctx.lock, memory_order_acquire);
	return lock != NULL && osal_mutex_take(lock) == OSAL_SUCCESS;
}

static void net_unlock(void)
{
	osal_mutex_id_t lock =
		atomic_load_explicit(&s_ctx.lock, memory_order_acquire);
	if (lock != NULL) {
		(void)osal_mutex_give(lock);
	}
}

static void net_disarm_locked(void)
{
	s_ctx.callbacks.on_connected = NULL;
	s_ctx.callbacks.before_disconnected = NULL;
	s_ctx.callbacks.on_disconnected = NULL;
	s_ctx.callbacks.context = NULL;
	atomic_store_explicit(&s_ctx.started, false, memory_order_release);
}

static void net_deliver(uint32_t token, bool connected)
{
	if (!net_lock()) {
		return;
	}

	if (!atomic_load_explicit(&s_ctx.started, memory_order_acquire) ||
	    token != s_ctx.active_token ||
	    s_ctx.callbacks.on_connected == NULL ||
	    s_ctx.callbacks.on_disconnected == NULL) {
		net_unlock();
		osal_log_debug("[net] dropped late event");
		return;
	}

	hq_net_callbacks_t callbacks = s_ctx.callbacks;
	if (connected) {
		osal_log_info("[net] network connected");
	} else {
		osal_log_warning("[net] network disconnected");
	}
	if (connected) {
		callbacks.on_connected(callbacks.context);
	} else {
		if (callbacks.before_disconnected != NULL) {
			callbacks.before_disconnected(callbacks.context);
		}
		callbacks.on_disconnected(callbacks.context);
	}
	net_unlock();
}

static void net_backend_event_cb(bool connected, void *context)
{
	const uint32_t token = (uint32_t)(uintptr_t)context;
	net_deliver(token, connected);
}

static bool net_start_was_stopped(uint32_t stop_count_before)
{
	bool stopped = true;
	if (net_lock()) {
		stopped = s_ctx.stop_count != stop_count_before;
		if (stopped) {
			net_disarm_locked();
		}
		net_unlock();
	}
	return stopped;
}

static void net_finish_start(void)
{
	if (net_lock()) {
		s_ctx.start_inflight = false;
		net_unlock();
	}
}

static void net_rollback(const hq_net_backend_ops_t *backend)
{
	if (net_lock()) {
		net_disarm_locked();
		net_unlock();
	}
	if (backend != NULL && backend->stop != NULL) {
		backend->stop();
	}
	net_finish_start();
}

int hq_net_start(const hq_net_config_t *config,
		 const hq_net_callbacks_t *callbacks)
{
	const hq_net_backend_ops_t *backend;

	if (config == NULL || callbacks == NULL ||
	    callbacks->on_connected == NULL ||
	    callbacks->on_disconnected == NULL) {
		return HQ_NET_ERR_INVALID_ARGUMENT;
	}

	backend = net_backend_ops(config->backend);
	if (backend == NULL || backend->start == NULL) {
		return HQ_NET_ERR_INVALID_ARGUMENT;
	}

	if (!net_ensure_lock() || !net_lock()) {
		return HQ_NET_ERR_START_FAILED;
	}
	if (atomic_load_explicit(&s_ctx.started, memory_order_acquire) ||
	    s_ctx.start_inflight) {
		net_unlock();
		return HQ_NET_ERR_ALREADY_STARTED;
	}

	s_ctx.callbacks = *callbacks;
	s_ctx.backend = backend;
	s_ctx.active_token = ++s_ctx.generation;
	const uint32_t token = s_ctx.active_token;
	const uint32_t stop_count_before = s_ctx.stop_count;
	s_ctx.start_inflight = true;
	atomic_store_explicit(&s_ctx.started, true, memory_order_release);
	net_unlock();

	const int start_status = backend->start(config->backend_config,
						net_backend_event_cb,
						(void *)(uintptr_t)token);
	const bool stopped_during_start =
		net_start_was_stopped(stop_count_before);

	if (start_status != HQ_NET_OK || stopped_during_start) {
		if (start_status != HQ_NET_ERR_INVALID_ARGUMENT) {
			osal_log_error(
				"[net] backend startup failed (status=%d stopped=%d)",
				start_status, (int)stopped_during_start);
		}
		net_rollback(backend);
		return start_status != HQ_NET_OK ? start_status
						 : HQ_NET_ERR_START_FAILED;
	}

	osal_log_info("[net] network started");
	net_finish_start();
	return HQ_NET_OK;
}

void hq_net_stop(void)
{
	const hq_net_backend_ops_t *backend;

	if (!net_ensure_lock() || !net_lock()) {
		return;
	}
	if (!atomic_load_explicit(&s_ctx.started, memory_order_acquire)) {
		net_unlock();
		return;
	}

	++s_ctx.stop_count;
	backend = s_ctx.backend;
	net_disarm_locked();
	net_unlock();

	if (backend != NULL && backend->stop != NULL) {
		backend->stop();
	}
	osal_log_info("[net] network stopped");
}

bool hq_net_is_connected(void)
{
	if (!atomic_load_explicit(&s_ctx.started, memory_order_acquire)) {
		return false;
	}
	const hq_net_backend_ops_t *backend = s_ctx.backend;
	return backend != NULL && backend->is_connected != NULL &&
	       backend->is_connected();
}

bool hq_net_wait_connected(uint32_t timeout_ms)
{
	uint32_t waited_ms = 0u;
	while (!hq_net_is_connected()) {
		if (timeout_ms == 0u) {
			return false;
		}
		if (timeout_ms - waited_ms < HQ_NET_WAIT_POLL_INTERVAL_MS) {
			(void)osal_task_delay_ms(timeout_ms - waited_ms);
			return hq_net_is_connected();
		}
		(void)osal_task_delay_ms(HQ_NET_WAIT_POLL_INTERVAL_MS);
		waited_ms += HQ_NET_WAIT_POLL_INTERVAL_MS;
	}
	return true;
}

int hq_net_reconnect(void)
{
	const hq_net_backend_ops_t *backend;

	if (!atomic_load_explicit(&s_ctx.started, memory_order_acquire) ||
	    hq_net_is_connected()) {
		return HQ_NET_OK;
	}
	backend = s_ctx.backend;
	if (backend == NULL || backend->reconnect == NULL) {
		return HQ_NET_ERR_START_FAILED;
	}
	return backend->reconnect() ? HQ_NET_OK : HQ_NET_ERR_START_FAILED;
}

#ifdef HQ_NET_TEST_OBSERVABILITY
osal_mutex_id_t hq_net_test_get_lock(void)
{
	return atomic_load_explicit(&s_ctx.lock, memory_order_acquire);
}
#endif
