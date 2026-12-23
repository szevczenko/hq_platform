/*
 * ESP OSAL timer backend lifetime tests
 *
 * Compiles the real ESP-IDF timer backend (src/core/hq_osal/esp/osal_timer_impl.c)
 * and the shared metadata lifetime protocol it sits on on the host against a
 * FreeRTOS timer test double that models the timer command queue: xTimerDelete()
 * only queues deletion, the timer service task processes it later and destroys
 * the handle - a read through a destroyed handle yields garbage - and the
 * queue capacity is bounded so a delete whose completion cannot be queued is
 * deterministic to produce. The callback the service task delivers between
 * the queued delete command and its processing must not reach the user
 * callback, a retry of such a delete must complete it without reading through
 * the destroyed handle, and contexts that cannot wait for the timer service
 * task must be rejected before anything is queued.
 *
 * The single-threaded mock cannot preempt the backend, so the interleavings
 * are simulated at the points the backend must survive: the straggler
 * callback of a deleted timer (fired while its delete command is queued but
 * unprocessed), a delete issued from a timer callback (the timer-service-task
 * view of a delete racing the dispatch), which must be rejected before
 * anything is queued, and a timer service task that acknowledges a deletion
 * late (the delete waits for the acknowledgment).
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "osal_assert.h"
#include "osal_timer.h"
#include "osal_timer_meta.h"
#include "freertos/task.h"
#include "freertos_timer_mock.h"
#include "unity.h"

#define META_POOL_SIZE OSAL_TIMER_META_POOL_SIZE

void osal_assert(const char *file, const char *function, int line,
		 const char *message)
{
	(void)file;
	(void)function;
	(void)line;
	(void)message;
	abort();
}

static volatile uint32_t s_callback_calls;
static volatile uint32_t s_other_callback_calls;

/* Counters of the callback that tries to delete its timer mid-dispatch. */
static volatile uint32_t s_racing_calls;
static volatile uint32_t s_racing_create_in_flight_results;

/* Status the callbacks that try to delete a timer report back. */
static volatile osal_status_t s_racing_delete_status;
static volatile osal_status_t s_static_self_delete_status;
static volatile uint32_t s_static_self_delete_calls;

/* The pre-allocated buffer of a static-stack timer, big enough for the
 * platform timer structure and the metadata the backend places behind it. */
static union {
	void *align;
	uint8_t bytes[OSAL_TIMER_STATIC_SIZE + 128u];
} s_static_arena;

static void timer_callback(osal_timer_id_t timer_id)
{
	(void)timer_id;
	s_callback_calls++;
}

static void other_timer_callback(osal_timer_id_t timer_id)
{
	(void)timer_id;
	s_other_callback_calls++;
}

static void racing_timer_callback(osal_timer_id_t timer_id)
{
	osal_timer_id_t replacement = NULL;

	s_racing_calls++;
	/* A delete issued from a timer callback - the timer service task
	 * itself - cannot wait for the service to complete the deletion, so
	 * it must be refused before anything is queued. */
	s_racing_delete_status = osal_timer_delete(timer_id, 0u);

	/* The pool has no free slot (the fillers and this timer take them
	 * all), so the in-flight creation fails unless the backend wrongly
	 * released a slot of the still-live timer. */
	TEST_ASSERT_EQUAL_INT(
		OSAL_ERROR,
		osal_timer_create(&replacement, "racing-replacement", 10u,
				  false, other_timer_callback, NULL, NULL, 0u));
	s_racing_create_in_flight_results++;
}

static void self_deleting_static_callback(osal_timer_id_t timer_id)
{
	s_static_self_delete_calls++;
	s_static_self_delete_status = osal_timer_delete(timer_id, 0u);
}

static osal_timer_id_t create_pool_timer(const char *name,
					  void (*callback)(osal_timer_id_t),
					  void *context)
{
	osal_timer_id_t timer_id = NULL;

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
			      osal_timer_create(&timer_id, name, 10u, false,
						callback, context, NULL, 0u));
	TEST_ASSERT_NOT_NULL(timer_id);
	return timer_id;
}

void setUp(void)
{
	s_callback_calls = 0u;
	s_other_callback_calls = 0u;
	s_racing_calls = 0u;
	s_racing_create_in_flight_results = 0u;
	s_racing_delete_status = OSAL_SUCCESS;
	s_static_self_delete_calls = 0u;
	s_static_self_delete_status = OSAL_ERROR;
}

void tearDown(void)
{
	freertos_mock_reset();
}

static void test_delete_rejects_a_straggler_callback(void)
{
	osal_timer_id_t timer_id;
	uint32_t context_value = 0u;

	timer_id = create_pool_timer("esp-timer", timer_callback,
				     &context_value);

	/* A callback that expires before the delete reaches the user callback. */
	freertos_mock_timer_fire(timer_id);
	TEST_ASSERT_EQUAL_UINT32(1u, s_callback_calls);
	TEST_ASSERT_EQUAL_PTR(&context_value,
			      osal_timer_get_context(timer_id));

	/* Room for exactly one command: the delete command queues, its
	 * completion does not, so the timer service task has not processed
	 * the delete yet. The slot is closed - a context read yields nothing
	 * - and an expiry the service task delivers in that window, the
	 * straggler a racing delete leaves behind, must not reach the user
	 * callback. */
	freertos_mock_set_pended_capacity(1u);
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_ERR_INTERNAL,
			      osal_timer_delete(timer_id, 0u));
	TEST_ASSERT_NULL(osal_timer_get_context(timer_id));
	freertos_mock_timer_fire(timer_id);
	TEST_ASSERT_EQUAL_UINT32(1u, s_callback_calls);

	/* The fire let the service task process the queued delete, so the
	 * handle is destroyed already: the retry must find the retirement
	 * without reading through it and complete the deletion. */
	freertos_mock_set_pended_capacity(SIZE_MAX);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(timer_id, 0u));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(timer_id));
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_pended_count());
	TEST_ASSERT_EQUAL_UINT32(1u, s_callback_calls);
}

static void test_straggler_does_not_dispatch_after_slot_reuse(void)
{
	osal_timer_id_t first;
	osal_timer_id_t second;
	uint32_t first_context = 0u;
	uint32_t second_context = 0u;

	first = create_pool_timer("first", timer_callback, &first_context);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(first, 0u));

	/* The freed slot is handed straight to the next timer (the pool scan
	 * is ordered): the new owner dispatches with its own callback and
	 * context, with nothing left of the deleted timer to cross over. */
	second = create_pool_timer("second", other_timer_callback,
				   &second_context);
	TEST_ASSERT_EQUAL_PTR(&second_context,
			      osal_timer_get_context(second));
	freertos_mock_timer_fire(second);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_calls);
	TEST_ASSERT_EQUAL_UINT32(1u, s_other_callback_calls);

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(second, 0u));
}

static void test_delete_from_a_timer_callback_is_rejected(void)
{
	osal_timer_id_t fillers[META_POOL_SIZE - 1u];
	osal_timer_id_t racing;
	osal_timer_id_t replacement = NULL;
	osal_timer_id_t pooled[META_POOL_SIZE];
	uint32_t context_value = 0u;

	/* Fill every pool slot except the one the racing timer takes, so the
	 * in-flight creation inside the callback has no free slot unless the
	 * backend wrongly released one. */
	for (uint32_t index = 0u; index < META_POOL_SIZE - 1u; index++) {
		fillers[index] = create_pool_timer("filler", timer_callback,
						   NULL);
	}
	racing = create_pool_timer("racing", racing_timer_callback,
				   &context_value);
	TEST_ASSERT_EQUAL_PTR(&context_value,
			      osal_timer_get_context(racing));

	/* The callback - the timer service task - tries to delete its own
	 * timer and to allocate a slot while it is in flight. */
	freertos_mock_timer_fire(racing);
	TEST_ASSERT_EQUAL_UINT32(1u, s_racing_calls);
	TEST_ASSERT_EQUAL_UINT32(1u, s_racing_create_in_flight_results);

	/* The delete was refused before anything was queued: the timer is
	 * fully alive, nothing was pended, and no slot moved. */
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_ERR_INTERNAL, s_racing_delete_status);
	TEST_ASSERT_FALSE(freertos_mock_timer_is_deleted(racing));
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_pended_count());
	TEST_ASSERT_EQUAL_PTR(&context_value,
			      osal_timer_get_context(racing));
	freertos_mock_timer_fire(racing);
	TEST_ASSERT_EQUAL_UINT32(2u, s_racing_calls);

	/* A task context completes the deletion: nothing is left pending, the
	 * handle is destroyed, and the slot it held is the replacement's. */
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(racing, 0u));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(racing));
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_pended_count());

	replacement = create_pool_timer("replacement", other_timer_callback,
					NULL);
	freertos_mock_timer_fire(replacement);
	TEST_ASSERT_EQUAL_UINT32(1u, s_other_callback_calls);

	for (uint32_t index = 0u; index < META_POOL_SIZE - 1u; index++) {
		TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
				      osal_timer_delete(fillers[index], 0u));
	}
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(replacement, 0u));

	/* No slot leaked: the full pool is allocatable again. */
	for (uint32_t index = 0u; index < META_POOL_SIZE; index++) {
		pooled[index] = create_pool_timer("post", timer_callback, NULL);
	}
	for (uint32_t index = 0u; index < META_POOL_SIZE; index++) {
		TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
				      osal_timer_delete(pooled[index], 0u));
	}
}

static void test_deleted_timers_return_their_slot_to_the_pool(void)
{
	osal_timer_id_t timer_id;

	for (uint32_t index = 0u; index < 40u; index++) {
		timer_id = create_pool_timer("esp-timer", timer_callback, NULL);
		TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
				      osal_timer_delete(timer_id, 0u));
	}
}

static void test_delete_waits_for_the_timer_service_to_acknowledge(void)
{
	osal_timer_id_t fillers[META_POOL_SIZE - 1u];
	osal_timer_id_t awaited;
	osal_timer_id_t pooled[META_POOL_SIZE];
	uint32_t index;

	for (index = 0u; index < META_POOL_SIZE - 1u; index++) {
		fillers[index] = create_pool_timer("filler", timer_callback,
						   NULL);
	}
	awaited = create_pool_timer("awaited", timer_callback, NULL);

	/* The timer service task has not picked the queued commands up yet:
	 * the teardown acknowledgment stays queued until the service task is
	 * given the CPU again, which the mock advances a tick for. */
	freertos_mock_hold_pended(true);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(awaited, 0u));
	freertos_mock_hold_pended(false);

	/* The slot was released before the call returned: the whole pool is
	 * allocatable again. */
	for (index = 0u; index < META_POOL_SIZE - 1u; index++) {
		TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
				      osal_timer_delete(fillers[index], 0u));
	}
	for (index = 0u; index < META_POOL_SIZE; index++) {
		pooled[index] = create_pool_timer("post", timer_callback, NULL);
	}
	for (index = 0u; index < META_POOL_SIZE; index++) {
		TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
				      osal_timer_delete(pooled[index], 0u));
	}
}

static void test_delete_before_the_scheduler_runs_is_rejected(void)
{
	osal_timer_id_t fillers[META_POOL_SIZE - 1u];
	osal_timer_id_t awaited;
	osal_timer_id_t replacement = NULL;
	uint32_t index;

	for (index = 0u; index < META_POOL_SIZE - 1u; index++) {
		fillers[index] = create_pool_timer("filler", timer_callback,
						   NULL);
	}
	awaited = create_pool_timer("awaited", timer_callback, NULL);

	/* Before the scheduler starts there is no timer service task that
	 * could complete a deletion, so the delete is refused before anything
	 * is queued: the timer stays alive and keeps its slot. */
	freertos_mock_set_scheduler_running(false);
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_ERR_INTERNAL,
			      osal_timer_delete(awaited, 0u));
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_pended_count());
	TEST_ASSERT_FALSE(freertos_mock_timer_is_deleted(awaited));
	freertos_mock_set_scheduler_running(true);

	/* The pool slot is still the timer's: no free slot. */
	TEST_ASSERT_EQUAL_INT(
		OSAL_ERROR,
		osal_timer_create(&replacement, "replacement", 10u, false,
				  other_timer_callback, NULL, NULL, 0u));

	/* With the scheduler running, a task context completes the
	 * deletion. */
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(awaited, 0u));
	replacement = create_pool_timer("replacement", other_timer_callback,
					NULL);
	freertos_mock_timer_fire(replacement);
	TEST_ASSERT_EQUAL_UINT32(1u, s_other_callback_calls);

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
			      osal_timer_delete(replacement, 0u));
	for (index = 0u; index < META_POOL_SIZE - 1u; index++) {
		TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
				      osal_timer_delete(fillers[index], 0u));
	}
}

/* ---------------------------------------------------------------------------
 * 6. A delete whose command was queued but not acknowledged, and one whose
 *    command could not be queued at all
 * ------------------------------------------------------------------------- */

static void test_acknowledgment_queue_failure_leaves_a_safe_retry(void)
{
	osal_timer_id_t fillers[META_POOL_SIZE - 1u];
	osal_timer_id_t victim;
	osal_timer_id_t replacement = NULL;
	osal_timer_id_t pooled[META_POOL_SIZE];
	uint32_t index;

	for (index = 0u; index < META_POOL_SIZE - 1u; index++) {
		fillers[index] = create_pool_timer("filler", timer_callback,
						   NULL);
	}
	victim = create_pool_timer("victim", timer_callback, NULL);

	/* Room for exactly one command: the delete command queues, the
	 * completion acknowledgment behind it does not. The caller learns
	 * that the deletion is not complete, and the slot stays retiring. */
	freertos_mock_set_pended_capacity(1u);
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_ERR_INTERNAL,
			      osal_timer_delete(victim, OSAL_MAX_DELAY));

	/* The delete command is queued but not processed yet: this is the
	 * window a straggler callback of the deleted timer lives in on the
	 * target. The slot is closed, and the straggler must not dispatch. */
	TEST_ASSERT_NULL(osal_timer_get_context(victim));
	freertos_mock_timer_fire(victim);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_calls);

	/* The slot stays closed for allocation: no free pool slot. */
	TEST_ASSERT_EQUAL_INT(
		OSAL_ERROR,
		osal_timer_create(&replacement, "replacement", 10u, false,
				  other_timer_callback, NULL, NULL, 0u));

	/* The fire let the service task process the queued delete, which
	 * destroys the timer handle. The slot stays retiring until the
	 * acknowledgment arrives. */
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(victim));
	TEST_ASSERT_EQUAL_INT(
		OSAL_ERROR,
		osal_timer_create(&replacement, "replacement", 10u, false,
				  other_timer_callback, NULL, NULL, 0u));

	/* Room again: the retry must find the retirement without reading
	 * through the destroyed handle - it re-queues only the missing
	 * acknowledgment and waits for the timer service task to complete
	 * the deletion. */
	freertos_mock_set_pended_capacity(SIZE_MAX);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(victim, 0u));

	for (index = 0u; index < META_POOL_SIZE - 1u; index++) {
		TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
				      osal_timer_delete(fillers[index], 0u));
	}

	/* No slot leaked: the full pool is allocatable again. */
	for (index = 0u; index < META_POOL_SIZE; index++) {
		pooled[index] = create_pool_timer("post", timer_callback,
						  NULL);
	}
	for (index = 0u; index < META_POOL_SIZE; index++) {
		TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
				      osal_timer_delete(pooled[index], 0u));
	}
}

static void test_delete_failure_without_queueing_keeps_the_timer_usable(void)
{
	osal_timer_id_t timer_id;
	uint32_t context_value = 0u;

	timer_id = create_pool_timer("unqueued", timer_callback,
				     &context_value);

	/* The command queue is full, so the delete command cannot even be
	 * queued: the call fails and the timer must stay fully usable - the
	 * slot it closed for admission reopens. */
	freertos_mock_set_pended_capacity(0u);
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_ERR_INTERNAL,
			      osal_timer_delete(timer_id, 0u));
	TEST_ASSERT_FALSE(freertos_mock_timer_is_deleted(timer_id));
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_pended_count());

	TEST_ASSERT_EQUAL_PTR(&context_value,
			      osal_timer_get_context(timer_id));
	freertos_mock_timer_fire(timer_id);
	TEST_ASSERT_EQUAL_UINT32(1u, s_callback_calls);

	/* With room in the command queue the deletion completes. */
	freertos_mock_set_pended_capacity(SIZE_MAX);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(timer_id, 0u));
	freertos_mock_timer_fire(timer_id);
	TEST_ASSERT_EQUAL_UINT32(1u, s_callback_calls);
}

/* ---------------------------------------------------------------------------
 * 7. A static-stack timer: the caller's buffer may only be reused after a
 *    completed deletion
 * ------------------------------------------------------------------------- */

static void test_static_self_delete_is_rejected_until_a_task_deletes(void)
{
	osal_timer_id_t first = NULL;
	osal_timer_id_t second = NULL;

	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_timer_create(&first, "static-self", 10u, false,
				  self_deleting_static_callback, NULL,
				  s_static_arena.bytes,
				  sizeof(s_static_arena.bytes)));

	/* The timer's own callback cannot complete the deletion, so the call
	 * is refused before anything is queued - in particular, nothing is
	 * deferred into the caller's buffer. */
	freertos_mock_timer_fire(first);
	TEST_ASSERT_EQUAL_UINT32(1u, s_static_self_delete_calls);
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_ERR_INTERNAL,
			      s_static_self_delete_status);
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_pended_count());

	/* The timer is still alive: the buffer must stay intact and the timer
	 * still dispatches. */
	freertos_mock_timer_fire(first);
	TEST_ASSERT_EQUAL_UINT32(2u, s_static_self_delete_calls);

	/* A task context completes the deletion before the call returns,
	 * which is what lets the caller reuse the buffer right away. */
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(first, 0u));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(first));

	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_timer_create(&second, "static-next", 10u, false,
				  other_timer_callback, NULL,
				  s_static_arena.bytes,
				  sizeof(s_static_arena.bytes)));
	freertos_mock_timer_fire(second);
	TEST_ASSERT_EQUAL_UINT32(1u, s_other_callback_calls);
	TEST_ASSERT_EQUAL_UINT32(2u, s_static_self_delete_calls);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(second, 0u));
}

static void test_pre_scheduler_static_delete_is_rejected(void)
{
	osal_timer_id_t first = NULL;
	osal_timer_id_t second = NULL;

	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_timer_create(&first, "static-early", 10u, false,
				  self_deleting_static_callback, NULL,
				  s_static_arena.bytes,
				  sizeof(s_static_arena.bytes)));

	/* Before the scheduler starts nothing can complete a deletion, so the
	 * delete is refused before anything is queued: no command that may
	 * outlive this call references the caller's buffer. */
	freertos_mock_set_scheduler_running(false);
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_ERR_INTERNAL,
			      osal_timer_delete(first, 0u));
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_pended_count());
	freertos_mock_set_scheduler_running(true);
	TEST_ASSERT_FALSE(freertos_mock_timer_is_deleted(first));

	/* With the scheduler running, a task context completes the deletion
	 * and the buffer is reusable right after the call returned. */
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(first, 0u));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(first));

	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_timer_create(&second, "static-next", 10u, false,
				  other_timer_callback, NULL,
				  s_static_arena.bytes,
				  sizeof(s_static_arena.bytes)));
	freertos_mock_timer_fire(second);
	TEST_ASSERT_EQUAL_UINT32(1u, s_other_callback_calls);
	TEST_ASSERT_EQUAL_UINT32(0u, s_static_self_delete_calls);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(second, 0u));
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_delete_rejects_a_straggler_callback);
	RUN_TEST(test_straggler_does_not_dispatch_after_slot_reuse);
	RUN_TEST(test_delete_from_a_timer_callback_is_rejected);
	RUN_TEST(test_deleted_timers_return_their_slot_to_the_pool);
	RUN_TEST(test_delete_waits_for_the_timer_service_to_acknowledge);
	RUN_TEST(test_delete_before_the_scheduler_runs_is_rejected);
	RUN_TEST(test_acknowledgment_queue_failure_leaves_a_safe_retry);
	RUN_TEST(test_delete_failure_without_queueing_keeps_the_timer_usable);
	RUN_TEST(test_static_self_delete_is_rejected_until_a_task_deletes);
	RUN_TEST(test_pre_scheduler_static_delete_is_rejected);
	return UNITY_END();
}