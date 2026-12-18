/**
 * @file hq_liveness.c
 * @brief Pure heartbeat-watchdog and manual-mode logic.
 *
 * No I/O, no threads, no network: time and persistence are injected through
 * hq_liveness_clock_t and hq_liveness_store_t.
 */

#include "hq_liveness.h"

#include <string.h>

static uint32_t liveness_now(const hq_liveness_t *liveness)
{
	return liveness->clock->now_ms(liveness->clock->context);
}

/**
 * Return true when at least @p timeout milliseconds elapsed since @p last.
 *
 * The subtraction is performed in unsigned 32-bit arithmetic on purpose: the
 * result is correct across the counter wrap-around (for example
 * last = 0xFFFFFC00, now = 0x00000200 gives 0x400 = 1024 ms).
 */
static bool liveness_elapsed(uint32_t now, uint32_t last, uint32_t timeout)
{
	return (uint32_t)(now - last) >= timeout;
}

static void liveness_rearm(hq_liveness_t *liveness)
{
	liveness->last_heartbeat_ms = liveness_now(liveness);
	liveness->timed_out = false;
}

hq_liveness_status_t hq_liveness_init(hq_liveness_t *liveness,
				  const hq_liveness_config_t *config)
{
	if (liveness == NULL) {
		return HQ_LIVENESS_ERR_NOT_INITIALIZED;
	}
	if (config == NULL || config->clock == NULL ||
	    config->clock->now_ms == NULL) {
		return HQ_LIVENESS_ERR_INVALID_ARGUMENT;
	}

	memset(liveness, 0, sizeof(*liveness));
	liveness->clock = config->clock;
	liveness->store = config->store;
	liveness->on_timeout = config->on_timeout;
	liveness->on_timeout_user_data = config->on_timeout_user_data;
	liveness->timeout_ms = config->timeout_ms != 0u ?
				     config->timeout_ms :
				     HQ_LIVENESS_DEFAULT_TIMEOUT_MS;
	liveness->policy = config->policy;
	liveness->last_heartbeat_ms = liveness_now(liveness);

	if (config->store != NULL && config->store->load_manual != NULL) {
		bool stored_manual = false;

		if (config->store->load_manual(config->store->context,
					       &stored_manual)) {
			liveness->manual = stored_manual;
		}
	}

	liveness->initialized = true;
	return HQ_LIVENESS_OK;
}

void hq_liveness_deinit(hq_liveness_t *liveness)
{
	if (liveness != NULL) {
		memset(liveness, 0, sizeof(*liveness));
	}
}

hq_liveness_status_t hq_liveness_heartbeat(hq_liveness_t *liveness)
{
	if (liveness == NULL || !liveness->initialized) {
		return HQ_LIVENESS_ERR_NOT_INITIALIZED;
	}

	liveness_rearm(liveness);
	return HQ_LIVENESS_OK;
}

hq_liveness_status_t hq_liveness_poll(hq_liveness_t *liveness)
{
	uint32_t now;

	if (liveness == NULL || !liveness->initialized) {
		return HQ_LIVENESS_ERR_NOT_INITIALIZED;
	}

	if (liveness->manual) {
		/* Manual mode never expires; keep the state consistent. */
		liveness->timed_out = false;
		return HQ_LIVENESS_OK;
	}

	if (liveness->timed_out) {
		/* The transition already fired; wait for a heartbeat or reset. */
		return HQ_LIVENESS_OK;
	}

	now = liveness_now(liveness);
	if (liveness_elapsed(now, liveness->last_heartbeat_ms,
			   liveness->timeout_ms)) {
		liveness->timed_out = true;
		if (liveness->on_timeout != NULL) {
			liveness->on_timeout(liveness, liveness->policy,
					   liveness->on_timeout_user_data);
		}
	}

	return HQ_LIVENESS_OK;
}

hq_liveness_status_t hq_liveness_reset(hq_liveness_t *liveness)
{
	if (liveness == NULL || !liveness->initialized) {
		return HQ_LIVENESS_ERR_NOT_INITIALIZED;
	}

	liveness_rearm(liveness);
	return HQ_LIVENESS_OK;
}

hq_liveness_status_t hq_liveness_set_manual(hq_liveness_t *liveness, bool manual)
{
	if (liveness == NULL || !liveness->initialized) {
		return HQ_LIVENESS_ERR_NOT_INITIALIZED;
	}

	if (liveness->store != NULL && liveness->store->save_manual != NULL) {
		if (!liveness->store->save_manual(liveness->store->context,
						manual)) {
			return HQ_LIVENESS_ERR_STORE;
		}
	}

	liveness->manual = manual;
	liveness_rearm(liveness);
	return HQ_LIVENESS_OK;
}

bool hq_liveness_is_manual(const hq_liveness_t *liveness)
{
	return liveness != NULL && liveness->initialized && liveness->manual;
}

bool hq_liveness_is_timed_out(const hq_liveness_t *liveness)
{
	return liveness != NULL && liveness->initialized && liveness->timed_out;
}

hq_liveness_state_t hq_liveness_get_state(const hq_liveness_t *liveness)
{
	if (liveness != NULL && liveness->initialized) {
		if (liveness->manual) {
			return HQ_LIVENESS_STATE_MANUAL;
		}
		if (liveness->timed_out) {
			return HQ_LIVENESS_STATE_TIMED_OUT;
		}
	}
	return HQ_LIVENESS_STATE_NORMAL;
}

hq_liveness_policy_t hq_liveness_get_policy(const hq_liveness_t *liveness)
{
	return liveness != NULL ? liveness->policy : HQ_LIVENESS_POLICY_FAIL_SAFE;
}

uint32_t hq_liveness_get_timeout_ms(const hq_liveness_t *liveness)
{
	if (liveness != NULL && liveness->timeout_ms != 0u) {
		return liveness->timeout_ms;
	}
	return HQ_LIVENESS_DEFAULT_TIMEOUT_MS;
}
