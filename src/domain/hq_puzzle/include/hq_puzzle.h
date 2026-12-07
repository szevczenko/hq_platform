#ifndef HQ_PUZZLE_H
#define HQ_PUZZLE_H

/**
 * @file hq_puzzle.h
 * @brief Escape-room puzzle API: C vtable, state machine and common traits.
 *
 * Reference architecture: c4_model/documentation/02-escape-room.md, sections 2
 * (firmware layers), 3 ("API `Puzzle` (poziom kodu, w C)") and 5 ("Konfiguracja
 * zagadek").  A puzzle is pure domain logic: it knows its states, its attempt
 * counter and its persistent configuration, and it knows nothing about MQTT,
 * CANopen, GPIO or time.  Physical channels and the transport are injected by
 * the profile through the vtable and through the callbacks of this header.
 *
 * Model
 * -----
 * A puzzle is a base structure (@ref hq_puzzle_t) that carries the common
 * traits - stable `id`, human readable `name`, `type`, schema version, state,
 * attempt counter, `solved` flag, solve reason, fault flag and the persistent
 * configuration - plus a pointer to an ops table (the C vtable) and an opaque
 * `impl` pointer owned by the concrete implementation:
 *
 * @code
 *   static const hq_puzzle_ops_t my_ops = {
 *           .start = my_start,
 *           .stop  = my_stop,
 *           .solve = my_solve,
 *           .read  = my_read,
 *           .write = my_write,
 *   };
 *   static const hq_puzzle_desc_t my_desc = {
 *           .id = "rfid-1", .name = "RFID reader", .type = "rfid",
 *           .schema_version = 1, .ops = &my_ops,
 *   };
 * @endcode
 *
 * The five vtable operations required by the architecture document are `start`,
 * `stop`, `solve`, `read` and `write`; the optional `reset`, `tick` and
 * `on_failsafe` hooks of the same document complete the table.  Every entry is
 * optional; a missing entry means "this puzzle has nothing to do here" and the
 * state machine still works (for example a puzzle without `start` work simply
 * transitions ARMED -> ACTIVE).
 *
 * State machine
 * -------------
 * The base implements the contract from the architecture document and enforces
 * it for every puzzle implementation:
 *
 * | state    | meaning                                                   |
 * | -------- | --------------------------------------------------------- |
 * | `INIT`   | created, configuration not applied yet                    |
 * | `ARMED`  | configured and idle; the safe state for configuration     |
 * | `ACTIVE` | started: the puzzle accepts player input                  |
 * | `SOLVED` | solved (latched), idempotent                              |
 * | `FAULT`  | configuration rejected or internal error; needs a `reset` |
 *
 * Allowed transitions (@ref hq_puzzle_transition_allowed):
 *
 * @code
 *   INIT   -> ARMED        configuration applied (hq_puzzle_apply_config)
 *   INIT   -> FAULT        configuration rejected (hq_puzzle_raise_fault)
 *   ARMED  -> ACTIVE       hq_puzzle_start()
 *   ARMED  -> FAULT        hq_puzzle_raise_fault()
 *   ACTIVE -> ARMED        hq_puzzle_stop()   (progress is preserved)
 *   ACTIVE -> SOLVED       hq_puzzle_solve()
 *   ACTIVE -> FAULT        hq_puzzle_raise_fault()
 *   SOLVED -> ARMED        hq_puzzle_reset()
 *   SOLVED -> SOLVED       hq_puzzle_solve()  (idempotent, no second event)
 *   SOLVED -> FAULT        hq_puzzle_raise_fault()
 *   FAULT  -> ARMED        hq_puzzle_reset()  (clears the fault)
 * @endcode
 *
 * Everything else is rejected with #HQ_PUZZLE_ERR_INVALID_STATE and leaves the
 * instance untouched: `INIT` cannot be started, an `ARMED` puzzle is never
 * "solved" (start it first), `ARMED -> ARMED` is not a transition, and `stop`
 * from anything but `ACTIVE` is an error rather than a silent no-op.
 *
 * Contract details taken from the architecture document:
 *
 *  - `start`: ARMED -> ACTIVE; `stop`: ACTIVE -> ARMED without losing progress
 *    (the attempt counter survives a stop/start cycle).
 *  - `solve(reason)`: idempotent; the reason is one of `player`, `gm_override`,
 *    `timeout`, `failsafe` (@ref hq_puzzle_solve_reason_t) and is latched.
 *  - `read`/`write`: named values (@ref hq_puzzle_value_t).  A configuration
 *    change through `write` is only accepted in the safe state `ARMED`.
 *  - `reset`: returns to the initial state and asks the implementation to
 *    restore the configured output state (the ops `reset` hook, or the `stop`
 *    hook when the former is absent).
 *  - `tick(now_ms)`: periodic, non-blocking work; the millisecond counter is
 *    injected by the caller, the component never reads a clock.
 *  - `on_failsafe(reason)`: applies the fail-safe / timeout policy when the
 *    game-master heartbeat is lost (02-escape-room.md, section 4) and latches
 *    `timeout`/`failsafe` on a running puzzle.
 *  - No call blocks and no call allocates memory.
 *
 * Common traits also include the events `state_changed`, `solved`,
 * `attempt` and `fault`; they are reported through the optional
 * @ref hq_puzzle_event_cb_t callback, which keeps the transport out of the
 * domain component (the profile forwards the events).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Maximum length (without the terminator) of a puzzle id. */
#define HQ_PUZZLE_ID_MAX 32

/** Maximum length (without the terminator) of a puzzle name. */
#define HQ_PUZZLE_NAME_MAX 48

/** Maximum length (without the terminator) of a string value. */
#define HQ_PUZZLE_VALUE_STRING_MAX 64

/**
 * Schema version of the persisted configuration document understood by this
 * build (and used by the puzzle descriptors shipped with it).  A document
 * written by another schema version is rejected with
 * #HQ_PUZZLE_ERR_UNSUPPORTED: never fall back silently
 * (02-escape-room.md, section 5.3).
 */
#define HQ_PUZZLE_CONFIG_SCHEMA_VERSION 1u

/** Default game-master/heartbeat timeout of a puzzle (60 s, doc section 4). */
#define HQ_PUZZLE_DEFAULT_TIMEOUT_MS 60000u

/** Default attempt limit of a puzzle. */
#define HQ_PUZZLE_DEFAULT_MAX_ATTEMPTS 3u

/** Status codes returned by the puzzle API. */
typedef enum {
	HQ_PUZZLE_OK = 0, /**< Operation succeeded. */
	HQ_PUZZLE_ERR_INVALID_ARGUMENT =
		-1, /**< A required pointer/field is invalid. */
	HQ_PUZZLE_ERR_NOT_INITIALIZED =
		-2, /**< hq_puzzle_init() was not called. */
	HQ_PUZZLE_ERR_INVALID_STATE =
		-3, /**< The transition/operation is not allowed here. */
	HQ_PUZZLE_ERR_INVALID_CONFIGURATION =
		-4, /**< The configuration document is malformed. */
	HQ_PUZZLE_ERR_UNSUPPORTED =
		-5, /**< Unknown schema version or unsupported value. */
	HQ_PUZZLE_ERR_UNKNOWN_KEY = -6, /**< Unknown value key. */
	HQ_PUZZLE_ERR_STORE = -7, /**< The injected store rejected the call. */
	HQ_PUZZLE_ERR_NOT_FOUND = -8, /**< Nothing stored for the puzzle id. */
	HQ_PUZZLE_ERR_FULL = -9, /**< The registry is full. */
	HQ_PUZZLE_ERR_DUPLICATE_ID = -10, /**< The puzzle id is already used. */
} hq_puzzle_status_t;

/**
 * Observable state of a puzzle.
 *
 * @see hq_puzzle_transition_allowed() for the allowed transitions.
 */
typedef enum {
	HQ_PUZZLE_STATE_INIT = 0, /**< Created, configuration not applied. */
	HQ_PUZZLE_STATE_ARMED = 1, /**< Configured and idle (safe state). */
	HQ_PUZZLE_STATE_ACTIVE = 2, /**< Started, accepting player input. */
	HQ_PUZZLE_STATE_SOLVED = 3, /**< Solved (latched). */
	HQ_PUZZLE_STATE_FAULT = 4, /**< Fault: bad configuration or error. */
} hq_puzzle_state_t;

/** Why a puzzle was solved (02-escape-room.md, section 3). */
typedef enum {
	HQ_PUZZLE_SOLVE_NONE = 0, /**< Not solved. */
	HQ_PUZZLE_SOLVE_PLAYER = 1, /**< Solved by the players. */
	HQ_PUZZLE_SOLVE_GM_OVERRIDE = 2, /**< Solved by the game master. */
	HQ_PUZZLE_SOLVE_TIMEOUT = 3, /**< Solved by the game-master timeout. */
	HQ_PUZZLE_SOLVE_FAILSAFE = 4, /**< Solved by the fail-safe policy. */
} hq_puzzle_solve_reason_t;

/** Fail-safe / fail-secure policy of the puzzle outputs. */
typedef enum {
	/** De-energised outputs on loss of heartbeat (unlocked). */
	HQ_PUZZLE_FAILSAFE_FAIL_SAFE = 0,
	/** Outputs keep their predefined secure state on loss of heartbeat. */
	HQ_PUZZLE_FAILSAFE_FAIL_SECURE = 1,
} hq_puzzle_failsafe_t;

/** Type of a named value exchanged through `read`/`write`. */
typedef enum {
	HQ_PUZZLE_VALUE_BOOL = 0, /**< Boolean value. */
	HQ_PUZZLE_VALUE_INT = 1, /**< Signed 32-bit integer value. */
	HQ_PUZZLE_VALUE_STRING = 2, /**< NUL terminated string value. */
} hq_puzzle_value_type_t;

/**
 * A named value (`read`/`write` payload).
 *
 * The string form is stored inline: the API never allocates memory.
 */
typedef struct {
	/** Interpretation of the union. */
	hq_puzzle_value_type_t type;
	/** Value payload; read the member selected by @ref type. */
	union {
		bool boolean; /**< Valid for #HQ_PUZZLE_VALUE_BOOL. */
		int32_t integer; /**< Valid for #HQ_PUZZLE_VALUE_INT. */
		char string[HQ_PUZZLE_VALUE_STRING_MAX]; /**< String payload. */
	} as;
} hq_puzzle_value_t;

/**
 * Persistent configuration of one puzzle instance.
 *
 * The configuration is the part of the puzzle description that comes from the
 * installation storage (NVS / file on the gateway) and not from the static
 * firmware profile; it is read at startup and validated against the static
 * list (02-escape-room.md, section 5) before the puzzle may be started.
 */
typedef struct {
	/** Version of the persisted document this instance was built from. */
	uint16_t schema_version;
	/** Game-master/heartbeat timeout in milliseconds. */
	uint32_t timeout_ms;
	/** Attempt limit reported to the game logic. */
	uint16_t max_attempts;
	/** Fail-safe policy of the puzzle outputs. */
	hq_puzzle_failsafe_t failsafe;
} hq_puzzle_config_t;

/** Events reported for a puzzle (02-escape-room.md, section 3). */
typedef enum {
	HQ_PUZZLE_EVENT_STATE_CHANGED = 0, /**< State transition happened. */
	HQ_PUZZLE_EVENT_SOLVED = 1, /**< Puzzle became solved. */
	HQ_PUZZLE_EVENT_ATTEMPT = 2, /**< One attempt was recorded. */
	HQ_PUZZLE_EVENT_FAULT = 3, /**< Puzzle entered the fault state. */
} hq_puzzle_event_t;

/** Forward declaration of the puzzle base structure. */
typedef struct hq_puzzle hq_puzzle_t;

/**
 * @brief Event callback.
 *
 * Optional; the domain component never calls anything else than this callback
 * and the vtable.  The transport (MQTT, CANopen) is layered on top by the
 * profile, which is why the callback is injected.
 *
 * @param[in,out] puzzle    Puzzle that reported the event.
 * @param[in]     event     Event kind.
 * @param[in]     user_data Value from hq_puzzle_set_event_callback().
 */
typedef void (*hq_puzzle_event_cb_t)(hq_puzzle_t *puzzle,
				     hq_puzzle_event_t event, void *user_data);

/**
 * @brief The C vtable of a puzzle implementation.
 *
 * The operations are the ones of the architecture document
 * (02-escape-room.md, section 3): `start`, `stop`, `solve`, `read`, `write`,
 * plus the optional `reset`, `tick` and `on_failsafe` hooks.  Every entry is
 * optional.  All of them are invoked by the base only after the state machine
 * allowed the operation, so an implementation never has to repeat the state
 * checks.
 */
typedef struct {
	/** Bring the puzzle from ARMED to ACTIVE (arm inputs). */
	hq_puzzle_status_t (*start)(hq_puzzle_t *puzzle);
	/** Leave ACTIVE without losing progress (disarm inputs). */
	hq_puzzle_status_t (*stop)(hq_puzzle_t *puzzle);
	/**
	 * Return to the initial state and restore the configured outputs.
	 *
	 * Called by hq_puzzle_reset(); when it is absent the base falls back to
	 * the `stop` hook, which is the documented "restore the configured
	 * output state" request.
	 */
	hq_puzzle_status_t (*reset)(hq_puzzle_t *puzzle);
	/** React to the solve event (drive the lock, report the reason). */
	hq_puzzle_status_t (*solve)(hq_puzzle_t *puzzle,
				    hq_puzzle_solve_reason_t reason);
	/** Read a named value; @p key selects the value. */
	hq_puzzle_status_t (*read)(hq_puzzle_t *puzzle, const char *key,
				   hq_puzzle_value_t *value);
	/** Write a named value; only invoked in the safe state ARMED. */
	hq_puzzle_status_t (*write)(hq_puzzle_t *puzzle, const char *key,
				    const hq_puzzle_value_t *value);
	/**
	 * Periodic processing; must neither block nor allocate memory
	 * (02-escape-room.md, section 3).
	 */
	hq_puzzle_status_t (*tick)(hq_puzzle_t *puzzle, uint32_t now_ms);
	/**
	 * Apply the fail-safe policy when the game-master heartbeat is lost
	 * (02-escape-room.md, section 4: the node requests UNLOCK).
	 */
	hq_puzzle_status_t (*on_failsafe)(hq_puzzle_t *puzzle,
					  hq_puzzle_solve_reason_t reason);
} hq_puzzle_ops_t;

/**
 * @brief Static description of a puzzle type.
 *
 * The descriptor is constant data: the "static puzzle list" of a product
 * profile is a compile-time list of descriptors (see hq_puzzle_registry.h).
 */
typedef struct {
	/** Stable puzzle id, independent of any bus address; required. */
	const char *id;
	/** Human readable name; required. */
	const char *name;
	/** Implementation type (`rfid`, `gpio_input`, ...); required. */
	const char *type;
	/** Schema version of the configuration document of this type. */
	uint16_t schema_version;
	/** Implementation vtable; may be NULL for a puzzle without work. */
	const hq_puzzle_ops_t *ops;
} hq_puzzle_desc_t;

/**
 * @brief Common traits of every puzzle.
 *
 * The caller allocates the structure (usually as the first member of the
 * concrete implementation structure) and passes it to hq_puzzle_init().  The
 * fields are private to the component: use the accessors below.
 */
struct hq_puzzle {
	/** Static description this instance was created from. */
	const hq_puzzle_desc_t *desc;
	/** Opaque implementation data, owned by the concrete puzzle. */
	void *impl;
	/** Current state of the state machine. */
	hq_puzzle_state_t state;
	/** Number of recorded attempts (survives stop/start). */
	uint16_t attempts;
	/** True from the first successful solve until the next reset. */
	bool solved;
	/** Reason of the solve (or NONE). */
	hq_puzzle_solve_reason_t solve_reason;
	/** True while the puzzle is in the fault state. */
	bool fault;
	/** Persistent configuration of this instance. */
	hq_puzzle_config_t config;
	/** Optional event callback. */
	hq_puzzle_event_cb_t event_cb;
	/** Opaque pointer passed to @ref event_cb. */
	void *event_cb_user_data;
	/** True after a successful hq_puzzle_init(). */
	bool initialized;
};

/**
 * @brief Initialise the common traits of a puzzle instance.
 *
 * Stores the descriptor pointer in the base, applies the default configuration
 * and moves the instance to #HQ_PUZZLE_STATE_INIT.  The instance is not usable
 * before its configuration was applied (hq_puzzle_apply_config()) - usually by
 * hq_puzzle_registry_load() reading the installation storage at startup.
 *
 * @param[out] puzzle Base structure of the instance; must not be NULL.
 * @param[in]  desc   Static description; must not be NULL and must carry a
 *                    non-empty id, name and type.
 * @param[in]  impl   Opaque implementation pointer; may be NULL.
 * @return #HQ_PUZZLE_OK or #HQ_PUZZLE_ERR_INVALID_ARGUMENT.
 */
hq_puzzle_status_t hq_puzzle_init(hq_puzzle_t *puzzle,
				  const hq_puzzle_desc_t *desc, void *impl);

/**
 * @brief Release the instance.
 *
 * The base keeps no resources; the call only detaches the vtable so a stale
 * instance can no longer reach its implementation.  Safe on NULL.
 */
void hq_puzzle_deinit(hq_puzzle_t *puzzle);

/**
 * @brief Register the event callback.
 *
 * The callback may be changed at any time and is not part of the puzzle state.
 */
void hq_puzzle_set_event_callback(hq_puzzle_t *puzzle,
				  hq_puzzle_event_cb_t callback,
				  void *user_data);

/**
 * @brief Apply the persistent configuration.
 *
 * Only accepted in #HQ_PUZZLE_STATE_INIT and #HQ_PUZZLE_STATE_ARMED - the safe
 * states (02-escape-room.md, section 3: "zmiana konfiguracji tylko w
 * bezpiecznym stanie").  A successful call from INIT moves the instance to
 * ARMED; a rejected configuration leaves the instance untouched and reports
 * #HQ_PUZZLE_ERR_INVALID_CONFIGURATION, or #HQ_PUZZLE_ERR_UNSUPPORTED when the
 * document version differs from the schema version of the descriptor (an
 * incompatible configuration is an error, never a silent fallback).
 *
 * @param[in,out] puzzle Instance to configure.
 * @param[in]     config Configuration to apply; must not be NULL.
 */
hq_puzzle_status_t hq_puzzle_apply_config(hq_puzzle_t *puzzle,
					  const hq_puzzle_config_t *config);

/**
 * @brief Start the puzzle: ARMED -> ACTIVE.
 *
 * Calls the vtable `start` hook (if any) and reports
 * #HQ_PUZZLE_EVENT_STATE_CHANGED.  Only allowed in #HQ_PUZZLE_STATE_ARMED.
 */
hq_puzzle_status_t hq_puzzle_start(hq_puzzle_t *puzzle);

/**
 * @brief Stop the puzzle: ACTIVE -> ARMED, without losing progress.
 *
 * The attempt counter and the solve flag are preserved.  Only allowed in
 * #HQ_PUZZLE_STATE_ACTIVE.
 */
hq_puzzle_status_t hq_puzzle_stop(hq_puzzle_t *puzzle);

/**
 * @brief Solve the puzzle: ACTIVE -> SOLVED (idempotent in SOLVED).
 *
 * The state machine and the solve flag are updated only when the vtable `solve`
 * hook succeeds, so a puzzle whose lock cannot be driven stays ACTIVE and
 * reports the error.  A second call in #HQ_PUZZLE_STATE_SOLVED returns
 * #HQ_PUZZLE_OK without invoking the hook and without a second event.
 *
 * @param[in,out] puzzle Instance to solve.
 * @param[in]     reason Why the puzzle is solved; #HQ_PUZZLE_SOLVE_NONE is
 *                       rejected.
 */
hq_puzzle_status_t hq_puzzle_solve(hq_puzzle_t *puzzle,
				   hq_puzzle_solve_reason_t reason);

/**
 * @brief Reset the puzzle to the initial state: -> ARMED.
 *
 * Clears the attempts, the solve flag, the solve reason and the fault, and asks
 * the implementation to restore the configured output state through the
 * vtable `stop` hook (02-escape-room.md, section 3).  Allowed from
 * #HQ_PUZZLE_STATE_ARMED, #HQ_PUZZLE_STATE_ACTIVE, #HQ_PUZZLE_STATE_SOLVED and
 * #HQ_PUZZLE_STATE_FAULT; an instance that was never configured
 * (#HQ_PUZZLE_STATE_INIT) has no initial state to return to and reports
 * #HQ_PUZZLE_ERR_INVALID_STATE.
 */
hq_puzzle_status_t hq_puzzle_reset(hq_puzzle_t *puzzle);

/**
 * @brief Read a named value.
 *
 * Always allowed (diagnostics) except on a non-initialised instance.  Reports
 * #HQ_PUZZLE_ERR_UNSUPPORTED when the implementation has no `read` hook.
 *
 * @param[in,out] puzzle Instance to query.
 * @param[in]     key    Value name; must not be NULL.
 * @param[out]    value  Receives the value; must not be NULL.
 */
hq_puzzle_status_t hq_puzzle_read(hq_puzzle_t *puzzle, const char *key,
				  hq_puzzle_value_t *value);

/**
 * @brief Write a named value.
 *
 * Only allowed in the safe state #HQ_PUZZLE_STATE_ARMED: `write` is a
 * configuration change, and configuration changes are rejected in ACTIVE,
 * SOLVED, FAULT and INIT.
 *
 * @param[in,out] puzzle Instance to update.
 * @param[in]     key    Value name; must not be NULL.
 * @param[in]     value  New value; must not be NULL.
 */
hq_puzzle_status_t hq_puzzle_write(hq_puzzle_t *puzzle, const char *key,
				   const hq_puzzle_value_t *value);

/**
 * @brief Record one player attempt.
 *
 * Increments the attempt counter (saturating at UINT16_MAX) and reports
 * #HQ_PUZZLE_EVENT_ATTEMPT.  Only allowed in #HQ_PUZZLE_STATE_ACTIVE: an
 * attempt cannot happen while the puzzle is armed, solved or faulted.
 */
hq_puzzle_status_t hq_puzzle_note_attempt(hq_puzzle_t *puzzle);

/**
 * @brief Periodic processing of the puzzle.
 *
 * Forwards the injected monotonic millisecond counter to the vtable `tick`
 * hook, which owns the periodic work (debouncing, timeouts) and must neither
 * block nor allocate memory (02-escape-room.md, section 3).  A puzzle without a
 * `tick` hook simply has no periodic work and reports #HQ_PUZZLE_OK.
 *
 * @param[in,out] puzzle Instance to service.
 * @param[in]     now_ms Monotonic millisecond counter of the caller.
 */
hq_puzzle_status_t hq_puzzle_tick(hq_puzzle_t *puzzle, uint32_t now_ms);

/**
 * @brief Apply the fail-safe policy of the puzzle.
 *
 * Invoked when the game-master heartbeat is lost (02-escape-room.md, section
 * 4).  The vtable `on_failsafe` hook is called first - it de-energises or
 * secures the outputs; afterwards a running puzzle (ACTIVE) is solved with
 * @p reason, which latches `timeout`/`failsafe` in the common traits.  An
 * armed or already solved puzzle keeps its state: the timeout releases the
 * lock, it does not "solve" a puzzle that is not being played.  FAULT and
 * INIT instances report #HQ_PUZZLE_ERR_INVALID_STATE.
 *
 * @param[in,out] puzzle Instance to fail safe.
 * @param[in]     reason #HQ_PUZZLE_SOLVE_TIMEOUT or #HQ_PUZZLE_SOLVE_FAILSAFE.
 */
hq_puzzle_status_t hq_puzzle_on_failsafe(hq_puzzle_t *puzzle,
					 hq_puzzle_solve_reason_t reason);

/**
 * @brief Force the puzzle into #HQ_PUZZLE_STATE_FAULT.
 *
 * Used when the persisted configuration is rejected or the implementation
 * detects an internal error: the fault is latched until hq_puzzle_reset()
 * and the puzzle refuses every other operation.  Allowed from ARMED, ACTIVE
 * and SOLVED; an INIT instance reports #HQ_PUZZLE_ERR_INVALID_STATE.
 */
hq_puzzle_status_t hq_puzzle_raise_fault(hq_puzzle_t *puzzle);

/** @brief True when @p from -> @p to is an allowed transition. */
bool hq_puzzle_transition_allowed(hq_puzzle_state_t from, hq_puzzle_state_t to);

/** @brief Stable name of a state (`"init"`, `"armed"`, ...). */
const char *hq_puzzle_state_name(hq_puzzle_state_t state);

/** @brief Stable name of a solve reason (`"player"`, `"timeout"`, ...). */
const char *hq_puzzle_solve_reason_name(hq_puzzle_solve_reason_t reason);

/** @brief Fill @p config with the documented defaults. */
void hq_puzzle_config_defaults(hq_puzzle_config_t *config);

/**
 * @brief Validate a configuration.
 *
 * @return #HQ_PUZZLE_OK, #HQ_PUZZLE_ERR_INVALID_ARGUMENT or
 *         #HQ_PUZZLE_ERR_INVALID_CONFIGURATION (a zero schema version, a zero
 *         timeout, a zero attempt limit or an unknown fail-safe policy).
 */
hq_puzzle_status_t hq_puzzle_config_validate(const hq_puzzle_config_t *config);

/**
 * @brief Parse a persisted configuration document.
 *
 * The document is a list of `key=value` lines (an optional trailing `\r` is
 * accepted) with the keys `schema_version`, `timeout_ms`, `max_attempts` and
 * `failsafe`.  Parsing starts from the defaults, so a partial document is
 * valid; an unknown key, a duplicate key or an unparsable value is rejected
 * with #HQ_PUZZLE_ERR_INVALID_CONFIGURATION - there is no silent fallback.  The
 * version carried by the document is returned in
 * hq_puzzle_config_t::schema_version and checked against the descriptor by
 * hq_puzzle_apply_config() and hq_puzzle_registry_load().
 *
 * @param[in]  data   Document bytes; must not be NULL.
 * @param[in]  length Number of bytes in @p data.
 * @param[out] config Receives the parsed configuration; must not be NULL.
 */
hq_puzzle_status_t hq_puzzle_config_parse(const char *data, size_t length,
					  hq_puzzle_config_t *config);

/**
 * @brief Format a configuration as a persisted document.
 *
 * @param[in]  config     Configuration to serialize; must not be NULL.
 * @param[out] buffer     Destination buffer; must not be NULL.
 * @param[in]  capacity   Size of @p buffer in bytes.
 * @param[out] out_length Receives the number of bytes written (without the
 *                        NUL terminator); may be NULL.
 * @return #HQ_PUZZLE_OK or #HQ_PUZZLE_ERR_INVALID_ARGUMENT when the buffer is
 *         too small or an argument is NULL.
 */
hq_puzzle_status_t hq_puzzle_config_format(const hq_puzzle_config_t *config,
					   char *buffer, size_t capacity,
					   size_t *out_length);

/** @brief Puzzle id (never NULL on an initialised instance). */
const char *hq_puzzle_get_id(const hq_puzzle_t *puzzle);

/** @brief Puzzle name (never NULL on an initialised instance). */
const char *hq_puzzle_get_name(const hq_puzzle_t *puzzle);

/** @brief Puzzle type (never NULL on an initialised instance). */
const char *hq_puzzle_get_type(const hq_puzzle_t *puzzle);

/** @brief Configuration schema version of the descriptor. */
uint16_t hq_puzzle_get_schema_version(const hq_puzzle_t *puzzle);

/** @brief Current state; #HQ_PUZZLE_STATE_INIT for NULL. */
hq_puzzle_state_t hq_puzzle_get_state(const hq_puzzle_t *puzzle);

/** @brief Current attempt counter; 0 for NULL. */
uint16_t hq_puzzle_get_attempts(const hq_puzzle_t *puzzle);

/** @brief True when the puzzle is solved. */
bool hq_puzzle_is_solved(const hq_puzzle_t *puzzle);

/** @brief Reason of the solve, or #HQ_PUZZLE_SOLVE_NONE. */
hq_puzzle_solve_reason_t hq_puzzle_get_solve_reason(const hq_puzzle_t *puzzle);

/** @brief True while the puzzle is in the fault state. */
bool hq_puzzle_is_faulted(const hq_puzzle_t *puzzle);

/** @brief The configuration of the instance; never NULL. */
const hq_puzzle_config_t *hq_puzzle_get_config(const hq_puzzle_t *puzzle);

#ifdef __cplusplus
}
#endif

#endif /* HQ_PUZZLE_H */
