/**
 * @file hq_puzzle.c
 * @brief Common traits and state machine of the puzzle domain component.
 *
 * No I/O, no allocation, no threads: the implementation hooks are reached
 * through the ops table and the events through the optional callback injected
 * by the caller.  The state machine is the contract described in
 * c4_model/documentation/02-escape-room.md, section 3; it is enforced here once
 * so no concrete puzzle repeats it.
 */

#include "hq_puzzle.h"

#include <string.h>

/* ------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* ------------------------------------------------------------------------- */

static bool puzzle_string_valid(const char *value, size_t max_length)
{
	size_t length;

	if (value == NULL) {
		return false;
	}
	length = strlen(value);
	return length > 0 && length <= max_length;
}

static void puzzle_emit(const hq_puzzle_t *puzzle, hq_puzzle_event_t event)
{
	if (puzzle->event_cb != NULL) {
		puzzle->event_cb((hq_puzzle_t *)puzzle, event,
				 puzzle->event_cb_user_data);
	}
}

/** True when the instance exists and was initialised. */
static bool puzzle_ready(const hq_puzzle_t *puzzle)
{
	return puzzle != NULL && puzzle->initialized;
}

/**
 * Apply an allowed transition and report HQ_PUZZLE_EVENT_STATE_CHANGED.
 *
 * A disallowed transition (including every self transition) fails with
 * HQ_PUZZLE_ERR_INVALID_STATE and leaves the instance untouched.
 */
static hq_puzzle_status_t puzzle_enter(hq_puzzle_t *puzzle,
				       hq_puzzle_state_t to)
{
	if (!hq_puzzle_transition_allowed(puzzle->state, to)) {
		return HQ_PUZZLE_ERR_INVALID_STATE;
	}
	puzzle->state = to;
	puzzle_emit(puzzle, HQ_PUZZLE_EVENT_STATE_CHANGED);
	return HQ_PUZZLE_OK;
}

static const hq_puzzle_ops_t *puzzle_ops(const hq_puzzle_t *puzzle)
{
	if (puzzle->desc == NULL) {
		return NULL;
	}
	return puzzle->desc->ops;
}

/** Clear the progress that a reset discards (attempts, solve, fault). */
static void puzzle_clear_progress(hq_puzzle_t *puzzle)
{
	puzzle->attempts = 0;
	puzzle->solved = false;
	puzzle->solve_reason = HQ_PUZZLE_SOLVE_NONE;
	puzzle->fault = false;
}

/* ------------------------------------------------------------------------- */
/* Common traits                                                              */
/* ------------------------------------------------------------------------- */

hq_puzzle_status_t hq_puzzle_init(hq_puzzle_t *puzzle,
				  const hq_puzzle_desc_t *desc, void *impl)
{
	if (puzzle == NULL || desc == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	if (!puzzle_string_valid(desc->id, HQ_PUZZLE_ID_MAX) ||
	    !puzzle_string_valid(desc->name, HQ_PUZZLE_NAME_MAX) ||
	    !puzzle_string_valid(desc->type, HQ_PUZZLE_NAME_MAX)) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}

	memset(puzzle, 0, sizeof(*puzzle));
	puzzle->desc = desc;
	puzzle->impl = impl;
	puzzle->state = HQ_PUZZLE_STATE_INIT;
	puzzle->solve_reason = HQ_PUZZLE_SOLVE_NONE;
	hq_puzzle_config_defaults(&puzzle->config);
	puzzle->initialized = true;
	return HQ_PUZZLE_OK;
}

void hq_puzzle_deinit(hq_puzzle_t *puzzle)
{
	if (puzzle == NULL) {
		return;
	}
	memset(puzzle, 0, sizeof(*puzzle));
	puzzle->state = HQ_PUZZLE_STATE_INIT;
	puzzle->solve_reason = HQ_PUZZLE_SOLVE_NONE;
}

void hq_puzzle_set_event_callback(hq_puzzle_t *puzzle,
				  hq_puzzle_event_cb_t callback,
				  void *user_data)
{
	if (puzzle == NULL) {
		return;
	}
	puzzle->event_cb = callback;
	puzzle->event_cb_user_data = user_data;
}

hq_puzzle_status_t hq_puzzle_apply_config(hq_puzzle_t *puzzle,
					  const hq_puzzle_config_t *config)
{
	hq_puzzle_status_t status;

	if (puzzle == NULL || config == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	if (!puzzle_ready(puzzle)) {
		return HQ_PUZZLE_ERR_NOT_INITIALIZED;
	}
	if (puzzle->state != HQ_PUZZLE_STATE_INIT &&
	    puzzle->state != HQ_PUZZLE_STATE_ARMED) {
		return HQ_PUZZLE_ERR_INVALID_STATE;
	}

	status = hq_puzzle_config_validate(config);
	if (status != HQ_PUZZLE_OK) {
		return status;
	}
	if (puzzle->desc != NULL &&
	    config->schema_version != puzzle->desc->schema_version) {
		/* A document of another version is not usable by this build. */
		return HQ_PUZZLE_ERR_UNSUPPORTED;
	}

	puzzle->config = *config;
	if (puzzle->state == HQ_PUZZLE_STATE_INIT) {
		return puzzle_enter(puzzle, HQ_PUZZLE_STATE_ARMED);
	}
	return HQ_PUZZLE_OK;
}

/* ------------------------------------------------------------------------- */
/* Lifecycle (the five vtable operations)                                     */
/* ------------------------------------------------------------------------- */

hq_puzzle_status_t hq_puzzle_start(hq_puzzle_t *puzzle)
{
	const hq_puzzle_ops_t *ops;
	hq_puzzle_status_t status;

	if (!puzzle_ready(puzzle)) {
		return HQ_PUZZLE_ERR_NOT_INITIALIZED;
	}
	if (puzzle->state != HQ_PUZZLE_STATE_ARMED) {
		return HQ_PUZZLE_ERR_INVALID_STATE;
	}

	ops = puzzle_ops(puzzle);
	if (ops != NULL && ops->start != NULL) {
		status = ops->start(puzzle);
		if (status != HQ_PUZZLE_OK) {
			return status;
		}
	}
	return puzzle_enter(puzzle, HQ_PUZZLE_STATE_ACTIVE);
}

hq_puzzle_status_t hq_puzzle_stop(hq_puzzle_t *puzzle)
{
	const hq_puzzle_ops_t *ops;
	hq_puzzle_status_t status;

	if (!puzzle_ready(puzzle)) {
		return HQ_PUZZLE_ERR_NOT_INITIALIZED;
	}
	if (puzzle->state != HQ_PUZZLE_STATE_ACTIVE) {
		return HQ_PUZZLE_ERR_INVALID_STATE;
	}

	ops = puzzle_ops(puzzle);
	if (ops != NULL && ops->stop != NULL) {
		status = ops->stop(puzzle);
		if (status != HQ_PUZZLE_OK) {
			return status;
		}
	}
	return puzzle_enter(puzzle, HQ_PUZZLE_STATE_ARMED);
}

hq_puzzle_status_t hq_puzzle_solve(hq_puzzle_t *puzzle,
				   hq_puzzle_solve_reason_t reason)
{
	const hq_puzzle_ops_t *ops;
	hq_puzzle_status_t status;

	if (!puzzle_ready(puzzle)) {
		return HQ_PUZZLE_ERR_NOT_INITIALIZED;
	}
	/* Idempotent: a solved puzzle stays solved and keeps its first reason. */
	if (puzzle->state == HQ_PUZZLE_STATE_SOLVED) {
		return HQ_PUZZLE_OK;
	}
	if (puzzle->state != HQ_PUZZLE_STATE_ACTIVE) {
		return HQ_PUZZLE_ERR_INVALID_STATE;
	}
	if (reason == HQ_PUZZLE_SOLVE_NONE) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}

	ops = puzzle_ops(puzzle);
	if (ops != NULL && ops->solve != NULL) {
		status = ops->solve(puzzle, reason);
		if (status != HQ_PUZZLE_OK) {
			return status;
		}
	}

	puzzle->solved = true;
	puzzle->solve_reason = reason;
	status = puzzle_enter(puzzle, HQ_PUZZLE_STATE_SOLVED);
	if (status == HQ_PUZZLE_OK) {
		puzzle_emit(puzzle, HQ_PUZZLE_EVENT_SOLVED);
	}
	return status;
}

hq_puzzle_status_t hq_puzzle_reset(hq_puzzle_t *puzzle)
{
	const hq_puzzle_ops_t *ops;
	hq_puzzle_status_t status;

	if (!puzzle_ready(puzzle)) {
		return HQ_PUZZLE_ERR_NOT_INITIALIZED;
	}
	if (puzzle->state == HQ_PUZZLE_STATE_INIT) {
		/* Nothing was ever configured: there is no initial state yet. */
		return HQ_PUZZLE_ERR_INVALID_STATE;
	}

	/*
	 * Ask the implementation to restore the configured output state: the
	 * dedicated `reset` hook when it exists, the `stop` hook otherwise.
	 */
	ops = puzzle_ops(puzzle);
	if (ops != NULL && ops->reset != NULL) {
		status = ops->reset(puzzle);
		if (status != HQ_PUZZLE_OK) {
			return status;
		}
	} else if (ops != NULL && ops->stop != NULL) {
		status = ops->stop(puzzle);
		if (status != HQ_PUZZLE_OK) {
			return status;
		}
	}

	puzzle_clear_progress(puzzle);
	if (puzzle->state == HQ_PUZZLE_STATE_ARMED) {
		return HQ_PUZZLE_OK;
	}
	return puzzle_enter(puzzle, HQ_PUZZLE_STATE_ARMED);
}

hq_puzzle_status_t hq_puzzle_read(hq_puzzle_t *puzzle, const char *key,
				  hq_puzzle_value_t *value)
{
	const hq_puzzle_ops_t *ops;

	if (puzzle == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	if (!puzzle->initialized) {
		return HQ_PUZZLE_ERR_NOT_INITIALIZED;
	}
	if (key == NULL || value == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}

	ops = puzzle_ops(puzzle);
	if (ops == NULL || ops->read == NULL) {
		return HQ_PUZZLE_ERR_UNSUPPORTED;
	}
	return ops->read(puzzle, key, value);
}

hq_puzzle_status_t hq_puzzle_write(hq_puzzle_t *puzzle, const char *key,
				   const hq_puzzle_value_t *value)
{
	const hq_puzzle_ops_t *ops;

	if (puzzle == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	if (!puzzle->initialized) {
		return HQ_PUZZLE_ERR_NOT_INITIALIZED;
	}
	if (key == NULL || value == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	if (puzzle->state != HQ_PUZZLE_STATE_ARMED) {
		return HQ_PUZZLE_ERR_INVALID_STATE;
	}

	ops = puzzle_ops(puzzle);
	if (ops == NULL || ops->write == NULL) {
		return HQ_PUZZLE_ERR_UNSUPPORTED;
	}
	return ops->write(puzzle, key, value);
}

/* ------------------------------------------------------------------------- */
/* Attempts, faults and the transition table                                  */
/* ------------------------------------------------------------------------- */

hq_puzzle_status_t hq_puzzle_note_attempt(hq_puzzle_t *puzzle)
{
	if (!puzzle_ready(puzzle)) {
		return HQ_PUZZLE_ERR_NOT_INITIALIZED;
	}
	if (puzzle->state != HQ_PUZZLE_STATE_ACTIVE) {
		return HQ_PUZZLE_ERR_INVALID_STATE;
	}
	if (puzzle->attempts < UINT16_MAX) {
		puzzle->attempts++;
	}
	puzzle_emit(puzzle, HQ_PUZZLE_EVENT_ATTEMPT);
	return HQ_PUZZLE_OK;
}

hq_puzzle_status_t hq_puzzle_tick(hq_puzzle_t *puzzle, uint32_t now_ms)
{
	const hq_puzzle_ops_t *ops;

	if (!puzzle_ready(puzzle)) {
		return HQ_PUZZLE_ERR_NOT_INITIALIZED;
	}

	ops = puzzle_ops(puzzle);
	if (ops == NULL || ops->tick == NULL) {
		/* No periodic work in this implementation. */
		return HQ_PUZZLE_OK;
	}
	return ops->tick(puzzle, now_ms);
}

hq_puzzle_status_t hq_puzzle_on_failsafe(hq_puzzle_t *puzzle,
					 hq_puzzle_solve_reason_t reason)
{
	const hq_puzzle_ops_t *ops;
	hq_puzzle_status_t status;

	if (!puzzle_ready(puzzle)) {
		return HQ_PUZZLE_ERR_NOT_INITIALIZED;
	}
	if (reason != HQ_PUZZLE_SOLVE_TIMEOUT &&
	    reason != HQ_PUZZLE_SOLVE_FAILSAFE) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	if (puzzle->state == HQ_PUZZLE_STATE_INIT ||
	    puzzle->state == HQ_PUZZLE_STATE_FAULT) {
		return HQ_PUZZLE_ERR_INVALID_STATE;
	}

	/*
	 * The hook owns the electrical side (de-energise the outputs or keep the
	 * secure state); the base latches the reason in the common traits.
	 */
	ops = puzzle_ops(puzzle);
	if (ops != NULL && ops->on_failsafe != NULL) {
		status = ops->on_failsafe(puzzle, reason);
		if (status != HQ_PUZZLE_OK) {
			return status;
		}
	}

	if (puzzle->state == HQ_PUZZLE_STATE_ACTIVE) {
		return hq_puzzle_solve(puzzle, reason);
	}
	return HQ_PUZZLE_OK;
}

hq_puzzle_status_t hq_puzzle_raise_fault(hq_puzzle_t *puzzle)
{
	hq_puzzle_status_t status;

	if (!puzzle_ready(puzzle)) {
		return HQ_PUZZLE_ERR_NOT_INITIALIZED;
	}
	if (puzzle->state == HQ_PUZZLE_STATE_FAULT) {
		return HQ_PUZZLE_OK;
	}

	puzzle->fault = true;
	status = puzzle_enter(puzzle, HQ_PUZZLE_STATE_FAULT);
	if (status == HQ_PUZZLE_OK) {
		puzzle_emit(puzzle, HQ_PUZZLE_EVENT_FAULT);
	}
	return status;
}

bool hq_puzzle_transition_allowed(hq_puzzle_state_t from, hq_puzzle_state_t to)
{
	switch (from) {
	case HQ_PUZZLE_STATE_INIT:
		return to == HQ_PUZZLE_STATE_ARMED ||
		       to == HQ_PUZZLE_STATE_FAULT;
	case HQ_PUZZLE_STATE_ARMED:
		return to == HQ_PUZZLE_STATE_ACTIVE ||
		       to == HQ_PUZZLE_STATE_FAULT;
	case HQ_PUZZLE_STATE_ACTIVE:
		return to == HQ_PUZZLE_STATE_ARMED ||
		       to == HQ_PUZZLE_STATE_SOLVED ||
		       to == HQ_PUZZLE_STATE_FAULT;
	case HQ_PUZZLE_STATE_SOLVED:
		/* SOLVED -> SOLVED keeps hq_puzzle_solve() idempotent. */
		return to == HQ_PUZZLE_STATE_ARMED ||
		       to == HQ_PUZZLE_STATE_SOLVED ||
		       to == HQ_PUZZLE_STATE_FAULT;
	case HQ_PUZZLE_STATE_FAULT:
		return to == HQ_PUZZLE_STATE_ARMED;
	}
	return false;
}

const char *hq_puzzle_state_name(hq_puzzle_state_t state)
{
	switch (state) {
	case HQ_PUZZLE_STATE_INIT:
		return "init";
	case HQ_PUZZLE_STATE_ARMED:
		return "armed";
	case HQ_PUZZLE_STATE_ACTIVE:
		return "active";
	case HQ_PUZZLE_STATE_SOLVED:
		return "solved";
	case HQ_PUZZLE_STATE_FAULT:
		return "fault";
	}
	return "unknown";
}

const char *hq_puzzle_solve_reason_name(hq_puzzle_solve_reason_t reason)
{
	switch (reason) {
	case HQ_PUZZLE_SOLVE_NONE:
		return "none";
	case HQ_PUZZLE_SOLVE_PLAYER:
		return "player";
	case HQ_PUZZLE_SOLVE_GM_OVERRIDE:
		return "gm_override";
	case HQ_PUZZLE_SOLVE_TIMEOUT:
		return "timeout";
	case HQ_PUZZLE_SOLVE_FAILSAFE:
		return "failsafe";
	}
	return "unknown";
}

/* ------------------------------------------------------------------------- */
/* Accessors                                                                  */
/* ------------------------------------------------------------------------- */

const char *hq_puzzle_get_id(const hq_puzzle_t *puzzle)
{
	if (puzzle == NULL || puzzle->desc == NULL) {
		return "";
	}
	return puzzle->desc->id;
}

const char *hq_puzzle_get_name(const hq_puzzle_t *puzzle)
{
	if (puzzle == NULL || puzzle->desc == NULL) {
		return "";
	}
	return puzzle->desc->name;
}

const char *hq_puzzle_get_type(const hq_puzzle_t *puzzle)
{
	if (puzzle == NULL || puzzle->desc == NULL) {
		return "";
	}
	return puzzle->desc->type;
}

uint16_t hq_puzzle_get_schema_version(const hq_puzzle_t *puzzle)
{
	if (puzzle == NULL || puzzle->desc == NULL) {
		return 0;
	}
	return puzzle->desc->schema_version;
}

hq_puzzle_state_t hq_puzzle_get_state(const hq_puzzle_t *puzzle)
{
	if (puzzle == NULL) {
		return HQ_PUZZLE_STATE_INIT;
	}
	return puzzle->state;
}

uint16_t hq_puzzle_get_attempts(const hq_puzzle_t *puzzle)
{
	if (puzzle == NULL) {
		return 0;
	}
	return puzzle->attempts;
}

bool hq_puzzle_is_solved(const hq_puzzle_t *puzzle)
{
	return puzzle != NULL && puzzle->solved;
}

hq_puzzle_solve_reason_t hq_puzzle_get_solve_reason(const hq_puzzle_t *puzzle)
{
	if (puzzle == NULL) {
		return HQ_PUZZLE_SOLVE_NONE;
	}
	return puzzle->solve_reason;
}

bool hq_puzzle_is_faulted(const hq_puzzle_t *puzzle)
{
	return puzzle != NULL && puzzle->fault;
}

const hq_puzzle_config_t *hq_puzzle_get_config(const hq_puzzle_t *puzzle)
{
	static const hq_puzzle_config_t empty = {
		.schema_version = HQ_PUZZLE_CONFIG_SCHEMA_VERSION,
		.timeout_ms = HQ_PUZZLE_DEFAULT_TIMEOUT_MS,
		.max_attempts = HQ_PUZZLE_DEFAULT_MAX_ATTEMPTS,
		.failsafe = HQ_PUZZLE_FAILSAFE_FAIL_SAFE,
	};

	if (puzzle == NULL) {
		return &empty;
	}
	return &puzzle->config;
}
