/*
 * hq_puzzle unit tests.
 *
 * The component is pure domain logic: the tests drive the state machine, the
 * vtable dispatch, the compile-time puzzle list and the startup configuration
 * loading with doubles only (a recording ops table, an in-memory store and a
 * scripted digital input).  Reference: c4_model/documentation/02-escape-room.md.
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "hq_puzzle.h"
#include "hq_puzzle_gpio_input.h"
#include "hq_puzzle_registry.h"

#include "unity.h"

/* ------------------------------------------------------------------------- */
/* Doubles                                                                    */
/* ------------------------------------------------------------------------- */

/** Records every vtable call of the recording puzzle. */
typedef struct {
	unsigned start_calls;
	unsigned stop_calls;
	unsigned reset_calls;
	unsigned solve_calls;
	unsigned read_calls;
	unsigned write_calls;
	unsigned tick_calls;
	unsigned failsafe_calls;
	hq_puzzle_solve_reason_t last_reason;
	hq_puzzle_status_t solve_result;
	bool write_enabled;
	bool has_reset_hook;
	uint32_t last_now_ms;
	char last_key[HQ_PUZZLE_VALUE_STRING_MAX];
} ops_recorder_t;

/** Records the events reported through the callback. */
typedef struct {
	unsigned state_changed;
	unsigned solved;
	unsigned attempt;
	unsigned fault;
	hq_puzzle_state_t last_state;
} event_recorder_t;

/** In-memory configuration store with one document slot per puzzle id. */
#define FAKE_STORE_SLOTS 4

typedef struct {
	char id[HQ_PUZZLE_ID_MAX + 1];
	char document[HQ_PUZZLE_CONFIG_DOC_MAX];
	size_t length;
	bool used;
} fake_store_slot_t;

typedef struct {
	fake_store_slot_t slots[FAKE_STORE_SLOTS];
	unsigned load_calls;
	unsigned save_calls;
	bool fail_load;
	bool fail_save;
} fake_store_t;

/** Scripted digital input level. */
typedef struct {
	bool level;
	unsigned reads;
} fake_input_t;

static bool fake_input_read(void *context)
{
	fake_input_t *input = (fake_input_t *)context;

	input->reads++;
	return input->level;
}

static void event_recorder_cb(hq_puzzle_t *puzzle, hq_puzzle_event_t event,
			      void *user_data)
{
	event_recorder_t *recorder = (event_recorder_t *)user_data;

	switch (event) {
	case HQ_PUZZLE_EVENT_STATE_CHANGED:
		recorder->state_changed++;
		break;
	case HQ_PUZZLE_EVENT_SOLVED:
		recorder->solved++;
		break;
	case HQ_PUZZLE_EVENT_ATTEMPT:
		recorder->attempt++;
		break;
	case HQ_PUZZLE_EVENT_FAULT:
		recorder->fault++;
		break;
	}
	recorder->last_state = hq_puzzle_get_state(puzzle);
}

static ops_recorder_t *recorder_of(hq_puzzle_t *puzzle)
{
	return (ops_recorder_t *)puzzle->impl;
}

static hq_puzzle_status_t record_start(hq_puzzle_t *puzzle)
{
	recorder_of(puzzle)->start_calls++;
	return HQ_PUZZLE_OK;
}

static hq_puzzle_status_t record_stop(hq_puzzle_t *puzzle)
{
	recorder_of(puzzle)->stop_calls++;
	return HQ_PUZZLE_OK;
}

static hq_puzzle_status_t record_reset(hq_puzzle_t *puzzle)
{
	recorder_of(puzzle)->reset_calls++;
	return HQ_PUZZLE_OK;
}

static hq_puzzle_status_t record_tick(hq_puzzle_t *puzzle, uint32_t now_ms)
{
	ops_recorder_t *recorder = recorder_of(puzzle);

	recorder->tick_calls++;
	recorder->last_now_ms = now_ms;
	return HQ_PUZZLE_OK;
}

static hq_puzzle_status_t record_failsafe(hq_puzzle_t *puzzle,
					  hq_puzzle_solve_reason_t reason)
{
	ops_recorder_t *recorder = recorder_of(puzzle);

	recorder->failsafe_calls++;
	recorder->last_reason = reason;
	return HQ_PUZZLE_OK;
}

static hq_puzzle_status_t record_solve(hq_puzzle_t *puzzle,
				       hq_puzzle_solve_reason_t reason)
{
	ops_recorder_t *recorder = recorder_of(puzzle);

	recorder->solve_calls++;
	recorder->last_reason = reason;
	return recorder->solve_result;
}

static hq_puzzle_status_t record_read(hq_puzzle_t *puzzle, const char *key,
				      hq_puzzle_value_t *value)
{
	ops_recorder_t *recorder = recorder_of(puzzle);

	recorder->read_calls++;
	memset(value, 0, sizeof(*value));
	if (strcmp(key, "attempts") == 0) {
		value->type = HQ_PUZZLE_VALUE_INT;
		value->as.integer = (int32_t)hq_puzzle_get_attempts(puzzle);
		return HQ_PUZZLE_OK;
	}
	if (strcmp(key, "state") == 0) {
		value->type = HQ_PUZZLE_VALUE_STRING;
		strncpy(value->as.string,
			hq_puzzle_state_name(hq_puzzle_get_state(puzzle)),
			HQ_PUZZLE_VALUE_STRING_MAX - 1);
		return HQ_PUZZLE_OK;
	}
	return HQ_PUZZLE_ERR_UNKNOWN_KEY;
}

static hq_puzzle_status_t record_write(hq_puzzle_t *puzzle, const char *key,
				       const hq_puzzle_value_t *value)
{
	ops_recorder_t *recorder = recorder_of(puzzle);

	recorder->write_calls++;
	recorder->write_enabled = value->as.boolean;
	strncpy(recorder->last_key, key, sizeof(recorder->last_key) - 1);
	return HQ_PUZZLE_OK;
}

static const hq_puzzle_ops_t recording_ops = {
	.start = record_start,
	.stop = record_stop,
	.solve = record_solve,
	.read = record_read,
	.write = record_write,
	.tick = record_tick,
	.on_failsafe = record_failsafe,
};

/** The recording ops plus the dedicated `reset` hook. */
static const hq_puzzle_ops_t resetting_ops = {
	.start = record_start,
	.stop = record_stop,
	.reset = record_reset,
	.solve = record_solve,
	.read = record_read,
	.write = record_write,
	.tick = record_tick,
	.on_failsafe = record_failsafe,
};

/** An ops table whose implementaton returns errors. */
static hq_puzzle_status_t failing_solve(hq_puzzle_t *puzzle,
					hq_puzzle_solve_reason_t reason)
{
	(void)puzzle;
	(void)reason;
	return HQ_PUZZLE_ERR_STORE;
}

static const hq_puzzle_ops_t failing_ops = {
	.solve = failing_solve,
};

static const hq_puzzle_desc_t recording_desc = {
	.id = "puzzle-1",
	.name = "Recording puzzle",
	.type = "recording",
	.schema_version = HQ_PUZZLE_CONFIG_SCHEMA_VERSION,
	.ops = &recording_ops,
};

static const hq_puzzle_desc_t no_ops_desc = {
	.id = "puzzle-bare",
	.name = "Bare puzzle",
	.type = "bare",
	.schema_version = HQ_PUZZLE_CONFIG_SCHEMA_VERSION,
	.ops = NULL,
};

static const hq_puzzle_desc_t failing_desc = {
	.id = "puzzle-failing",
	.name = "Failing puzzle",
	.type = "failing",
	.schema_version = HQ_PUZZLE_CONFIG_SCHEMA_VERSION,
	.ops = &failing_ops,
};

static const hq_puzzle_desc_t resetting_desc = {
	.id = "puzzle-reset",
	.name = "Resetting puzzle",
	.type = "resetting",
	.schema_version = HQ_PUZZLE_CONFIG_SCHEMA_VERSION,
	.ops = &resetting_ops,
};

/* Store double ------------------------------------------------------------ */

static fake_store_slot_t *store_slot(fake_store_t *store, const char *id)
{
	size_t index;

	for (index = 0; index < FAKE_STORE_SLOTS; index++) {
		if (store->slots[index].used &&
		    strcmp(store->slots[index].id, id) == 0) {
			return &store->slots[index];
		}
	}
	return NULL;
}

static void store_put(fake_store_t *store, const char *id, const char *text)
{
	size_t index;

	for (index = 0; index < FAKE_STORE_SLOTS; index++) {
		if (!store->slots[index].used ||
		    strcmp(store->slots[index].id, id) == 0) {
			memset(&store->slots[index], 0,
			       sizeof(store->slots[index]));
			store->slots[index].used = true;
			strncpy(store->slots[index].id, id, HQ_PUZZLE_ID_MAX);
			store->slots[index].length = strlen(text);
			memcpy(store->slots[index].document, text,
			       store->slots[index].length);
			return;
		}
	}
}

static hq_puzzle_status_t store_load(void *context, const char *puzzle_id,
				     char *buffer, size_t capacity,
				     size_t *out_length)
{
	fake_store_t *store = (fake_store_t *)context;
	fake_store_slot_t *slot;

	store->load_calls++;
	if (store->fail_load) {
		return HQ_PUZZLE_ERR_STORE;
	}
	slot = store_slot(store, puzzle_id);
	if (slot == NULL) {
		return HQ_PUZZLE_ERR_NOT_FOUND;
	}
	if (slot->length > capacity) {
		return HQ_PUZZLE_ERR_STORE;
	}
	memcpy(buffer, slot->document, slot->length);
	*out_length = slot->length;
	return HQ_PUZZLE_OK;
}

static hq_puzzle_status_t store_save(void *context, const char *puzzle_id,
				     const char *data, size_t length)
{
	fake_store_t *store = (fake_store_t *)context;
	fake_store_slot_t *slot;

	store->save_calls++;
	if (store->fail_save) {
		return HQ_PUZZLE_ERR_STORE;
	}
	slot = store_slot(store, puzzle_id);
	if (slot == NULL) {
		store_put(store, puzzle_id, "");
		slot = store_slot(store, puzzle_id);
	}
	if (slot == NULL || length >= sizeof(slot->document)) {
		return HQ_PUZZLE_ERR_STORE;
	}
	memcpy(slot->document, data, length);
	slot->document[length] = '\0';
	slot->length = length;
	return HQ_PUZZLE_OK;
}

static const hq_puzzle_store_t fake_store_iface = {
	.context = NULL, /* set per test */
	.load = store_load,
	.save = store_save,
};

/* Helpers ----------------------------------------------------------------- */

/** Build an ARMED puzzle with the recording ops. */
static void make_armed(hq_puzzle_t *puzzle, ops_recorder_t *recorder,
		       const hq_puzzle_desc_t *desc)
{
	hq_puzzle_config_t config;

	memset(recorder, 0, sizeof(*recorder));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_init(puzzle, desc, recorder));
	hq_puzzle_config_defaults(&config);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_apply_config(puzzle, &config));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(puzzle));
}

/** Build an ACTIVE puzzle with the recording ops. */
static void make_active(hq_puzzle_t *puzzle, ops_recorder_t *recorder)
{
	make_armed(puzzle, recorder, &recording_desc);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ACTIVE,
			      hq_puzzle_get_state(puzzle));
}

/* ------------------------------------------------------------------------- */
/* Tests: creation and common traits                                          */
/* ------------------------------------------------------------------------- */

static void test_init_exposes_common_traits(void)
{
	hq_puzzle_t puzzle;
	ops_recorder_t recorder;

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_init(&puzzle, &recording_desc,
					     &recorder));
	TEST_ASSERT_EQUAL_STRING("puzzle-1", hq_puzzle_get_id(&puzzle));
	TEST_ASSERT_EQUAL_STRING("Recording puzzle",
				 hq_puzzle_get_name(&puzzle));
	TEST_ASSERT_EQUAL_STRING("recording", hq_puzzle_get_type(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_CONFIG_SCHEMA_VERSION,
			      hq_puzzle_get_schema_version(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_INIT,
			      hq_puzzle_get_state(&puzzle));
	TEST_ASSERT_EQUAL_INT(0, hq_puzzle_get_attempts(&puzzle));
	TEST_ASSERT_FALSE(hq_puzzle_is_solved(&puzzle));
	TEST_ASSERT_FALSE(hq_puzzle_is_faulted(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_SOLVE_NONE,
			      hq_puzzle_get_solve_reason(&puzzle));
	TEST_ASSERT_EQUAL_UINT32(HQ_PUZZLE_DEFAULT_TIMEOUT_MS,
				 hq_puzzle_get_config(&puzzle)->timeout_ms);
	TEST_ASSERT_EQUAL_UINT32(HQ_PUZZLE_DEFAULT_MAX_ATTEMPTS,
				 hq_puzzle_get_config(&puzzle)->max_attempts);
}

static void test_init_rejects_invalid_descriptor(void)
{
	hq_puzzle_desc_t desc = recording_desc;
	hq_puzzle_t puzzle;

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_init(NULL, &recording_desc, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_init(&puzzle, NULL, NULL));

	desc.id = "";
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_init(&puzzle, &desc, NULL));
	desc.id = "a-puzzle-id-that-is-longer-than-the-supported-maximum-value";
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_init(&puzzle, &desc, NULL));

	desc = recording_desc;
	desc.name = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_init(&puzzle, &desc, NULL));

	desc = recording_desc;
	desc.type = "";
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_init(&puzzle, &desc, NULL));

	/* An uninitialised instance answers every call with an error. */
	memset(&puzzle, 0, sizeof(puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_NOT_INITIALIZED,
			      hq_puzzle_start(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_NOT_INITIALIZED,
			      hq_puzzle_stop(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_NOT_INITIALIZED,
			      hq_puzzle_solve(&puzzle, HQ_PUZZLE_SOLVE_PLAYER));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_NOT_INITIALIZED,
			      hq_puzzle_reset(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_NOT_INITIALIZED,
			      hq_puzzle_note_attempt(&puzzle));
}

/* ------------------------------------------------------------------------- */
/* Tests: state machine - allowed transitions                                 */
/* ------------------------------------------------------------------------- */

static void test_armed_start_stop_roundtrip_keeps_progress(void)
{
	hq_puzzle_t puzzle;
	ops_recorder_t recorder;

	make_active(&puzzle, &recorder);
	TEST_ASSERT_EQUAL_UINT(1, recorder.start_calls);

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_note_attempt(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_note_attempt(&puzzle));
	TEST_ASSERT_EQUAL_INT(2, hq_puzzle_get_attempts(&puzzle));

	/* stop: ACTIVE -> ARMED without losing progress */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_stop(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&puzzle));
	TEST_ASSERT_EQUAL_UINT(1, recorder.stop_calls);
	TEST_ASSERT_EQUAL_INT(2, hq_puzzle_get_attempts(&puzzle));

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ACTIVE,
			      hq_puzzle_get_state(&puzzle));
	TEST_ASSERT_EQUAL_INT(2, hq_puzzle_get_attempts(&puzzle));
}

static void test_solve_is_idempotent_and_latches_reason(void)
{
	hq_puzzle_t puzzle;
	ops_recorder_t recorder;
	event_recorder_t events;

	memset(&events, 0, sizeof(events));
	make_active(&puzzle, &recorder);
	hq_puzzle_set_event_callback(&puzzle, event_recorder_cb, &events);

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_solve(&puzzle,
					      HQ_PUZZLE_SOLVE_GM_OVERRIDE));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_SOLVED,
			      hq_puzzle_get_state(&puzzle));
	TEST_ASSERT_TRUE(hq_puzzle_is_solved(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_SOLVE_GM_OVERRIDE,
			      hq_puzzle_get_solve_reason(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_SOLVE_GM_OVERRIDE,
			      recorder.last_reason);
	TEST_ASSERT_EQUAL_UINT(1, recorder.solve_calls);
	TEST_ASSERT_EQUAL_UINT(1, events.solved);

	/* Second solve: no hook call, no second event, the reason is kept. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_solve(&puzzle,
					      HQ_PUZZLE_SOLVE_TIMEOUT));
	TEST_ASSERT_EQUAL_UINT(1, recorder.solve_calls);
	TEST_ASSERT_EQUAL_UINT(1, events.solved);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_SOLVE_GM_OVERRIDE,
			      hq_puzzle_get_solve_reason(&puzzle));
}

static void test_reset_returns_to_armed_and_clears_progress(void)
{
	hq_puzzle_t puzzle;
	ops_recorder_t recorder;
	event_recorder_t events;

	memset(&events, 0, sizeof(events));
	make_active(&puzzle, &recorder);
	hq_puzzle_set_event_callback(&puzzle, event_recorder_cb, &events);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_note_attempt(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_solve(&puzzle, HQ_PUZZLE_SOLVE_PLAYER));

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_reset(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&puzzle));
	TEST_ASSERT_EQUAL_INT(0, hq_puzzle_get_attempts(&puzzle));
	TEST_ASSERT_FALSE(hq_puzzle_is_solved(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_SOLVE_NONE,
			      hq_puzzle_get_solve_reason(&puzzle));
	/* The reset asks the implementation to restore the outputs. */
	TEST_ASSERT_EQUAL_UINT(1, recorder.stop_calls);
}

static void test_fault_is_latched_until_reset(void)
{
	hq_puzzle_t puzzle;
	ops_recorder_t recorder;
	event_recorder_t events;

	memset(&events, 0, sizeof(events));
	make_active(&puzzle, &recorder);
	hq_puzzle_set_event_callback(&puzzle, event_recorder_cb, &events);

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_raise_fault(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_FAULT,
			      hq_puzzle_get_state(&puzzle));
	TEST_ASSERT_TRUE(hq_puzzle_is_faulted(&puzzle));
	TEST_ASSERT_EQUAL_UINT(1, events.fault);

	/* Everything but reset is refused while the fault is latched. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_start(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_solve(&puzzle, HQ_PUZZLE_SOLVE_PLAYER));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_note_attempt(&puzzle));

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_reset(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&puzzle));
	TEST_ASSERT_FALSE(hq_puzzle_is_faulted(&puzzle));
}

/* ------------------------------------------------------------------------- */
/* Tests: state machine - disallowed transitions                              */
/* ------------------------------------------------------------------------- */

static void test_transition_table_lists_expected_transitions(void)
{
	/* Allowed. */
	TEST_ASSERT_TRUE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_INIT,
						      HQ_PUZZLE_STATE_ARMED));
	TEST_ASSERT_TRUE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_INIT,
						      HQ_PUZZLE_STATE_FAULT));
	TEST_ASSERT_TRUE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_ARMED,
						      HQ_PUZZLE_STATE_ACTIVE));
	TEST_ASSERT_TRUE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_ACTIVE,
						      HQ_PUZZLE_STATE_ARMED));
	TEST_ASSERT_TRUE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_ACTIVE,
						      HQ_PUZZLE_STATE_SOLVED));
	TEST_ASSERT_TRUE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_SOLVED,
						      HQ_PUZZLE_STATE_ARMED));
	TEST_ASSERT_TRUE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_SOLVED,
						      HQ_PUZZLE_STATE_SOLVED));
	TEST_ASSERT_TRUE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_FAULT,
						      HQ_PUZZLE_STATE_ARMED));

	/* Disallowed. */
	TEST_ASSERT_FALSE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_INIT,
						       HQ_PUZZLE_STATE_ACTIVE));
	TEST_ASSERT_FALSE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_INIT,
						       HQ_PUZZLE_STATE_SOLVED));
	TEST_ASSERT_FALSE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_ARMED,
						       HQ_PUZZLE_STATE_ARMED));
	TEST_ASSERT_FALSE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_ARMED,
						       HQ_PUZZLE_STATE_SOLVED));
	TEST_ASSERT_FALSE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_ACTIVE,
						       HQ_PUZZLE_STATE_INIT));
	TEST_ASSERT_FALSE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_SOLVED,
						       HQ_PUZZLE_STATE_ACTIVE));
	TEST_ASSERT_FALSE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_FAULT,
						       HQ_PUZZLE_STATE_ACTIVE));
	TEST_ASSERT_FALSE(hq_puzzle_transition_allowed(HQ_PUZZLE_STATE_FAULT,
						       HQ_PUZZLE_STATE_FAULT));

	TEST_ASSERT_EQUAL_STRING("init",
				 hq_puzzle_state_name(HQ_PUZZLE_STATE_INIT));
	TEST_ASSERT_EQUAL_STRING("armed",
				 hq_puzzle_state_name(HQ_PUZZLE_STATE_ARMED));
	TEST_ASSERT_EQUAL_STRING("active",
				 hq_puzzle_state_name(HQ_PUZZLE_STATE_ACTIVE));
	TEST_ASSERT_EQUAL_STRING("solved",
				 hq_puzzle_state_name(HQ_PUZZLE_STATE_SOLVED));
	TEST_ASSERT_EQUAL_STRING("fault",
				 hq_puzzle_state_name(HQ_PUZZLE_STATE_FAULT));
	TEST_ASSERT_EQUAL_STRING(
		"gm_override",
		hq_puzzle_solve_reason_name(HQ_PUZZLE_SOLVE_GM_OVERRIDE));
}

static void test_disallowed_transitions_are_rejected(void)
{
	hq_puzzle_t puzzle;
	ops_recorder_t recorder;
	hq_puzzle_config_t config;

	/* INIT: start, stop, solve, read/write, attempt, reset are refused. */
	memset(&recorder, 0, sizeof(recorder));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_init(&puzzle, &recording_desc,
					     &recorder));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_start(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_stop(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_solve(&puzzle, HQ_PUZZLE_SOLVE_PLAYER));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_reset(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_note_attempt(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_INIT,
			      hq_puzzle_get_state(&puzzle));
	TEST_ASSERT_EQUAL_UINT(0, recorder.start_calls);
	TEST_ASSERT_EQUAL_UINT(0, recorder.solve_calls);

	/* ARMED: an armed puzzle is never solved and cannot be stopped. */
	hq_puzzle_config_defaults(&config);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_apply_config(&puzzle, &config));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_stop(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_solve(&puzzle, HQ_PUZZLE_SOLVE_PLAYER));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_note_attempt(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&puzzle));

	/* SOLVED: no start and no second attempt without a reset. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_solve(&puzzle,
					      HQ_PUZZLE_SOLVE_TIMEOUT));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_start(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_stop(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_note_attempt(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_SOLVED,
			      hq_puzzle_get_state(&puzzle));

	/* Solving without a reason is a caller error, not a transition. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_reset(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_solve(&puzzle, HQ_PUZZLE_SOLVE_NONE));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ACTIVE,
			      hq_puzzle_get_state(&puzzle));
}

static void test_failed_solve_hook_keeps_active_state(void)
{
	hq_puzzle_t puzzle;
	hq_puzzle_config_t config;

	memset(&puzzle, 0, sizeof(puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_init(&puzzle, &failing_desc, NULL));
	hq_puzzle_config_defaults(&config);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_apply_config(&puzzle, &config));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(&puzzle));

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_STORE,
			      hq_puzzle_solve(&puzzle, HQ_PUZZLE_SOLVE_PLAYER));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ACTIVE,
			      hq_puzzle_get_state(&puzzle));
	TEST_ASSERT_FALSE(hq_puzzle_is_solved(&puzzle));
}

static void test_reset_hook_replaces_the_stop_fallback(void)
{
	hq_puzzle_t puzzle;
	ops_recorder_t recorder;

	make_armed(&puzzle, &recorder, &resetting_desc);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_solve(&puzzle, HQ_PUZZLE_SOLVE_PLAYER));

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_reset(&puzzle));
	/* The dedicated hook restores the outputs, `stop` is not used. */
	TEST_ASSERT_EQUAL_UINT(1, recorder.reset_calls);
	TEST_ASSERT_EQUAL_UINT(0, recorder.stop_calls);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&puzzle));
	TEST_ASSERT_FALSE(hq_puzzle_is_solved(&puzzle));
}

static void test_tick_forwards_the_injected_clock(void)
{
	hq_puzzle_t puzzle;
	ops_recorder_t recorder;

	make_active(&puzzle, &recorder);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_tick(&puzzle, 1234u));
	TEST_ASSERT_EQUAL_UINT(1, recorder.tick_calls);
	TEST_ASSERT_EQUAL_UINT32(1234u, recorder.last_now_ms);
	/* Ticking never changes the state of the puzzle. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ACTIVE,
			      hq_puzzle_get_state(&puzzle));

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_NOT_INITIALIZED,
			      hq_puzzle_tick(NULL, 0u));
}

static void test_failsafe_solves_a_running_puzzle_only(void)
{
	hq_puzzle_t puzzle;
	ops_recorder_t recorder;

	/* ARMED: the hook runs, the puzzle is not "solved" by the timeout. */
	make_armed(&puzzle, &recorder, &recording_desc);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_on_failsafe(&puzzle,
						    HQ_PUZZLE_SOLVE_TIMEOUT));
	TEST_ASSERT_EQUAL_UINT(1, recorder.failsafe_calls);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_SOLVE_TIMEOUT, recorder.last_reason);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&puzzle));
	TEST_ASSERT_FALSE(hq_puzzle_is_solved(&puzzle));

	/* ACTIVE: the fail-safe releases the lock and latches the reason. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_on_failsafe(&puzzle,
						    HQ_PUZZLE_SOLVE_FAILSAFE));
	TEST_ASSERT_EQUAL_UINT(2, recorder.failsafe_calls);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_SOLVED,
			      hq_puzzle_get_state(&puzzle));
	TEST_ASSERT_TRUE(hq_puzzle_is_solved(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_SOLVE_FAILSAFE,
			      hq_puzzle_get_solve_reason(&puzzle));

	/* Only the two fail-safe reasons are accepted. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_on_failsafe(&puzzle,
						    HQ_PUZZLE_SOLVE_PLAYER));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_on_failsafe(&puzzle,
						    HQ_PUZZLE_SOLVE_NONE));

	/* A latched fault is not released by the fail-safe path. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_raise_fault(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_on_failsafe(&puzzle,
						    HQ_PUZZLE_SOLVE_TIMEOUT));
}

/* ------------------------------------------------------------------------- */
/* Tests: read/write and the safe state                                       */
/* ------------------------------------------------------------------------- */

static void test_write_only_in_safe_state(void)
{
	hq_puzzle_t puzzle;
	ops_recorder_t recorder;
	hq_puzzle_value_t value = { .type = HQ_PUZZLE_VALUE_BOOL,
				    .as.boolean = true };

	make_armed(&puzzle, &recorder, &recording_desc);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_write(&puzzle, "lock_enabled", &value));
	TEST_ASSERT_EQUAL_UINT(1, recorder.write_calls);
	TEST_ASSERT_EQUAL_STRING("lock_enabled", recorder.last_key);
	TEST_ASSERT_TRUE(recorder.write_enabled);

	/* A configuration change is refused outside the safe state. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_write(&puzzle, "lock_enabled", &value));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_solve(&puzzle, HQ_PUZZLE_SOLVE_PLAYER));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_write(&puzzle, "lock_enabled", &value));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_raise_fault(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_write(&puzzle, "lock_enabled", &value));
	TEST_ASSERT_EQUAL_UINT(1, recorder.write_calls);
}

static void test_read_is_always_allowed_and_named(void)
{
	hq_puzzle_t puzzle;
	ops_recorder_t recorder;
	hq_puzzle_value_t value;

	make_active(&puzzle, &recorder);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_note_attempt(&puzzle));

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_read(&puzzle, "attempts", &value));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_VALUE_INT, value.type);
	TEST_ASSERT_EQUAL_INT(1, value.as.integer);

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_read(&puzzle, "state", &value));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_VALUE_STRING, value.type);
	TEST_ASSERT_EQUAL_STRING("active", value.as.string);

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_UNKNOWN_KEY,
			      hq_puzzle_read(&puzzle, "unknown", &value));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_read(&puzzle, NULL, &value));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_read(&puzzle, "attempts", NULL));

	/* Reading stays possible while solved and while faulted. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_solve(&puzzle, HQ_PUZZLE_SOLVE_PLAYER));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_read(&puzzle, "attempts", &value));

	/* A puzzle without a vtable reports the operation as unsupported. */
	memset(&puzzle, 0, sizeof(puzzle));
	{
		hq_puzzle_config_t config;

		TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
				      hq_puzzle_init(&puzzle, &no_ops_desc,
						     NULL));
		hq_puzzle_config_defaults(&config);
		TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
				      hq_puzzle_apply_config(&puzzle, &config));
		TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_UNSUPPORTED,
				      hq_puzzle_read(&puzzle, "attempts",
						     &value));
		TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_UNSUPPORTED,
				      hq_puzzle_write(&puzzle, "attempts",
						      &value));
		/* ... but the state machine still works. */
		TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(&puzzle));
		TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ACTIVE,
				      hq_puzzle_get_state(&puzzle));
	}
}

/* ------------------------------------------------------------------------- */
/* Tests: events and persistent configuration                                 */
/* ------------------------------------------------------------------------- */

static void test_events_report_state_attempt_solve_fault(void)
{
	hq_puzzle_t puzzle;
	ops_recorder_t recorder;
	event_recorder_t events;

	memset(&events, 0, sizeof(events));
	make_armed(&puzzle, &recorder, &recording_desc);
	/* The callback is installed after the instance was configured. */
	hq_puzzle_set_event_callback(&puzzle, event_recorder_cb, &events);
	TEST_ASSERT_EQUAL_UINT(0, events.state_changed);

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(&puzzle));
	TEST_ASSERT_EQUAL_UINT(1, events.state_changed);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ACTIVE, events.last_state);

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_note_attempt(&puzzle));
	TEST_ASSERT_EQUAL_UINT(1, events.attempt);

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_solve(&puzzle, HQ_PUZZLE_SOLVE_PLAYER));
	TEST_ASSERT_EQUAL_UINT(1, events.solved);
	TEST_ASSERT_EQUAL_UINT(2, events.state_changed);

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_raise_fault(&puzzle));
	TEST_ASSERT_EQUAL_UINT(1, events.fault);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_FAULT, events.last_state);
}

static void test_configuration_roundtrip(void)
{
	hq_puzzle_config_t config;
	hq_puzzle_config_t parsed;
	char document[HQ_PUZZLE_CONFIG_DOC_MAX];
	size_t length = 0;

	hq_puzzle_config_defaults(&config);
	TEST_ASSERT_EQUAL_UINT32(HQ_PUZZLE_CONFIG_SCHEMA_VERSION,
				 config.schema_version);
	TEST_ASSERT_EQUAL_UINT32(HQ_PUZZLE_DEFAULT_TIMEOUT_MS,
				 config.timeout_ms);
	TEST_ASSERT_EQUAL_UINT32(HQ_PUZZLE_DEFAULT_MAX_ATTEMPTS,
				 config.max_attempts);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_FAILSAFE_FAIL_SAFE, config.failsafe);

	config.timeout_ms = 60000;
	config.max_attempts = 5;
	config.failsafe = HQ_PUZZLE_FAILSAFE_FAIL_SECURE;

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_config_format(
						    &config, document,
						    sizeof(document), &length));
	TEST_ASSERT_EQUAL_UINT(strlen(document), length);
	TEST_ASSERT_NOT_NULL(strstr(document, "timeout_ms=60000"));
	TEST_ASSERT_NOT_NULL(strstr(document, "failsafe=fail_secure"));

	memset(&parsed, 0, sizeof(parsed));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_config_parse(
						    document, length, &parsed));
	TEST_ASSERT_EQUAL_UINT32(config.schema_version, parsed.schema_version);
	TEST_ASSERT_EQUAL_UINT32(config.timeout_ms, parsed.timeout_ms);
	TEST_ASSERT_EQUAL_UINT32(config.max_attempts, parsed.max_attempts);
	TEST_ASSERT_EQUAL_INT(config.failsafe, parsed.failsafe);

	/* A buffer that is too small is reported, never truncated silently. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_config_format(&config, document, 8,
						      NULL));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_config_format(NULL, document,
						      sizeof(document), NULL));
}

static void test_configuration_validation_and_parsing(void)
{
	hq_puzzle_config_t config;
	hq_puzzle_config_t parsed;

	hq_puzzle_config_defaults(&config);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_config_validate(&config));

	config.timeout_ms = 0;
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_CONFIGURATION,
			      hq_puzzle_config_validate(&config));
	config.timeout_ms = HQ_PUZZLE_DEFAULT_TIMEOUT_MS;

	config.max_attempts = 0;
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_CONFIGURATION,
			      hq_puzzle_config_validate(&config));
	config.max_attempts = HQ_PUZZLE_DEFAULT_MAX_ATTEMPTS;

	config.failsafe = (hq_puzzle_failsafe_t)42;
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_CONFIGURATION,
			      hq_puzzle_config_validate(&config));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_config_validate(NULL));

	/* A partial document keeps the documented defaults. */
	{
		const char *partial = "timeout_ms=15000\n";

		TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
				      hq_puzzle_config_parse(partial,
							     strlen(partial),
							     &parsed));
		TEST_ASSERT_EQUAL_UINT32(15000, parsed.timeout_ms);
		TEST_ASSERT_EQUAL_UINT32(HQ_PUZZLE_DEFAULT_MAX_ATTEMPTS,
					 parsed.max_attempts);
	}

	/* CRLF documents and blank lines are accepted. */
	{
		const char *crlf = "schema_version=1\r\n\r\nmax_attempts=4\r\n";

		TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
				      hq_puzzle_config_parse(crlf, strlen(crlf),
							     &parsed));
		TEST_ASSERT_EQUAL_UINT32(4, parsed.max_attempts);
	}

	/* Unknown key, duplicate key, malformed value: all rejected. */
	{
		const char *unknown_key = "timeout_ms=1\nunknown=1\n";
		const char *duplicate = "timeout_ms=1\ntimeout_ms=2\n";
		const char *malformed = "timeout_ms=abc\n";
		const char *zero = "max_attempts=0\n";
		const char *no_separator = "timeout_ms\n";

		TEST_ASSERT_EQUAL_INT(
			HQ_PUZZLE_ERR_INVALID_CONFIGURATION,
			hq_puzzle_config_parse(unknown_key, strlen(unknown_key),
					       &parsed));
		TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_CONFIGURATION,
				      hq_puzzle_config_parse(duplicate,
							     strlen(duplicate),
							     &parsed));
		TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_CONFIGURATION,
				      hq_puzzle_config_parse(malformed,
							     strlen(malformed),
							     &parsed));
		TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_CONFIGURATION,
				      hq_puzzle_config_parse(zero, strlen(zero),
							     &parsed));
		TEST_ASSERT_EQUAL_INT(
			HQ_PUZZLE_ERR_INVALID_CONFIGURATION,
			hq_puzzle_config_parse(no_separator,
					       strlen(no_separator), &parsed));
	}

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_config_parse(NULL, 0, &parsed));
}

static void test_apply_config_only_in_safe_state_and_version_checked(void)
{
	hq_puzzle_t puzzle;
	ops_recorder_t recorder;
	hq_puzzle_config_t config;

	make_active(&puzzle, &recorder);
	hq_puzzle_config_defaults(&config);
	config.timeout_ms = 1000;
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_apply_config(&puzzle, &config));
	TEST_ASSERT_EQUAL_UINT32(HQ_PUZZLE_DEFAULT_TIMEOUT_MS,
				 hq_puzzle_get_config(&puzzle)->timeout_ms);

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_stop(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_apply_config(&puzzle, &config));
	TEST_ASSERT_EQUAL_UINT32(1000,
				 hq_puzzle_get_config(&puzzle)->timeout_ms);

	/* An invalid configuration is refused, the state is unchanged. */
	config.timeout_ms = 0;
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_CONFIGURATION,
			      hq_puzzle_apply_config(&puzzle, &config));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&puzzle));

	/* A document of another schema version is incompatible. */
	config.timeout_ms = 1000;
	config.schema_version = HQ_PUZZLE_CONFIG_SCHEMA_VERSION + 1;
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_UNSUPPORTED,
			      hq_puzzle_apply_config(&puzzle, &config));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&puzzle));
}

/* ------------------------------------------------------------------------- */
/* Tests: registration (the static puzzle list)                               */
/* ------------------------------------------------------------------------- */

static void test_registry_rejects_duplicates_and_invalid_descriptors(void)
{
	static char extra_ids[HQ_PUZZLE_REGISTRY_MAX][HQ_PUZZLE_ID_MAX];
	static hq_puzzle_desc_t extra_descs[HQ_PUZZLE_REGISTRY_MAX];
	hq_puzzle_registry_t registry;
	hq_puzzle_desc_t desc = recording_desc;
	size_t index;

	hq_puzzle_registry_init(&registry);
	TEST_ASSERT_EQUAL_UINT(0, hq_puzzle_registry_count(&registry));

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_add(&registry,
						     &recording_desc));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_DUPLICATE_ID,
			      hq_puzzle_registry_add(&registry,
						     &recording_desc));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_registry_add(&registry, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_registry_add(NULL, &recording_desc));

	desc.id = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_registry_add(&registry, &desc));

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_add(&registry, &no_ops_desc));
	TEST_ASSERT_EQUAL_UINT(2, hq_puzzle_registry_count(&registry));
	TEST_ASSERT_EQUAL_STRING("puzzle-1",
				 hq_puzzle_registry_at(&registry, 0)->desc->id);
	TEST_ASSERT_EQUAL_STRING("puzzle-bare",
				 hq_puzzle_registry_at(&registry, 1)->desc->id);
	TEST_ASSERT_NULL(hq_puzzle_registry_at(&registry, 2));
	TEST_ASSERT_NOT_NULL(hq_puzzle_registry_find(&registry, "puzzle-bare"));
	TEST_ASSERT_NULL(hq_puzzle_registry_find(&registry, "absent"));

	/* The registry is a fixed-size array: filling it up fails cleanly. */
	for (index = registry.count; index < HQ_PUZZLE_REGISTRY_MAX; index++) {
		extra_ids[index][0] = 'e';
		extra_ids[index][1] = 'x';
		extra_ids[index][2] = (char)('a' + (char)index);
		extra_ids[index][3] = '\0';
		extra_descs[index] = recording_desc;
		extra_descs[index].id = extra_ids[index];
		TEST_ASSERT_EQUAL_INT(
			HQ_PUZZLE_OK,
			hq_puzzle_registry_add(&registry, &extra_descs[index]));
	}
	TEST_ASSERT_EQUAL_UINT(HQ_PUZZLE_REGISTRY_MAX,
			       hq_puzzle_registry_count(&registry));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_FULL,
			      hq_puzzle_registry_add(&registry, &failing_desc));
}

static void test_static_list_contains_the_compile_time_registration(void)
{
	hq_puzzle_registry_t *list = hq_puzzle_registry_static();
	hq_puzzle_entry_t *entry;

	TEST_ASSERT_NOT_NULL(list);
	entry = hq_puzzle_registry_find(list, HQ_PUZZLE_GPIO_INPUT_DEFAULT_ID);
	TEST_ASSERT_NOT_NULL_MESSAGE(
		entry, "the sample puzzle must be in the static puzzle list");
	TEST_ASSERT_EQUAL_STRING("gpio_input", entry->desc->type);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_CONFIG_SCHEMA_VERSION,
			      entry->desc->schema_version);
	TEST_ASSERT_NOT_NULL(entry->desc->ops);
	TEST_ASSERT_NOT_NULL(entry->desc->ops->start);
	TEST_ASSERT_NOT_NULL(entry->desc->ops->stop);
	TEST_ASSERT_NOT_NULL(entry->desc->ops->solve);
	TEST_ASSERT_NOT_NULL(entry->desc->ops->read);
	TEST_ASSERT_NOT_NULL(entry->desc->ops->write);
	TEST_ASSERT_EQUAL_PTR(&hq_puzzle_gpio_input_desc, entry->desc);
}

/* ------------------------------------------------------------------------- */
/* Tests: startup configuration loading                                       */
/* ------------------------------------------------------------------------- */

static void test_registry_load_applies_stored_configuration(void)
{
	hq_puzzle_registry_t registry;
	hq_puzzle_store_t store = fake_store_iface;
	fake_store_t storage;
	hq_puzzle_entry_t *entry;

	memset(&storage, 0, sizeof(storage));
	store.context = &storage;
	store_put(
		&storage, "puzzle-1",
		"schema_version=1\ntimeout_ms=45000\nmax_attempts=7\nfailsafe=fail_secure\n");
	store_put(&storage, "puzzle-bare", "timeout_ms=10000\n");

	hq_puzzle_registry_init(&registry);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_add(&registry,
						     &recording_desc));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_add(&registry, &no_ops_desc));

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_load(&registry, &store));
	TEST_ASSERT_EQUAL_UINT(2, storage.load_calls);

	entry = hq_puzzle_registry_find(&registry, "puzzle-1");
	TEST_ASSERT_NOT_NULL(entry);
	TEST_ASSERT_TRUE(entry->configured);
	TEST_ASSERT_FALSE(entry->fault);
	TEST_ASSERT_EQUAL_UINT32(45000, entry->config.timeout_ms);
	TEST_ASSERT_EQUAL_UINT32(7, entry->config.max_attempts);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_FAILSAFE_FAIL_SECURE,
			      entry->config.failsafe);

	/* A puzzle without a stored document keeps the defaults. */
	entry = hq_puzzle_registry_find(&registry, "puzzle-bare");
	TEST_ASSERT_TRUE(entry->configured);
	TEST_ASSERT_EQUAL_UINT32(10000, entry->config.timeout_ms);
	TEST_ASSERT_EQUAL_UINT32(HQ_PUZZLE_DEFAULT_MAX_ATTEMPTS,
				 entry->config.max_attempts);

	/* Without a store every puzzle is configured with the defaults. */
	hq_puzzle_registry_init(&registry);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_add(&registry,
						     &recording_desc));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_load(&registry, NULL));
	TEST_ASSERT_TRUE(hq_puzzle_registry_at(&registry, 0)->configured);
	TEST_ASSERT_EQUAL_UINT32(
		HQ_PUZZLE_DEFAULT_TIMEOUT_MS,
		hq_puzzle_registry_at(&registry, 0)->config.timeout_ms);
}

static void test_registry_load_rejects_broken_configuration(void)
{
	hq_puzzle_registry_t registry;
	hq_puzzle_store_t store = fake_store_iface;
	fake_store_t storage;
	hq_puzzle_entry_t *entry;
	hq_puzzle_t instance;
	ops_recorder_t recorder;

	memset(&storage, 0, sizeof(storage));
	memset(&recorder, 0, sizeof(recorder));
	store.context = &storage;

	hq_puzzle_registry_init(&registry);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_add(&registry,
						     &recording_desc));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_init(&instance, &recording_desc,
					     &recorder));

	/* A malformed document: the puzzle faults, it does not fall back. */
	store_put(&storage, "puzzle-1", "timeout_ms=nonsense\n");
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_CONFIGURATION,
			      hq_puzzle_registry_load(&registry, &store));
	entry = hq_puzzle_registry_find(&registry, "puzzle-1");
	TEST_ASSERT_FALSE(entry->configured);
	TEST_ASSERT_TRUE(entry->fault);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_CONFIGURATION,
			      hq_puzzle_registry_attach(&registry, "puzzle-1",
							&instance));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_FAULT,
			      hq_puzzle_get_state(&instance));
	TEST_ASSERT_TRUE(hq_puzzle_is_faulted(&instance));

	/* A document of an incompatible schema version is rejected as well. */
	store_put(&storage, "puzzle-1", "schema_version=2\ntimeout_ms=1000\n");
	hq_puzzle_registry_init(&registry);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_add(&registry,
						     &recording_desc));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_UNSUPPORTED,
			      hq_puzzle_registry_load(&registry, &store));
	TEST_ASSERT_TRUE(hq_puzzle_registry_at(&registry, 0)->fault);

	/* A store error keeps the entry unconfigured but does not fault it. */
	storage.fail_load = true;
	hq_puzzle_registry_init(&registry);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_add(&registry,
						     &recording_desc));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_STORE,
			      hq_puzzle_registry_load(&registry, &store));
	entry = hq_puzzle_registry_at(&registry, 0);
	TEST_ASSERT_FALSE(entry->configured);
	TEST_ASSERT_FALSE(entry->fault);
}

static void test_registry_attach_and_save(void)
{
	hq_puzzle_registry_t registry;
	hq_puzzle_store_t store = fake_store_iface;
	fake_store_t storage;
	hq_puzzle_t instance;
	ops_recorder_t recorder;
	hq_puzzle_config_t config;
	fake_store_slot_t *slot;

	memset(&storage, 0, sizeof(storage));
	memset(&recorder, 0, sizeof(recorder));
	store.context = &storage;
	store_put(&storage, "puzzle-1", "timeout_ms=20000\n");

	hq_puzzle_registry_init(&registry);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_add(&registry,
						     &recording_desc));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_add(&registry, &no_ops_desc));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_load(&registry, &store));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_init(&instance, &recording_desc,
					     &recorder));

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_attach(&registry, "puzzle-1",
							&instance));
	TEST_ASSERT_EQUAL_PTR(
		&instance,
		hq_puzzle_registry_find(&registry, "puzzle-1")->instance);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&instance));
	TEST_ASSERT_EQUAL_UINT32(20000,
				 hq_puzzle_get_config(&instance)->timeout_ms);

	/* An instance that was initialised with another id is refused. */
	TEST_ASSERT_EQUAL_INT(
		HQ_PUZZLE_ERR_INVALID_ARGUMENT,
		hq_puzzle_registry_attach(&registry, "puzzle-bare", &instance));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_NOT_FOUND,
			      hq_puzzle_registry_attach(&registry, "absent",
							&instance));

	/* Saving rewrites the document of the entry. */
	hq_puzzle_config_defaults(&config);
	config.timeout_ms = 1500;
	config.max_attempts = 9;
	config.failsafe = HQ_PUZZLE_FAILSAFE_FAIL_SECURE;
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_apply_config(&instance, &config));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_registry_save(&registry, &store,
						      "puzzle-1"));
	TEST_ASSERT_EQUAL_UINT(1, storage.save_calls);
	slot = store_slot(&storage, "puzzle-1");
	TEST_ASSERT_NOT_NULL(slot);
	TEST_ASSERT_NOT_NULL(strstr(slot->document, "timeout_ms=1500"));
	TEST_ASSERT_NOT_NULL(strstr(slot->document, "max_attempts=9"));

	/* A running puzzle refuses the configuration write. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(&instance));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_registry_save(&registry, &store,
						      "puzzle-1"));
	storage.fail_save = true;
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_stop(&instance));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_STORE,
			      hq_puzzle_registry_save(&registry, &store,
						      "puzzle-1"));
}

/* ------------------------------------------------------------------------- */
/* Tests: the sample implementation (digital input -> solved)                 */
/* ------------------------------------------------------------------------- */

static void test_gpio_input_puzzle_solves_on_active_level(void)
{
	hq_puzzle_gpio_input_t puzzle;
	hq_puzzle_gpio_input_config_t config;
	fake_input_t input = { .level = false };
	hq_puzzle_config_t persistent;
	hq_puzzle_value_t value;

	memset(&config, 0, sizeof(config));
	config.id = "gpio-input-test";
	config.read_level = fake_input_read;
	config.context = &input;
	config.active_level = true;

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_gpio_input_init(&puzzle, &config));
	TEST_ASSERT_EQUAL_STRING("gpio-input-test",
				 hq_puzzle_get_id(&puzzle.base));
	TEST_ASSERT_EQUAL_STRING("gpio_input",
				 hq_puzzle_get_type(&puzzle.base));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_INIT,
			      hq_puzzle_get_state(&puzzle.base));

	/* Sampling before the configuration is applied cannot solve. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_gpio_input_sample(&puzzle));
	TEST_ASSERT_FALSE(hq_puzzle_is_solved(&puzzle.base));

	hq_puzzle_config_defaults(&persistent);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_apply_config(
						    &puzzle.base, &persistent));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(&puzzle.base));

	/* Inactive level: still armed for input, not solved. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_gpio_input_sample(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ACTIVE,
			      hq_puzzle_get_state(&puzzle.base));
	TEST_ASSERT_EQUAL_UINT(0, hq_puzzle_gpio_input_solves(&puzzle));

	/* Active level: solved by the player. */
	input.level = true;
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_gpio_input_sample(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_SOLVED,
			      hq_puzzle_get_state(&puzzle.base));
	TEST_ASSERT_TRUE(hq_puzzle_is_solved(&puzzle.base));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_SOLVE_PLAYER,
			      hq_puzzle_get_solve_reason(&puzzle.base));
	TEST_ASSERT_EQUAL_UINT(1, hq_puzzle_gpio_input_solves(&puzzle));

	/* "solved" is readable and further samples keep the state. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_read(&puzzle.base, "solved", &value));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_VALUE_BOOL, value.type);
	TEST_ASSERT_TRUE(value.as.boolean);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_gpio_input_sample(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_SOLVED,
			      hq_puzzle_get_state(&puzzle.base));
	TEST_ASSERT_EQUAL_UINT(1, hq_puzzle_gpio_input_solves(&puzzle));

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_UNKNOWN_KEY,
			      hq_puzzle_read(&puzzle.base, "voltage", &value));
	hq_puzzle_gpio_input_deinit(&puzzle);
}

static void test_gpio_input_active_level_is_configurable_in_safe_state(void)
{
	hq_puzzle_gpio_input_t puzzle;
	hq_puzzle_gpio_input_config_t config;
	fake_input_t input = { .level = false };
	hq_puzzle_config_t persistent;
	hq_puzzle_value_t value = { .type = HQ_PUZZLE_VALUE_BOOL,
				    .as.boolean = false };

	memset(&config, 0, sizeof(config));
	config.read_level = fake_input_read;
	config.context = &input;
	config.active_level = true;

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_gpio_input_init(&puzzle, &config));
	TEST_ASSERT_EQUAL_STRING(HQ_PUZZLE_GPIO_INPUT_DEFAULT_ID,
				 hq_puzzle_get_id(&puzzle.base));
	hq_puzzle_config_defaults(&persistent);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_apply_config(
						    &puzzle.base, &persistent));

	/* active_level is a configuration value: safe state only. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_write(&puzzle.base, "active_level",
					      &value));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_read(&puzzle.base, "active_level",
					     &value));
	TEST_ASSERT_FALSE(value.as.boolean);

	/* With an active low input, the low level now solves the puzzle. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(&puzzle.base));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_STATE,
			      hq_puzzle_write(&puzzle.base, "active_level",
					      &value));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK,
			      hq_puzzle_gpio_input_sample(&puzzle));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_SOLVED,
			      hq_puzzle_get_state(&puzzle.base));

	/* A reset re-arms the instance and restarts the sample counter. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_reset(&puzzle.base));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&puzzle.base));
	TEST_ASSERT_FALSE(hq_puzzle_is_solved(&puzzle.base));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_start(&puzzle.base));
	TEST_ASSERT_EQUAL_UINT(0, hq_puzzle_gpio_input_samples(&puzzle));

	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_gpio_input_init(&puzzle, NULL));
	memset(&config, 0, sizeof(config));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_ERR_INVALID_ARGUMENT,
			      hq_puzzle_gpio_input_init(&puzzle, &config));
}

void setUp(void)
{
}

void tearDown(void)
{
}

int main(void)
{
	UNITY_BEGIN();
	/* Common traits / creation */
	RUN_TEST(test_init_exposes_common_traits);
	RUN_TEST(test_init_rejects_invalid_descriptor);
	/* Allowed transitions */
	RUN_TEST(test_armed_start_stop_roundtrip_keeps_progress);
	RUN_TEST(test_solve_is_idempotent_and_latches_reason);
	RUN_TEST(test_reset_returns_to_armed_and_clears_progress);
	RUN_TEST(test_fault_is_latched_until_reset);
	/* Disallowed transitions */
	RUN_TEST(test_transition_table_lists_expected_transitions);
	RUN_TEST(test_disallowed_transitions_are_rejected);
	RUN_TEST(test_failed_solve_hook_keeps_active_state);
	RUN_TEST(test_reset_hook_replaces_the_stop_fallback);
	RUN_TEST(test_tick_forwards_the_injected_clock);
	RUN_TEST(test_failsafe_solves_a_running_puzzle_only);
	/* read/write and the safe state */
	RUN_TEST(test_write_only_in_safe_state);
	RUN_TEST(test_read_is_always_allowed_and_named);
	/* Events and persistent configuration */
	RUN_TEST(test_events_report_state_attempt_solve_fault);
	RUN_TEST(test_configuration_roundtrip);
	RUN_TEST(test_configuration_validation_and_parsing);
	RUN_TEST(test_apply_config_only_in_safe_state_and_version_checked);
	/* Registration (static puzzle list) */
	RUN_TEST(test_registry_rejects_duplicates_and_invalid_descriptors);
	RUN_TEST(test_static_list_contains_the_compile_time_registration);
	/* Startup configuration loading */
	RUN_TEST(test_registry_load_applies_stored_configuration);
	RUN_TEST(test_registry_load_rejects_broken_configuration);
	RUN_TEST(test_registry_attach_and_save);
	/* Sample implementation */
	RUN_TEST(test_gpio_input_puzzle_solves_on_active_level);
	RUN_TEST(test_gpio_input_active_level_is_configurable_in_safe_state);
	return UNITY_END();
}
