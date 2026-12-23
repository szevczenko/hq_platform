#ifndef HQ_LIVENESS_H
#define HQ_LIVENESS_H

/**
 * @file hq_liveness.h
 * @brief Pure liveness logic: heartbeat watchdog, manual mode and timeout policy.
 *
 * This is a liveness supervisor, not a functional-safety element. It makes no
 * claim to ISO 25119, ISO 13849 or IEC 61508; a product that needs one must
 * provide it outside this component.
 *
 * The component contains no I/O, no threads and no network dependency.  The
 * caller owns the execution context: it feeds heartbeats, calls hq_liveness_poll()
 * periodically and injects a clock through hq_liveness_clock_t.  This makes the
 * complete behaviour testable without real time.
 *
 * Liveness model
 * --------------
 *  - The watchdog is armed on hq_liveness_init().  Every hq_liveness_heartbeat()
 *    restarts the timeout period.  When no heartbeat arrives for the configured
 *    timeout, hq_liveness_poll() latches the timed-out state and invokes the
 *    on_timeout callback exactly once.  A later heartbeat (or an explicit
 *    hq_liveness_reset()) clears the latched state and re-arms the watchdog.
 *  - Manual mode suspends the watchdog completely: the manual state never
 *    expires.  Entering or leaving manual mode restarts the timeout period, so
 *    a long manual phase cannot produce an immediate timeout afterwards.
 *  - The manual flag is persistent.  When a hq_liveness_store_t is injected, a
 *    manual-mode change is written through it and the stored value is restored
 *    by hq_liveness_init() after a restart.
 *  - The fail-safe / fail-secure policy is a configuration parameter.  It is
 *    reported through hq_liveness_get_policy() and passed to the on_timeout
 *    callback so the actuator layer can de-energise outputs (fail-safe) or
 *    retain the predefined secure state (fail-secure).
 *
 * Time is represented as a 32-bit millisecond counter.  Elapsed time is always
 * computed with unsigned modular arithmetic, so a counter wrap-around (the
 * 32-bit overflow that happens after about 49.7 days of uptime) neither
 * produces a spurious timeout nor hides a real one.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Default heartbeat timeout: 60 seconds. */
#define HQ_LIVENESS_DEFAULT_TIMEOUT_MS 60000u

/** Status codes returned by the liveness API. */
typedef enum {
	HQ_LIVENESS_OK = 0, /**< Operation succeeded. */
	HQ_LIVENESS_ERR_INVALID_ARGUMENT =
		-1, /**< A required pointer/field is invalid. */
	HQ_LIVENESS_ERR_NOT_INITIALIZED =
		-2, /**< hq_liveness_init() was not called. */
	HQ_LIVENESS_ERR_STORE = -3, /**< The injected store rejected a write. */
} hq_liveness_status_t;

/** Timeout action policy. */
typedef enum {
	/** Fail-safe: de-energise the outputs when the heartbeat is lost. */
	HQ_LIVENESS_POLICY_FAIL_SAFE = 0,
	/** Fail-secure: keep the outputs in their predefined secure state. */
	HQ_LIVENESS_POLICY_FAIL_SECURE = 1,
} hq_liveness_policy_t;

/** Observable liveness state. */
typedef enum {
	HQ_LIVENESS_STATE_NORMAL = 0, /**< Watchdog armed, heartbeat present. */
	HQ_LIVENESS_STATE_TIMED_OUT =
		1, /**< Heartbeat lost, timeout action fired. */
	HQ_LIVENESS_STATE_MANUAL = 2, /**< Manual mode, watchdog suspended. */
} hq_liveness_state_t;

/**
 * @brief Clock abstraction.
 *
 * The function must return a monotonically increasing millisecond counter
 * truncated to 32 bits.  The implementation is injected by the caller, so the
 * logic never reads a real clock by itself.  On POSIX and ESP a thin adapter
 * around osal_task_get_time_ms() is sufficient.
 */
typedef struct {
	/** Return the current time in milliseconds (32-bit, wrapping). */
	uint32_t (*now_ms)(void *context);
	/** Opaque context passed to now_ms. */
	void *context;
} hq_liveness_clock_t;

/**
 * @brief Persistent manual-mode store.
 *
 * Both callbacks are optional: a missing callback means "not persisted".
 * Returning false from load_manual means "no stored value"; returning false
 * from save_manual makes hq_liveness_set_manual() fail with
 * HQ_LIVENESS_ERR_STORE and leaves the in-memory state unchanged.
 */
typedef struct {
	/** Opaque context passed to both callbacks. */
	void *context;
	/** Load the persisted manual flag. Return true on success. */
	bool (*load_manual)(void *context, bool *manual);
	/** Persist the manual flag. Return true on success. */
	bool (*save_manual)(void *context, bool manual);
} hq_liveness_store_t;

/** Forward declaration for the timeout callback. */
typedef struct hq_liveness hq_liveness_t;

/**
 * @brief Timeout action callback.
 *
 * Called once when the watchdog transitions into the timed-out state (and not
 * while manual mode is active).  The policy tells the actuator layer which
 * action to take; it is the same value passed in the configuration.
 *
 * @param[in,out] liveness    Liveness instance that timed out.
 * @param[in]     policy    Configured timeout action policy.
 * @param[in]     user_data Value from hq_liveness_config_t::on_timeout_user_data.
 */
typedef void (*hq_liveness_timeout_cb_t)(hq_liveness_t *liveness,
				       hq_liveness_policy_t policy,
				       void *user_data);

/** Initialization parameters. */
typedef struct {
	/** Clock used by the watchdog; required. */
	const hq_liveness_clock_t *clock;
	/** Optional persistent manual-mode store. */
	const hq_liveness_store_t *store;
	/** Timeout action invoked when the heartbeat is lost; optional. */
	hq_liveness_timeout_cb_t on_timeout;
	/** Opaque pointer passed to on_timeout. */
	void *on_timeout_user_data;
	/**
	 * Heartbeat timeout in milliseconds.  Zero selects
	 * HQ_LIVENESS_DEFAULT_TIMEOUT_MS (60 s).
	 */
	uint32_t timeout_ms;
	/** Fail-safe or fail-secure timeout action. */
	hq_liveness_policy_t policy;
} hq_liveness_config_t;

/** Liveness instance.  The caller allocates it; its fields are private. */
struct hq_liveness {
	const hq_liveness_clock_t *clock;
	const hq_liveness_store_t *store;
	hq_liveness_timeout_cb_t on_timeout;
	void *on_timeout_user_data;
	uint32_t timeout_ms;
	hq_liveness_policy_t policy;
	uint32_t last_heartbeat_ms;
	bool manual;
	bool timed_out;
	bool initialized;
};

/**
 * @brief Initialise a liveness instance.
 *
 * Arms the watchdog, applies the configured policy and restores the manual
 * flag through the injected store (if any).  The timeout period starts at the
 * current clock value.
 *
 * @param[out] liveness Instance to initialize.
 * @param[in]  config Initialization parameters; must not be NULL and must
 *                    contain a clock with a non-NULL now_ms callback.
 * @return HQ_LIVENESS_OK, HQ_LIVENESS_ERR_INVALID_ARGUMENT or
 *         HQ_LIVENESS_ERR_NOT_INITIALIZED for a NULL instance.
 */
hq_liveness_status_t hq_liveness_init(hq_liveness_t *liveness,
				  const hq_liveness_config_t *config);

/** @brief Release the instance.  Safe to call on a NULL pointer. */
void hq_liveness_deinit(hq_liveness_t *liveness);

/**
 * @brief Feed a heartbeat and restart the timeout period.
 *
 * The call is ignored as a manual-mode exit: in manual mode the heartbeat only
 * updates the timestamp and the watchdog stays suspended.  A heartbeat also
 * clears a latched timeout, returning the instance to HQ_LIVENESS_STATE_NORMAL.
 *
 * @return HQ_LIVENESS_OK or HQ_LIVENESS_ERR_NOT_INITIALIZED.
 */
hq_liveness_status_t hq_liveness_heartbeat(hq_liveness_t *liveness);

/**
 * @brief Evaluate the watchdog.
 *
 * Must be called periodically by the owner.  When the elapsed time since the
 * last heartbeat reaches the configured timeout, the timed-out state is latched
 * and the on_timeout callback is invoked once.  In manual mode the watchdog is
 * suspended and no timeout is ever produced.
 *
 * @return HQ_LIVENESS_OK or HQ_LIVENESS_ERR_NOT_INITIALIZED.
 */
hq_liveness_status_t hq_liveness_poll(hq_liveness_t *liveness);

/**
 * @brief Clear a latched timeout and re-arm the watchdog.
 *
 * The manual flag is not changed.  A reset also restarts the timeout period.
 *
 * @return HQ_LIVENESS_OK or HQ_LIVENESS_ERR_NOT_INITIALIZED.
 */
hq_liveness_status_t hq_liveness_reset(hq_liveness_t *liveness);

/**
 * @brief Enter or leave manual mode.
 *
 * The change is persisted through the injected store before the in-memory
 * state changes.  Both transitions restart the timeout period and clear a
 * latched timeout, so a manual phase never expires and cannot cause an
 * immediate timeout after it ends.  Without a store the flag is only in-memory.
 *
 * @return HQ_LIVENESS_OK, HQ_LIVENESS_ERR_NOT_INITIALIZED or HQ_LIVENESS_ERR_STORE.
 */
hq_liveness_status_t hq_liveness_set_manual(hq_liveness_t *liveness, bool manual);

/** @brief Return true when manual mode is active. */
bool hq_liveness_is_manual(const hq_liveness_t *liveness);

/** @brief Return true when the watchdog latched a timeout. */
bool hq_liveness_is_timed_out(const hq_liveness_t *liveness);

/** @brief Return the current observable state. */
hq_liveness_state_t hq_liveness_get_state(const hq_liveness_t *liveness);

/** @brief Return the configured timeout action policy. */
hq_liveness_policy_t hq_liveness_get_policy(const hq_liveness_t *liveness);

/** @brief Return the effective timeout in milliseconds (default applied). */
uint32_t hq_liveness_get_timeout_ms(const hq_liveness_t *liveness);

#ifdef __cplusplus
}
#endif

#endif /* HQ_LIVENESS_H */
