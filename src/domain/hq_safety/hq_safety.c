/**
 * @file hq_safety.c
 * @brief Pure heartbeat-watchdog and manual-mode logic.
 *
 * No I/O, no threads, no network: time and persistence are injected through
 * hq_safety_clock_t and hq_safety_store_t.
 */

#include "hq_safety.h"

#include <string.h>

static uint32_t safety_now(const hq_safety_t *safety)
{
	return safety->clock->now_ms(safety->clock->context);
}

/**
 * Return true when at least @p timeout milliseconds elapsed since @p last.
 *
 * The subtraction is performed in unsigned 32-bit arithmetic on purpose: the
 * result is correct across the counter wrap-around (for example
 * last = 0xFFFFFC00, now = 0x00000200 gives 0x400 = 1024 ms).
 */
static bool safety_elapsed(uint32_t now, uint32_t last, uint32_t timeout)
{
	return (uint32_t)(now - last) >= timeout;
}

static void safety_rearm(hq_safety_t *safety)
{
	safety->last_heartbeat_ms = safety_now(safety);
	safety->timed_out = false;
}

hq_safety_status_t hq_safety_init(hq_safety_t *safety,
				  const hq_safety_config_t *config)
{
	if (safety == NULL) {
		return HQ_SAFETY_ERR_NOT_INITIALIZED;
	}
	if (config == NULL || config->clock == NULL ||
	    config->clock->now_ms == NULL) {
		return HQ_SAFETY_ERR_INVALID_ARGUMENT;
	}

	memset(safety, 0, sizeof(*safety));
	safety->clock = config->clock;
	safety->store = config->store;
	safety->on_timeout = config->on_timeout;
	safety->on_timeout_user_data = config->on_timeout_user_data;
	safety->timeout_ms = config->timeout_ms != 0u ?
				     config->timeout_ms :
				     HQ_SAFETY_DEFAULT_TIMEOUT_MS;
	safety->policy = config->policy;
	safety->last_heartbeat_ms = safety_now(safety);

	if (config->store != NULL && config->store->load_manual != NULL) {
		bool stored_manual = false;

		if (config->store->load_manual(config->store->context,
					       &stored_manual)) {
			safety->manual = stored_manual;
		}
	}

	safety->initialized = true;
	return HQ_SAFETY_OK;
}

void hq_safety_deinit(hq_safety_t *safety)
{
	if (safety != NULL) {
		memset(safety, 0, sizeof(*safety));
	}
}

hq_safety_status_t hq_safety_heartbeat(hq_safety_t *safety)
{
	if (safety == NULL || !safety->initialized) {
		return HQ_SAFETY_ERR_NOT_INITIALIZED;
	}

	safety_rearm(safety);
	return HQ_SAFETY_OK;
}

hq_safety_status_t hq_safety_poll(hq_safety_t *safety)
{
	uint32_t now;

	if (safety == NULL || !safety->initialized) {
		return HQ_SAFETY_ERR_NOT_INITIALIZED;
	}

	if (safety->manual) {
		/* Manual mode never expires; keep the state consistent. */
		safety->timed_out = false;
		return HQ_SAFETY_OK;
	}

	if (safety->timed_out) {
		/* The transition already fired; wait for a heartbeat or reset. */
		return HQ_SAFETY_OK;
	}

	now = safety_now(safety);
	if (safety_elapsed(now, safety->last_heartbeat_ms,
			   safety->timeout_ms)) {
		safety->timed_out = true;
		if (safety->on_timeout != NULL) {
			safety->on_timeout(safety, safety->policy,
					   safety->on_timeout_user_data);
		}
	}

	return HQ_SAFETY_OK;
}

hq_safety_status_t hq_safety_reset(hq_safety_t *safety)
{
	if (safety == NULL || !safety->initialized) {
		return HQ_SAFETY_ERR_NOT_INITIALIZED;
	}

	safety_rearm(safety);
	return HQ_SAFETY_OK;
}

hq_safety_status_t hq_safety_set_manual(hq_safety_t *safety, bool manual)
{
	if (safety == NULL || !safety->initialized) {
		return HQ_SAFETY_ERR_NOT_INITIALIZED;
	}

	if (safety->store != NULL && safety->store->save_manual != NULL) {
		if (!safety->store->save_manual(safety->store->context,
						manual)) {
			return HQ_SAFETY_ERR_STORE;
		}
	}

	safety->manual = manual;
	safety_rearm(safety);
	return HQ_SAFETY_OK;
}

bool hq_safety_is_manual(const hq_safety_t *safety)
{
	return safety != NULL && safety->initialized && safety->manual;
}

bool hq_safety_is_timed_out(const hq_safety_t *safety)
{
	return safety != NULL && safety->initialized && safety->timed_out;
}

hq_safety_state_t hq_safety_get_state(const hq_safety_t *safety)
{
	if (safety != NULL && safety->initialized) {
		if (safety->manual) {
			return HQ_SAFETY_STATE_MANUAL;
		}
		if (safety->timed_out) {
			return HQ_SAFETY_STATE_TIMED_OUT;
		}
	}
	return HQ_SAFETY_STATE_NORMAL;
}

hq_safety_policy_t hq_safety_get_policy(const hq_safety_t *safety)
{
	return safety != NULL ? safety->policy : HQ_SAFETY_POLICY_FAIL_SAFE;
}

uint32_t hq_safety_get_timeout_ms(const hq_safety_t *safety)
{
	if (safety != NULL && safety->timeout_ms != 0u) {
		return safety->timeout_ms;
	}
	return HQ_SAFETY_DEFAULT_TIMEOUT_MS;
}
