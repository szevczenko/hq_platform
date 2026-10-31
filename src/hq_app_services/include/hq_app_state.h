/**
 * @file hq_app_state.h
 * @brief Application state machine and watchdog policy
 *
 * Normative public API of the product-owned application state owner.
 *
 * This component turns the boot sequence "boot -> safe-off -> filesystem ->
 * configuration -> enabled gates -> online" and every error path into ONE
 * explicit state machine, and attaches the application watchdog policy to
 * it.  Events cross the network, MQTT, integration, timer, OTA and
 * application contexts; this module is the single owner of the state, of
 * the legal-transition table, of the stale-callback (generation/session)
 * rejection and of the bounded retry/backoff schedule.  Exactly one task —
 * the integrator's supervisor loop, the only caller of
 * hq_app_state_poll() — owns watchdog feeding.
 *
 * The network chain is assembled from the profile gates:
 * HQ_APP_GATE_NETWORK adds NETWORK, HQ_APP_GATE_PROVISIONING adds the
 * PROVISIONING sub-state, HQ_APP_GATE_TLS adds TLS and HQ_APP_GATE_SYNC
 * adds SYNC.  Disabled gates remove their state and events from the API
 * entirely.  A profile with no network gate either reaches ONLINE straight
 * from CONFIGURATION or, when HQ_APP_GATE_HEARTBEAT is enabled, waits in
 * HEARTBEAT for a valid local liveness heartbeat; losing that heartbeat
 * fails off like any other enabled gate.
 *
 * State machine (normative)
 * -------------------------
 *   - #HQ_APP_STATE_BOOT           — entry state after init/start; output off.
 *   - #HQ_APP_STATE_FILESYSTEM     — waiting for the LittleFS bootstrap result.
 *   - #HQ_APP_STATE_CONFIGURATION  — waiting for product config validation.
 *   - #HQ_APP_STATE_NETWORK        — only with HQ_APP_GATE_NETWORK; waiting
 *                                 for the connection gate; may enter
 *                                 #HQ_APP_STATE_PROVISIONING when no saved
 *                                 station credential exists.
 *   - #HQ_APP_STATE_PROVISIONING   — only with HQ_APP_GATE_PROVISIONING;
 *                                 provisioning active (bounded retry on
 *                                 failure); output off.
 *   - #HQ_APP_STATE_TLS            — only with HQ_APP_GATE_TLS; waiting for
 *                                 a verified MQTT/TLS connection.
 *   - #HQ_APP_STATE_SYNC           — only with HQ_APP_GATE_SYNC; waiting for
 *                                 the integration desired-state sync.
 *   - #HQ_APP_STATE_HEARTBEAT      — only with HQ_APP_GATE_HEARTBEAT on a
 *                                 profile with no network gate; waiting for
 *                                 a valid local liveness heartbeat.
 *   - #HQ_APP_STATE_ONLINE         — all enabled gates passed; output may be
 *                                 active.
 *   - #HQ_APP_STATE_SAFE_OFF       — degraded; every failure path converges
 *                                 here; output is off; bounded retry only.
 *   - #HQ_APP_STATE_FATAL          — unrecoverable; output off; only an external
 *                                 reset returns to boot.
 *   - #HQ_APP_STATE_OTA            — OTA in progress; output forced off on
 *                                 entry (the OTA owner may then drive a
 *                                 progress blink); completion returns to
 *                                 boot; failure returns online.
 *
 * #HQ_APP_STATE_ONLINE is reachable only after a successful filesystem and
 * configuration phase AND every gate the profile enables: network (with
 * provisioning when configured), verified TLS, integration synchronization
 * or the local liveness heartbeat.  A configured safe-state callback runs
 * before non-online transitions complete and before safety-class events are
 * dropped.
 *
 * Legal transitions, events and transition owners
 * -----------------------------------------------
 * Each transition is owned by the context that may lawfully fire its event.
 * The owner is validated per delivery: a callback from a context that does
 * not own the transition is rejected as illegal.  The table (from --
 * event (owner) --> to):
 *
 *   BOOT        -- start (BOOTSTRAP) -------------> FILESYSTEM
 *   FILESYSTEM  -- FS_OK (FILESYSTEM) ------------> CONFIGURATION
 *   FILESYSTEM  -- FS_FAIL (FILESYSTEM) ----------> SAFE_OFF      (degraded)
 *   FILESYSTEM  -- DISCONNECTED (NETWORK/MQTT) ---> SAFE_OFF      (retry first gate)
 *   CONFIGURATION-- CONFIG_OK (CONFIGURATION) ----> first enabled gate
 *   CONFIGURATION-- CONFIG_FAIL (CONFIGURATION) --> SAFE_OFF      (degraded)
 *   CONFIGURATION-- DISCONNECTED (NETWORK/MQTT) --> SAFE_OFF      (retry first gate)
 *   NETWORK     -- NETWORK_CONNECTED (NETWORK) --> TLS|SYNC|ONLINE (next enabled gate)
 *   NETWORK     -- NETWORK_FAILED (NETWORK) ------> SAFE_OFF      (retry NETWORK)
 *   NETWORK     -- PROVISIONING_STARTED (NETWORK) -> PROVISIONING (no saved credential)
 *   PROVISIONING-- PROVISIONING_SUCCEEDED (NETWORK) -> NETWORK    (credential saved)
 *   PROVISIONING-- PROVISIONING_FAILED (NETWORK) ----> SAFE_OFF   (retry NETWORK)
 *   NETWORK     -- DISCONNECTED (NETWORK/MQTT) ---> SAFE_OFF      (retry first gate)
 *   TLS         -- TLS_CONNECTED (MQTT) ----------> SYNC|ONLINE   (next enabled gate)
 *   TLS         -- TLS_FAILED (MQTT) -------------> SAFE_OFF      (retry TLS)
 *   TLS         -- DISCONNECTED (NETWORK/MQTT) ---> SAFE_OFF      (retry first gate)
 *   SYNC        -- SYNC_COMPLETE (INTEGRATION) ---> ONLINE
 *   SYNC        -- SYNC_FAILED (INTEGRATION) -----> SAFE_OFF      (retry SYNC)
 *   SYNC        -- INVALID_STATE (INTEGRATION) ---> SAFE_OFF      (retry SYNC)
 *   SYNC        -- DISCONNECTED (NETWORK/MQTT) ---> SAFE_OFF      (retry first gate)
 *   HEARTBEAT   -- HEARTBEAT (HEARTBEAT) ---------> ONLINE
 *   HEARTBEAT   -- HEARTBEAT_LOST (HEARTBEAT) ----> SAFE_OFF      (retry HEARTBEAT)
 *   ONLINE      -- HEARTBEAT (HEARTBEAT) ---------> ONLINE        (liveness refresh)
 *   ONLINE      -- HEARTBEAT_LOST (HEARTBEAT) ----> SAFE_OFF      (retry HEARTBEAT)
 *   ONLINE      -- DISCONNECTED (NETWORK/MQTT) ---> SAFE_OFF      (retry first gate)
 *   ONLINE      -- INVALID_STATE (INTEGRATION) ---> SAFE_OFF      (retry SYNC)
 *   ONLINE      -- OTA_BEGIN (OTA) ---------------> OTA
 *   SAFE_OFF    -- OTA_BEGIN (OTA) ---------------> OTA
 *   OTA         -- OTA_END (OTA) -----------------> BOOT
 *   OTA         -- OTA_FAILED (OTA) --------------> ONLINE        (desired state re-applied by the owner)
 *   SAFE_OFF    -- RETRY_DUE (TIMER, internal) ---> first gate|failed stage (see Retry)
 *   any         -- RESET (EXTERNAL) --------------> BOOT
 *   any         -- FATAL (any owner) -------------> FATAL
 *
 * "first enabled gate" is NETWORK, TLS, SYNC, HEARTBEAT (in that order) or
 * ONLINE when the profile enables none.  NETWORK_CONNECTED advances to the
 * next enabled TLS/SYNC gate or ONLINE; TLS_CONNECTED advances to SYNC when
 * enabled or ONLINE.  A gate disabled by the profile has neither a state nor
 * an event in this API.
 *
 * The DISCONNECTED rows above are ENCODED in the table with owner
 * HQ_APP_OWNER_MQTT, but the runtime app_owner_ok() deliberately widens every
 * DISCONNECT-class row to ALSO accept HQ_APP_OWNER_NETWORK — both the network
 * adapter (HQ_APP_OWNER_NETWORK) and the MQTT/TLS layer (HQ_APP_OWNER_MQTT) are
 * legitimate reporters of "transport down".  The "(NETWORK/MQTT)" owner
 * shown on those rows is that widened set: a row labeled MQTT therefore
 * accepts NETWORK for DISCONNECT-class events (no behavior difference —
 * this just makes the already-widened owner set explicit here and in the
 * encoded table).  Heartbeat events are accepted from any reporting context
 * (the local safety logic is not tied to a transport).
 *
 * A successful transition back to #HQ_APP_STATE_SAFE_OFF/... is produced by
 * the events above; the module enforces them and drops everything else as
 * illegal (see "Stale and illegal callbacks").
 *
 * Retry and bounded backoff
 * -------------------------
 * Recoverable failures (NETWORK_FAILED, PROVISIONING_FAILED, TLS_FAILED,
 * SYNC_FAILED, INVALID_STATE, HEARTBEAT_LOST, DISCONNECTED) park the machine
 * in #HQ_APP_STATE_SAFE_OFF and schedule ONE retry after a bounded,
 * exponentially-growing delay (2 ^ attempt, capped): default 2000 ms
 * first, 30000 ms cap, at most #HQ_APP_STATE_RETRY_MAX_ATTEMPTS_DEFAULT (5)
 * retry transitions per recovery episode.  The retry returns to the exact
 * stage that failed (network — including after a provisioning failure,
 * because the provisioning adapter is owned by the network stage — TLS,
 * sync or heartbeat) so a stage that already passed is never repeated
 * (no filesystem re-mount storms, no network re-scan storms).  A transport
 * loss retries the first gate the profile enables.  Non-retryable
 * failures (FS_FAIL, CONFIG_FAIL) park degraded WITHOUT an
 * automatic retry: recovery is an explicit RESET/provisioning/OTA action.
 * When the retry budget is exhausted the machine parks in SAFE_OFF and
 * stays silent — no retry storm is possible.  The budget resets to zero on
 * every successful arrival at #HQ_APP_STATE_ONLINE, so a healed link recovers
 * the full retry budget for the next outage.  The backoff schedule is
 * clock-driven by hq_app_state_poll() using the configured clock, which makes
 * the whole policy deterministic in host tests.
 *
 * Stale and illegal callbacks (generation / session identity)
 * -----------------------------------------------------------
 * Every boot/reconnect/retry episode carries a session identity
 * (hq_app_state_session()).  Cross-context callbacks MUST capture the session
 * at arm time (hq_app_state_session()) and deliver it back with
 * hq_app_state_deliver_session().  The module rejects:
 *
 *   - stale callbacks — event delivered with a session different from the
 *     current one (a late network callback from a previous reconnect
 *     episode, a dropped attempt response, ...).  Stale events are dropped
 *     and counted (hq_app_state_stale_dropped()),
 *   - illegal callbacks — events that are not legal for the current state
 *     or arrive from a context that does not own the transition (wrong
 *     owner).  They are dropped and counted (hq_app_state_invalid_dropped()).
 *
 * Safety-first exception: DISCONNECT-class events (DISCONNECTED,
 * *_FAILED, PROVISIONING_FAILED, HEARTBEAT_LOST, INVALID_STATE, FS_FAIL,
 * CONFIG_FAIL, OTA_FAILED) ALWAYS invoke the configured safe-state callback
 * BEFORE the drop. #HQ_APP_EVENT_FATAL is always honored (any session,
 * any owner): a fatal failure report is never treated as stale.
 *
 * Watchdog policy (owner, feed, timeout, blocking constraints)
 * -----------------------------------------------------------
 * The application watchdog is owned by EXACTLY ONE task: the integrator's
 * supervisor loop, the only caller of hq_app_state_poll().  All other
 * contexts (network worker, MQTT/TLS connect, integration callbacks,
 * heartbeat source, timer, OTA) deliver events only and never poll/feed.
 *
 *   - Feed points: every hq_app_state_poll() call is a feed; every successful
 *     state transition also refreshes the deadline (forward progress).  A
 *     connected device that stops producing transitions still MUST keep
 *     polling within each watchdog window.
 *   - Timeout behavior: when a poll observes that the deadline has not been
 *     refreshed for more than the configured watchdog timeout, the module
 *     invokes the safe-state callback, fires on_watchdog_expired, disarms
 *     the watchdog, clears any
 *     pending retry and transitions to #HQ_APP_STATE_FATAL (owner
 *     #HQ_APP_OWNER_WATCHDOG).  The poll that detects the expiry returns
 *     #HQ_APP_STATE_ERR_WATCHDOG.
 *   - Recovery: a watchdog expiry (state #HQ_APP_STATE_FATAL) is recovered
 *     only by an explicit external reset (HQ_APP_EVENT_RESET) or OTA — the
 *     device does not spontaneously resume from a watchdog fault.  After
 *     RESET the machine returns to #HQ_APP_STATE_BOOT and a fresh
 *     hq_app_state_start() re-runs the full boot sequence.
 *   - Blocking constraints (normative):
 *       1. The owning task must not block in a worker callback: poll() is
 *          only ever called from the owner's loop and from bounded wait
 *          loops the owner itself runs (feeding from a second context
 *          would let two tasks mask each other's stalls).
 *       2. Every blocking call the owner makes in its loop must be bounded
 *          BELOW the watchdog timeout, and any wait loop that can run
 *          longer than one poll interval must call hq_app_state_poll() at
 *          each iteration (same task — allowed, and required).
 *       3. poll() must never be called from an ISR context.
 *       4. all callbacks run with the module lock held: they must be short,
 *          non-blocking and must NOT call back into this module's API.
 *
 * State callbacks
 * ---------------
 * on_safe_state runs for every non-online entry and rejected safety-class
 * event. on_state_enter and the optional observer run on successful state
 * transitions. These callbacks run synchronously under the module lock.
 *
 * Host testability
 * ----------------
 * The module speaks only the portable OSAL clock/mutex/log surface. Host
 * tests inject the clock (hq_app_state_config_t::now_ms), observe transitions
 * and supply generic state callbacks, giving deterministic fault-injection tests for
 * every failure transition, the reconnect loop, timeouts, watchdog
 * expiry/recovery and OTA entry/exit.
 */

#ifndef HQ_APP_STATE_H
#define HQ_APP_STATE_H

#include <stdbool.h>
#include <stdint.h>

#include "hq_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Configuration gates
 * -------------------
 * The network stages of the state machine exist only when the corresponding
 * profile gate is enabled.  A disabled gate removes both its state and its
 * events from the API, so a core-only image cannot reference a stage it does
 * not have.  The profile-level Kconfig symbols are HQ_APP_GATE_*.
 */
#if defined(CONFIG_HQ_APP_GATE_NETWORK) && CONFIG_HQ_APP_GATE_NETWORK
#define HQ_APP_GATE_NETWORK_ENABLED 1
#else
#define HQ_APP_GATE_NETWORK_ENABLED 0
#endif

#if defined(CONFIG_HQ_APP_GATE_PROVISIONING) && CONFIG_HQ_APP_GATE_PROVISIONING
#define HQ_APP_GATE_PROVISIONING_ENABLED 1
#else
#define HQ_APP_GATE_PROVISIONING_ENABLED 0
#endif

#if defined(CONFIG_HQ_APP_GATE_TLS) && CONFIG_HQ_APP_GATE_TLS
#define HQ_APP_GATE_TLS_ENABLED 1
#else
#define HQ_APP_GATE_TLS_ENABLED 0
#endif

#if defined(CONFIG_HQ_APP_GATE_SYNC) && CONFIG_HQ_APP_GATE_SYNC
#define HQ_APP_GATE_SYNC_ENABLED 1
#else
#define HQ_APP_GATE_SYNC_ENABLED 0
#endif

#if defined(CONFIG_HQ_APP_GATE_HEARTBEAT) && CONFIG_HQ_APP_GATE_HEARTBEAT
#define HQ_APP_GATE_HEARTBEAT_ENABLED 1
#else
#define HQ_APP_GATE_HEARTBEAT_ENABLED 0
#endif

#if HQ_APP_GATE_PROVISIONING_ENABLED && !HQ_APP_GATE_NETWORK_ENABLED
#error "HQ_APP_GATE_PROVISIONING requires HQ_APP_GATE_NETWORK"
#endif

/*
 * Heartbeat is the local-liveness alternative to the network chain: it is
 * used when the profile has no network stage to wait for.  A profile that
 * enables a network stage keeps the historical network path and therefore
 * does not insert the heartbeat stage.
 */
#if HQ_APP_GATE_HEARTBEAT_ENABLED && !HQ_APP_GATE_NETWORK_ENABLED &&     \
	!HQ_APP_GATE_PROVISIONING_ENABLED && !HQ_APP_GATE_TLS_ENABLED && \
	!HQ_APP_GATE_SYNC_ENABLED
#define HQ_APP_HEARTBEAT_PATH_ACTIVE 1
#else
#define HQ_APP_HEARTBEAT_PATH_ACTIVE 0
#endif

/* --------------------------------------------------------------------- */
/* Constants                                                              */
/* --------------------------------------------------------------------- */

/** @brief First retry delay after a recoverable failure (ms). */
#define HQ_APP_STATE_RETRY_INITIAL_DELAY_DEFAULT_MS 2000u

/** @brief Backoff delay cap (ms). */
#define HQ_APP_STATE_RETRY_MAX_DELAY_DEFAULT_MS 30000u

/** @brief Default maximum retry transitions per recovery episode. */
#define HQ_APP_STATE_RETRY_MAX_ATTEMPTS_DEFAULT 5u

/** @brief Default backoff growth factor per failed attempt. */
#define HQ_APP_STATE_RETRY_BACKOFF_FACTOR_DEFAULT 2u

/** @brief Bounded retry delay limits (ms). */
#define HQ_APP_STATE_RETRY_DELAY_MIN_MS 100u
#define HQ_APP_STATE_RETRY_DELAY_MAX_MS 600000u

/** @brief Default application watchdog timeout (ms). */
#define HQ_APP_STATE_WATCHDOG_TIMEOUT_DEFAULT_MS 30000u

/** @brief Bounded watchdog timeout limits (ms). */
#define HQ_APP_STATE_WATCHDOG_TIMEOUT_MIN_MS 1000u
#define HQ_APP_STATE_WATCHDOG_TIMEOUT_MAX_MS 3600000u

/* --------------------------------------------------------------------- */
/* Status type                                                            */
/* --------------------------------------------------------------------- */

/**
 * @brief Result type for the application state machine.
 *
 * #HQ_APP_STATE_OK (0) is the only success code.
 */
typedef enum hq_app_state_status {
	HQ_APP_STATE_OK = 0, /**< Accepted / transitioned. */
	HQ_APP_STATE_ERR_INVALID_ARGUMENT = -1, /**< NULL/invalid argument. */
	HQ_APP_STATE_ERR_NOT_INITIALIZED =
		-2, /**< Operation before init / after deinit. */
	HQ_APP_STATE_ERR_ALREADY_INITIALIZED = -3, /**< init() while active. */
	HQ_APP_STATE_ERR_STATE =
		-4, /**< Op not legal in the current state (start() from non-BOOT). */
	HQ_APP_STATE_ERR_STALE =
		-5, /**< Stale session callback dropped (counted). */
	HQ_APP_STATE_ERR_ILLEGAL =
		-6, /**< Illegal event/owner for the state, dropped (counted). */
	HQ_APP_STATE_ERR_WATCHDOG =
		-7 /**< Poll detected a watchdog expiry; the machine is FATAL. */
} hq_app_state_status_t;

/* --------------------------------------------------------------------- */
/* States                                                                 */
/* --------------------------------------------------------------------- */

/**
 * @brief Application states (see the header contract for the transition
 *        table, the owners and the fail-off invariant).
 */
typedef enum hq_app_state {
	HQ_APP_STATE_BOOT = 0, /**< Entry; not yet started; output off. */
	HQ_APP_STATE_FILESYSTEM, /**< Waiting for filesystem bootstrap result. */
	HQ_APP_STATE_CONFIGURATION, /**< Waiting for product configuration validation. */
#if HQ_APP_GATE_NETWORK_ENABLED
	HQ_APP_STATE_NETWORK, /**< Waiting for the network connection gate. */
#endif
#if HQ_APP_GATE_PROVISIONING_ENABLED
	HQ_APP_STATE_PROVISIONING, /**< Provisioning active (no saved
                                      credential); output off. */
#endif
#if HQ_APP_GATE_TLS_ENABLED
	HQ_APP_STATE_TLS, /**< Waiting for verified MQTT/TLS. */
#endif
#if HQ_APP_GATE_SYNC_ENABLED
	HQ_APP_STATE_SYNC, /**< Waiting for integration desired-state sync. */
#endif
#if HQ_APP_GATE_HEARTBEAT_ENABLED
	HQ_APP_STATE_HEARTBEAT, /**< Waiting for the local liveness heartbeat. */
#endif
	HQ_APP_STATE_ONLINE, /**< All gates passed; output may be active. */
	HQ_APP_STATE_SAFE_OFF, /**< Degraded; output off; bounded retry only. */
	HQ_APP_STATE_FATAL, /**< Unrecoverable; output off; reset required. */
	HQ_APP_STATE_OTA /**< OTA in progress; output off on entry. */
} hq_app_state_t;

/* --------------------------------------------------------------------- */
/* Events                                                                 */
/* --------------------------------------------------------------------- */

/**
 * @brief Events delivered to the machine (see the transition table).
 */
typedef enum hq_app_state_event {
	HQ_APP_EVENT_START = 0, /**< internal: start() a boot episode. */
	HQ_APP_EVENT_FS_OK, /**< Filesystem bootstrap succeeded. */
	HQ_APP_EVENT_FS_FAIL, /**< Filesystem bootstrap failed (degraded). */
	HQ_APP_EVENT_CONFIG_OK, /**< Product configuration validated. */
	HQ_APP_EVENT_CONFIG_FAIL, /**< Product configuration rejected (degraded). */
#if HQ_APP_GATE_NETWORK_ENABLED
	HQ_APP_EVENT_NETWORK_CONNECTED, /**< Network connection established. */
	HQ_APP_EVENT_NETWORK_FAILED, /**< Network connect failed or timed out (retryable). */
#endif
#if HQ_APP_GATE_PROVISIONING_ENABLED
	HQ_APP_EVENT_PROVISIONING_STARTED, /**< Provisioning starts (no saved credential). */
	HQ_APP_EVENT_PROVISIONING_SUCCEEDED, /**< Provisioning credential saved; station may now connect. */
	HQ_APP_EVENT_PROVISIONING_FAILED, /**< Provisioning failed/timed out (retryable). */
#endif
#if HQ_APP_GATE_TLS_ENABLED
	HQ_APP_EVENT_TLS_CONNECTED, /**< Verified MQTT/TLS connection established. */
	HQ_APP_EVENT_TLS_FAILED, /**< Verified TLS connect failed (retryable). */
#endif
#if HQ_APP_GATE_SYNC_ENABLED
	HQ_APP_EVENT_SYNC_COMPLETE, /**< Complete valid desired state synchronized. */
	HQ_APP_EVENT_SYNC_FAILED, /**< Synchronization attempt failed (retryable). */
	HQ_APP_EVENT_INVALID_STATE, /**< Invalid/partial desired-state data (retryable). */
#endif
#if HQ_APP_GATE_HEARTBEAT_ENABLED
	HQ_APP_EVENT_HEARTBEAT, /**< A valid local liveness heartbeat was observed. */
	HQ_APP_EVENT_HEARTBEAT_LOST, /**< The local liveness heartbeat was lost (retryable). */
#endif
	HQ_APP_EVENT_DISCONNECTED, /**< Transport/network lost (retryable). */
	HQ_APP_EVENT_OTA_BEGIN, /**< OTA session starts (online update). */
	HQ_APP_EVENT_OTA_END, /**< OTA completed; reboot back to boot. */
	HQ_APP_EVENT_OTA_FAILED, /**< OTA aborted/failed (back online). */
	HQ_APP_EVENT_RETRY_DUE, /**< internal: backoff retry fires (poll). */
	HQ_APP_EVENT_RESET, /**< External reset/provisioning/recovery. */
	HQ_APP_EVENT_FATAL /**< Unrecoverable failure report. */
} hq_app_state_event_t;

/* --------------------------------------------------------------------- */
/* Transition owners                                                      */
/* --------------------------------------------------------------------- */

/**
 * @brief The context that owns a state transition.
 *
 * The integrator reports the owner on every delivery
 * (hq_app_state_deliver() / hq_app_state_deliver_session()); the machine rejects
 * events whose owner does not match the transition table entry.
 */
typedef enum hq_app_transition_owner {
	HQ_APP_OWNER_BOOTSTRAP = 0, /**< The boot sequence / app entry. */
	HQ_APP_OWNER_FILESYSTEM, /**< Filesystem bootstrap context. */
	HQ_APP_OWNER_CONFIGURATION, /**< Configuration loading context. */
	HQ_APP_OWNER_NETWORK, /**< Network adapter / provisioning adapter callbacks. */
	HQ_APP_OWNER_MQTT, /**< MQTT/TLS connect/verified-TLS context. */
	HQ_APP_OWNER_INTEGRATION, /**< Integration attribute/sync callbacks. */
	HQ_APP_OWNER_TIMER, /**< The machine's own retry timer. */
	HQ_APP_OWNER_OTA, /**< OTA supervisor context. */
	HQ_APP_OWNER_WATCHDOG, /**< The application watchdog. */
	HQ_APP_OWNER_EXTERNAL, /**< External/provisioning/reset context. */
	HQ_APP_OWNER_HEARTBEAT /**< Local safety-logic liveness context. */
} hq_app_transition_owner_t;

/* --------------------------------------------------------------------- */
/* Failure classes                                                        */
/* --------------------------------------------------------------------- */

/**
 * @brief Failure handling class of a failure event.
 *
 * #HQ_APP_FAILURE_RETRYABLE schedules a bounded backoff retry;
 * #HQ_APP_FAILURE_DEGRADED parks in SAFE_OFF without an automatic retry;
 * #HQ_APP_FAILURE_FATAL moves straight to #HQ_APP_STATE_FATAL.
 */
typedef enum hq_app_failure_class {
	HQ_APP_FAILURE_RETRYABLE = 0,
	HQ_APP_FAILURE_DEGRADED,
	HQ_APP_FAILURE_FATAL
} hq_app_failure_class_t;

/* --------------------------------------------------------------------- */
/* Configuration                                                          */
/* --------------------------------------------------------------------- */

/**
 * @brief Clock provider (injectable for deterministic host tests).
 *
 * Returns the current time in milliseconds.  @c NULL selects the OSAL
 * monotonic clock (osal_task_get_time_ms()).
 */
typedef uint32_t (*hq_app_state_now_fn_t)(void);

/**
 * @brief Watchdog expiry callback.
 *
 * Invoked (once) when hq_app_state_poll() detects that the deadline was not
 * refreshed within the watchdog timeout.  Runs with the module lock held:
 * must be short, non-blocking and must NOT call back into this module.
 */
typedef void (*hq_app_state_watchdog_fn_t)(void);

/**
 * @brief Optional transition observer (tests and diagnostics).
 *
 * Invoked on every successful transition with the from/to states, the
 * event, the transition owner and the session identity of the target
 * episode.  Runs with the module lock held: must be short, non-blocking
 * and must NOT call back into this module.
 */
typedef void (*hq_app_state_observer_fn_t)(hq_app_state_t from,
					   hq_app_state_t to,
					   hq_app_state_event_t event,
					   hq_app_transition_owner_t owner,
					   uint32_t session);

typedef void (*hq_app_state_enter_fn_t)(hq_app_state_t from, hq_app_state_t to,
					hq_app_state_event_t event,
					hq_app_transition_owner_t owner,
					uint32_t session);

typedef void (*hq_app_state_safe_fn_t)(hq_app_state_t state,
				       hq_app_state_event_t event,
				       hq_app_transition_owner_t owner,
				       uint32_t session);

/* Callbacks run synchronously under the module lock. Non-online transitions
 * invoke on_safe_state before on_state_enter and observer. */

/**
 * @brief Initialization configuration.
 *
 * Zero-valued optional fields select the documented defaults; every value
 * is clamped to the bounded ranges so no caller can program an unbounded
 * retry storm or an unusable watchdog.
 */
typedef struct hq_app_state_config {
	hq_app_state_now_fn_t now_ms; /**< Clock; NULL = OSAL monotonic clock. */
	uint32_t retry_initial_delay_ms; /**< First retry delay; 0 = default. */
	uint32_t retry_max_delay_ms; /**< Backoff cap; 0 = default. */
	uint32_t retry_max_attempts; /**< Retry transitions/episode; 0 = default. */
	uint32_t retry_backoff_factor; /**< Backoff growth; 0 = default (2x). */
	uint32_t watchdog_timeout_ms; /**< Watchdog window; 0 = default. */
	hq_app_state_watchdog_fn_t on_watchdog_expired; /**< May be NULL. */
	hq_app_state_enter_fn_t on_state_enter; /**< May be NULL. */
	hq_app_state_safe_fn_t on_safe_state; /**< May be NULL. */
	hq_app_state_observer_fn_t observer; /**< May be NULL. */
} hq_app_state_config_t;

/* --------------------------------------------------------------------- */
/* Lifecycle                                                              */
/* --------------------------------------------------------------------- */

/**
 * @brief Initialize the application state machine.
 *
 * The machine starts in #HQ_APP_STATE_BOOT with a zero session and an armed
 * watchdog. No callbacks run until a transition occurs.
 *
 * @param[in] config Non-NULL configuration.
 *
 * @return #HQ_APP_STATE_OK on success,
 *         #HQ_APP_STATE_ERR_INVALID_ARGUMENT on a NULL config,
 *         #HQ_APP_STATE_ERR_ALREADY_INITIALIZED while already active.
 */
hq_app_state_status_t hq_app_state_init(const hq_app_state_config_t *config);

/**
 * @brief Deinitialize the state machine.
 *
 * Idempotent.  Afterwards every operation returns
 * #HQ_APP_STATE_ERR_NOT_INITIALIZED until the next init().  A system reboot
 * (or a later task's OTA path) owns the actual reset.
 */
void hq_app_state_deinit(void);

/**
 * @brief Begin a boot episode: #HQ_APP_STATE_BOOT -> #HQ_APP_STATE_FILESYSTEM.
 *
 * Runs the configured callbacks synchronously, refreshes the watchdog
 * deadline, starts a fresh session (generation) and arms the watchdog. Recovery from
 * #HQ_APP_STATE_FATAL, OTA completion and explicit RESET all land in
 * #HQ_APP_STATE_BOOT and re-enter the sequence through this call.
 *
 * @return #HQ_APP_STATE_OK on success,
 *         #HQ_APP_STATE_ERR_NOT_INITIALIZED before init,
 *         #HQ_APP_STATE_ERR_STATE when not in #HQ_APP_STATE_BOOT.
 */
hq_app_state_status_t hq_app_state_start(void);

/* --------------------------------------------------------------------- */
/* Event delivery                                                         */
/* --------------------------------------------------------------------- */

/**
 * @brief Deliver an event from the current (synchronous, same-context)
 *        caller, stamped with the CURRENT session identity.
 *
 * Use this for events produced on the same context that owns the machine
 * (filesystem result, configuration result, the supervisor's own connect
 * results).  Cross-context callbacks must use
 * hq_app_state_deliver_session() with the session captured at arm time.
 *
 * @param[in] event The event.
 * @param[in] owner The transition owner reporting it.
 *
 * @return #HQ_APP_STATE_OK when the event was accepted (transition executed),
 *         #HQ_APP_STATE_ERR_STALE / #HQ_APP_STATE_ERR_ILLEGAL when it was
 *         dropped (see the header contract; DISCONNECT-class drops still
 *         perform the lamp fail-off),
 *         #HQ_APP_STATE_ERR_NOT_INITIALIZED before init.
 */
hq_app_state_status_t hq_app_state_deliver(hq_app_state_event_t event,
					   hq_app_transition_owner_t owner);

/**
 * @brief Deliver a cross-context event stamped with the session the caller
 *        captured at arm time (hq_app_state_session()).
 *
 * Stale events (session mismatch) are dropped and counted; illegal events
 * (wrong state, wrong owner) are dropped and counted.  See the header
 * contract for the safety-first DISCONNECT-class exception and the always-
 * honored FATAL event.
 *
 * @param[in] event   The event.
 * @param[in] owner   The transition owner reporting it.
 * @param[in] session The session identity the callback was armed under.
 *
 * @return #HQ_APP_STATE_OK when accepted,
 *         #HQ_APP_STATE_ERR_STALE / #HQ_APP_STATE_ERR_ILLEGAL when dropped,
 *         #HQ_APP_STATE_ERR_NOT_INITIALIZED before init.
 */
hq_app_state_status_t
hq_app_state_deliver_session(hq_app_state_event_t event,
			     hq_app_transition_owner_t owner, uint32_t session);

/* --------------------------------------------------------------------- */
/* Polling / watchdog / retry timer                                       */
/* --------------------------------------------------------------------- */

/**
 * @brief Drive the watchdog and the bounded retry schedule.
 *
 * THE single watchdog feed point, owned by exactly one task (the
 * integrator's supervisor loop — see the watchdog policy in the header
 * contract for the blocking constraints).  Performs, in order:
 *
 *   1. watchdog check — if the deadline was not refreshed within the
 *      watchdog timeout, forces the output inactive, fires the configured
 *      expiry callback, disarms the watchdog, clears any pending retry,
 *      transitions to #HQ_APP_STATE_FATAL and returns
 *      #HQ_APP_STATE_ERR_WATCHDOG;
 *   2. deadline refresh (feed);
 *   3. retry schedule — if a retry is due, consumes one retry attempt,
 *      starts a fresh session and returns to the failed stage
 *      (#HQ_APP_STATE_NETWORK — also after a provisioning failure, since the
 *      provisioning adapter is owned by the network stage — / #HQ_APP_STATE_TLS
 *      / #HQ_APP_STATE_SYNC).
 *
 * @return #HQ_APP_STATE_OK on a normal poll (including a fired retry),
 *         #HQ_APP_STATE_ERR_WATCHDOG when this poll detected a watchdog
 *         expiry,
 *         #HQ_APP_STATE_ERR_NOT_INITIALIZED before init.
 */
hq_app_state_status_t hq_app_state_poll(void);

/**
 * @brief hq_app_state_poll() with an explicit clock value (host tests).
 *
 * @param[in] now_ms The current time in milliseconds.
 * @return See hq_app_state_poll().
 */
hq_app_state_status_t hq_app_state_poll_at(uint32_t now_ms);

/* --------------------------------------------------------------------- */
/* State queries                                                          */
/* --------------------------------------------------------------------- */

/**
 * @brief Current application state.
 *
 * @return The current state, or #HQ_APP_STATE_BOOT before init/deinit.
 */
hq_app_state_t hq_app_state_current(void);

/**
 * @brief Current session identity (generation).
 *
 * Returned so cross-context callbacks can capture the generation at arm
 * time and hand it back with hq_app_state_deliver_session().  The session is
 * bumped on every start()/RESET/retry/OTA boundary.
 *
 * @return The current session, 0 before init/deinit.
 */
uint32_t hq_app_state_session(void);

/**
 * @brief Owner of the last successful transition.
 *
 * @return The owner, or #HQ_APP_OWNER_EXTERNAL before any transition.
 */
hq_app_transition_owner_t hq_app_state_last_owner(void);

/**
 * @brief Is active operation permitted in the current state?
 *
 * @return true ONLY in #HQ_APP_STATE_ONLINE; false in every other state.
 */
bool hq_app_state_is_online(void);

/* --------------------------------------------------------------------- */
/* Retry diagnostics (tests and observability)                            */
/* --------------------------------------------------------------------- */

/** @brief Is a backoff retry currently scheduled? */
bool hq_app_state_retry_pending(void);

/** @brief Next scheduled retry delay (ms); 0 when none scheduled. */
uint32_t hq_app_state_retry_delay_ms(void);

/**
 * @brief Retry attempts already consumed in the current recovery episode.
 */
uint32_t hq_app_state_retry_attempts_used(void);

/**
 * @brief Has the retry budget been exhausted (machine parked in SAFE_OFF)?
 */
bool hq_app_state_retry_exhausted(void);

/**
 * @brief Number of stale (session-mismatched) callbacks dropped so far.
 */
uint32_t hq_app_state_stale_dropped(void);

/**
 * @brief Number of illegal (wrong state/owner) callbacks dropped so far.
 */
uint32_t hq_app_state_invalid_dropped(void);

#ifdef __cplusplus
}
#endif

#endif /* HQ_APP_STATE_H */