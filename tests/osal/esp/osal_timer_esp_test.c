/*
 * ESP OSAL timer backend lifetime tests
 *
 * Compiles the real ESP-IDF timer backend (src/core/hq_osal/esp/osal_timer_impl.c)
 * and the shared metadata lifetime protocol it sits on on the host against a
 * FreeRTOS timer test double that models the timer command queue: xTimerDelete()
 * only queues deletion, the timer service task processes it later and destroys
 * the handle - a read through a destroyed handle yields garbage, and a new
 * dynamic timer may reuse its address - and the queue capacity is bounded so
 * a full command queue is deterministic to produce. The callback the service
 * task delivers between the queued delete command and its processing must not
 * reach the user callback, a delete must complete in the call that queued it
 * without returning an error, contexts that cannot wait for the timer service
 * task must be rejected before anything is queued, and a delete through a
 * reused handle must never complete the old retirement.
 *
 * The single-threaded mock cannot preempt the backend, so most interleavings
 * are simulated at the points the backend must survive: the straggler
 * callback of a deleted timer (fired while its delete command is queued but
 * unprocessed), a delete issued from a timer callback (the timer-service-task
 * view of a delete racing the dispatch), which must be rejected before
 * anything is queued, a timer service task that acknowledges a deletion late
 * (the delete waits for the acknowledgment), a new timer reusing the
 * destroyed handle address while the old slot is still retiring, and a
 * dispatch of the deleted timer that was taken before the slot and the handle
 * address were handed to its next owner.
 *
 * Two tasks deleting the same timer are run as real threads: the mock's state
 * and the critical sections of the backend are mutexes, and a park hook holds
 * the deleting task in the window between closing admission and queueing
 * xTimerDelete(). The waiting deleter then has to wait, never queue a second
 * delete command or an acknowledgment, never report success for a deletion it
 * did not queue, and take over when the first deleter could not queue the
 * command - through the slot and the generation it captured, never through
 * the handle. A yield park hook holds that waiting deleter inside its
 * resolution spin, so a third deleter can win the reopened window and the
 * destroyed handle's address can be reused before the waiter resumes: it must
 * reject the id then, without reading the reused handle. The service task can
 * also be stepped one command at a time, so the window between the processed
 * delete (the handle is destroyed) and its acknowledgment (the retirement
 * resolves) is deterministic to hit: a new timer reuses the destroyed handle
 * address while the old slot is still retiring, and the waiting deleter must
 * not be fooled into reporting the retirement of the old slot as the deletion
 * of the new timer.
 */

#define _GNU_SOURCE

#include <pthread.h>
#include <sched.h>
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
static volatile osal_status_t s_full_self_delete_status;
static volatile uint32_t s_full_self_delete_calls;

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

static void full_queue_self_deleting_callback(osal_timer_id_t timer_id)
{
	s_full_self_delete_calls++;
	s_full_self_delete_status = osal_timer_delete(timer_id, 0u);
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

/* Close a slot for admission the way the backend does: under the pool lock,
 * with the owner validated inside the same lock hold. */
static bool retire_meta(struct osal_timer_meta *meta, const void *owner,
			uint32_t *generation, bool *fresh)
{
	bool retired;

	osal_timer_meta_lock();
	retired = osal_timer_meta_retire_locked(meta, owner, generation,
						 fresh);
	osal_timer_meta_unlock();
	return retired;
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
	s_full_self_delete_calls = 0u;
	s_full_self_delete_status = OSAL_ERROR;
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

	/* Room for exactly one command: the delete command queues, the
	 * acknowledgment cannot queue behind it until the service task drained
	 * the delete. The call must still complete in itself and never return
	 * an error once the delete command was queued (I1). */
	freertos_mock_set_pended_capacity(1u);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(timer_id, 0u));
	freertos_mock_set_pended_capacity(SIZE_MAX);
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(timer_id));
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_pended_count());

	/* A straggler delivered through the destroyed handle must not reach
	 * the user callback either. */
	freertos_mock_timer_fire(timer_id);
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

static void test_acknowledgment_queue_retry_completes_in_the_same_call(void)
{
	osal_timer_id_t fillers[META_POOL_SIZE - 1u];
	osal_timer_id_t victim;
	osal_timer_id_t pooled[META_POOL_SIZE];
	uint32_t index;

	for (index = 0u; index < META_POOL_SIZE - 1u; index++) {
		fillers[index] = create_pool_timer("filler", timer_callback,
						   NULL);
	}
	victim = create_pool_timer("victim", timer_callback, NULL);

	/* Room for exactly one command: the delete command queues, the
	 * completion acknowledgment behind it does not fit until the service
	 * task drained the delete. Once xTimerDelete() succeeded the call
	 * retries internally and completes rather than reporting an error. */
	freertos_mock_set_pended_capacity(1u);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
			      osal_timer_delete(victim, OSAL_MAX_DELAY));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(victim));
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_pended_count());
	freertos_mock_set_pended_capacity(SIZE_MAX);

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

/* ---------------------------------------------------------------------------
 * 8. Deterministic regressions of the delete protocol
 * ------------------------------------------------------------------------- */

static void test_straggler_while_closing_and_queued_is_rejected(void)
{
	osal_timer_id_t timer_id;
	uint32_t context_value = 0u;
	struct osal_timer_meta *meta;
	uint32_t generation = 0u;
	bool fresh = false;

	timer_id = create_pool_timer("straggler-window", timer_callback,
				     &context_value);
	meta = (struct osal_timer_meta *)pvTimerGetTimerID(
		(TimerHandle_t)timer_id);
	TEST_ASSERT_NOT_NULL(meta);

	/* Admission closed, delete not queued yet: an expiry must not
	 * dispatch. */
	TEST_ASSERT_TRUE(retire_meta(meta, timer_id, &generation, &fresh));
	TEST_ASSERT_TRUE(fresh);
	TEST_ASSERT_NULL(osal_timer_get_context(timer_id));
	freertos_mock_timer_fire(timer_id);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_calls);

	/* Delete command queued but the service task has not processed it: the
	 * handle still names the live timer, and an expiry delivered in this
	 * window must not dispatch (the fire lets the service task process the
	 * queued delete afterwards). */
	TEST_ASSERT_TRUE(osal_timer_meta_mark_queued(meta, generation));
	TEST_ASSERT_EQUAL_INT(pdPASS,
			      xTimerDelete((TimerHandle_t)timer_id, 0u));
	freertos_mock_timer_fire(timer_id);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_calls);
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(timer_id));
	TEST_ASSERT_TRUE(osal_timer_meta_is_retiring(meta, generation));

	osal_timer_meta_reclaim(meta, generation);
	TEST_ASSERT_FALSE(osal_timer_meta_is_retiring(meta, generation));
}

static void test_reused_handle_does_not_complete_the_old_retirement(void)
{
	osal_timer_id_t old_timer;
	osal_timer_id_t new_timer;
	struct osal_timer_meta *old_meta;
	uint32_t old_context = 0u;
	uint32_t new_context = 0u;
	uint32_t generation = 0u;
	bool fresh = false;

	old_timer = create_pool_timer("old", timer_callback, &old_context);
	old_meta = (struct osal_timer_meta *)pvTimerGetTimerID(
		(TimerHandle_t)old_timer);
	TEST_ASSERT_NOT_NULL(old_meta);

	/* Retire the old timer and let the service task process its delete:
	 * the dynamic handle is destroyed, but the old retirement is still
	 * pending (its acknowledgment is owed). */
	TEST_ASSERT_TRUE(retire_meta(old_meta, old_timer, &generation, &fresh));
	TEST_ASSERT_TRUE(fresh);
	TEST_ASSERT_TRUE(osal_timer_meta_mark_queued(old_meta, generation));
	TEST_ASSERT_EQUAL_INT(pdPASS,
			      xTimerDelete((TimerHandle_t)old_timer, 0u));
	taskYIELD();
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(old_timer));
	TEST_ASSERT_TRUE(osal_timer_meta_is_retiring(old_meta, generation));

	/* The next dynamic timer reuses the destroyed handle's address. */
	new_timer = create_pool_timer("new", other_timer_callback,
				      &new_context);
	TEST_ASSERT_EQUAL_PTR(old_timer, new_timer);
	TEST_ASSERT_FALSE(freertos_mock_timer_is_deleted(new_timer));

	/* Dispatch through the reused id reaches the new owner only, never the
	 * old metadata. */
	TEST_ASSERT_EQUAL_PTR(&new_context, osal_timer_get_context(new_timer));
	freertos_mock_timer_fire(new_timer);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_calls);
	TEST_ASSERT_EQUAL_UINT32(1u, s_other_callback_calls);

	/* Deleting through the reused id deletes the live new timer: it must
	 * not complete the old retirement, and must not report success while
	 * the new timer is still alive. */
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(new_timer, 0u));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(new_timer));
	TEST_ASSERT_TRUE(osal_timer_meta_is_retiring(old_meta, generation));

	/* The old retirement still awaits its acknowledgment. */
	osal_timer_meta_reclaim(old_meta, generation);
	TEST_ASSERT_FALSE(osal_timer_meta_is_retiring(old_meta, generation));
}

static void test_reused_slot_and_handle_never_dispatch_the_old_metadata(void)
{
	osal_timer_id_t old_timer;
	osal_timer_id_t new_timer;
	struct osal_timer_meta *old_meta;
	void (*callback)(osal_timer_id_t) = NULL;
	uint32_t old_context = 0u;
	uint32_t new_context = 0u;
	uint32_t stale_generation = 0u;

	old_timer = create_pool_timer("old", timer_callback, &old_context);
	old_meta = (struct osal_timer_meta *)pvTimerGetTimerID(
		(TimerHandle_t)old_timer);
	TEST_ASSERT_NOT_NULL(old_meta);

	/* The expiry of the old timer began its dispatch and is held before it
	 * admits: it belongs to the arm of the old timer. */
	TEST_ASSERT_TRUE(osal_timer_meta_dispatch_begin(old_meta, old_timer,
							&stale_generation));

	/* A task deletes the old timer: the teardown completes, the dynamic
	 * handle is destroyed and its pool slot is released. */
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(old_timer, 0u));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(old_timer));

	/* The next dynamic timer takes the destroyed handle's address and the
	 * released slot: the paused dispatch names the same slot and the same
	 * owner address as the timer that owns them now. */
	new_timer = create_pool_timer("new", other_timer_callback,
				      &new_context);
	TEST_ASSERT_EQUAL_PTR(old_timer, new_timer);
	TEST_ASSERT_EQUAL_PTR(old_meta, pvTimerGetTimerID((TimerHandle_t)new_timer));

	/* The paused dispatch resumes: it must not dispatch the slot's new owner
	 * and must not read its metadata. */
	TEST_ASSERT_FALSE(
		osal_timer_meta_admit(old_meta, stale_generation, &callback));
	TEST_ASSERT_NULL(callback);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_calls);
	TEST_ASSERT_EQUAL_UINT32(0u, s_other_callback_calls);

	/* The new timer dispatches its own callback, with its own context. */
	TEST_ASSERT_EQUAL_PTR(&new_context, osal_timer_get_context(new_timer));
	freertos_mock_timer_fire(new_timer);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_calls);
	TEST_ASSERT_EQUAL_UINT32(1u, s_other_callback_calls);

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(new_timer, 0u));
}

static void test_self_delete_with_full_command_queue_is_rejected(void)
{
	osal_timer_id_t timer_id;

	timer_id = create_pool_timer("full-self",
				     full_queue_self_deleting_callback, NULL);

	/* The command queue is full: the callback's delete must be refused
	 * before anything is queued, and must not wait for room it could never
	 * get because only the service task (the caller) drains it. */
	freertos_mock_set_pended_capacity(0u);
	freertos_mock_timer_fire(timer_id);
	TEST_ASSERT_EQUAL_UINT32(1u, s_full_self_delete_calls);
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_ERR_INTERNAL,
			      s_full_self_delete_status);
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_pended_count());
	TEST_ASSERT_FALSE(freertos_mock_timer_is_deleted(timer_id));
	freertos_mock_set_pended_capacity(SIZE_MAX);

	/* The timer stays alive and usable. */
	freertos_mock_timer_fire(timer_id);
	TEST_ASSERT_EQUAL_UINT32(2u, s_full_self_delete_calls);
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_ERR_INTERNAL,
			      s_full_self_delete_status);

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(timer_id, 0u));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(timer_id));
}

/* ---------------------------------------------------------------------------
 * 9. Two concurrent deleters, one parked in the window between closing
 *    admission and queueing xTimerDelete()
 * ------------------------------------------------------------------------- */

struct gate {
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	bool open;
};

static void gate_init(struct gate *gate)
{
	TEST_ASSERT_EQUAL_INT(0, pthread_mutex_init(&gate->mutex, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_cond_init(&gate->cond, NULL));
	gate->open = false;
}

static void gate_wait(struct gate *gate)
{
	(void)pthread_mutex_lock(&gate->mutex);
	while (!gate->open) {
		(void)pthread_cond_wait(&gate->cond, &gate->mutex);
	}
	(void)pthread_mutex_unlock(&gate->mutex);
}

static void gate_open(struct gate *gate)
{
	(void)pthread_mutex_lock(&gate->mutex);
	gate->open = true;
	(void)pthread_cond_broadcast(&gate->cond);
	(void)pthread_mutex_unlock(&gate->mutex);
}

static void gate_destroy(struct gate *gate)
{
	(void)pthread_cond_destroy(&gate->cond);
	(void)pthread_mutex_destroy(&gate->mutex);
}

static struct gate s_park_entered;
static struct gate s_park_release;

static void park_first_delete(void *arg)
{
	(void)arg;
	gate_open(&s_park_entered);
	gate_wait(&s_park_release);
}

/** One task calling osal_timer_delete(), reporting what it returned. */
struct deleting_task {
	osal_timer_id_t timer_id;
	pthread_mutex_t mutex;
	bool done;
	osal_status_t status;
};

static void *deleting_task(void *arg)
{
	struct deleting_task *task = (struct deleting_task *)arg;
	osal_status_t status = osal_timer_delete(task->timer_id, 0u);

	(void)pthread_mutex_lock(&task->mutex);
	task->status = status;
	task->done = true;
	(void)pthread_mutex_unlock(&task->mutex);
	return NULL;
}

static bool deleting_task_done(struct deleting_task *task)
{
	bool done;

	(void)pthread_mutex_lock(&task->mutex);
	done = task->done;
	(void)pthread_mutex_unlock(&task->mutex);
	return done;
}

static void test_concurrent_deleter_takes_over_a_delete_that_was_not_queued(void)
{
	osal_timer_id_t timer_id;
	struct deleting_task first;
	struct deleting_task second;
	pthread_t first_thread;
	pthread_t second_thread;
	uint32_t context_value = 0u;

	timer_id = create_pool_timer("take-over", timer_callback,
				     &context_value);

	/* The command queue is full, so neither deleter can queue a delete
	 * command: the first one to close admission reopens the slot when its
	 * xTimerDelete() fails, and the waiting one takes the deletion over. */
	gate_init(&s_park_entered);
	gate_init(&s_park_release);
	freertos_mock_park_delete(park_first_delete, NULL);
	freertos_mock_set_pended_capacity(0u);

	first.timer_id = timer_id;
	first.done = false;
	first.status = OSAL_SUCCESS;
	TEST_ASSERT_EQUAL_INT(0, pthread_mutex_init(&first.mutex, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&first_thread, NULL,
						deleting_task, &first));
	gate_wait(&s_park_entered);

	second.timer_id = timer_id;
	second.done = false;
	second.status = OSAL_SUCCESS;
	TEST_ASSERT_EQUAL_INT(0, pthread_mutex_init(&second.mutex, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&second_thread, NULL,
						deleting_task, &second));
	while (freertos_mock_service_steps() == 0u) {
		(void)sched_yield();
	}
	TEST_ASSERT_FALSE(deleting_task_done(&second));

	gate_open(&s_park_release);
	TEST_ASSERT_EQUAL_INT(0, pthread_join(first_thread, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_join(second_thread, NULL));

	/* Neither call got a delete command queued, so neither queued an
	 * acknowledgment, and both reported the failure. */
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_ERR_INTERNAL, first.status);
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_ERR_INTERNAL, second.status);
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_delete_commands());
	TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)freertos_mock_pend_calls());
	TEST_ASSERT_FALSE(freertos_mock_timer_is_deleted(timer_id));

	/* The slot was reopened both times: the timer is alive and usable. */
	TEST_ASSERT_EQUAL_PTR(&context_value, osal_timer_get_context(timer_id));
	freertos_mock_timer_fire(timer_id);
	TEST_ASSERT_EQUAL_UINT32(1u, s_callback_calls);

	/* With room for the command the deletion completes. */
	freertos_mock_set_pended_capacity(SIZE_MAX);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(timer_id, 0u));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(timer_id));

	gate_destroy(&s_park_entered);
	gate_destroy(&s_park_release);
	(void)pthread_mutex_destroy(&first.mutex);
	(void)pthread_mutex_destroy(&second.mutex);
}

/* ---------------------------------------------------------------------------
 * 9b. A waiting deleter held in its resolution spin while a third deleter
 *     wins the reopened window and the destroyed handle's address is reused
 * ------------------------------------------------------------------------- */

static struct gate s_yield_park_entered;
static struct gate s_yield_park_release;

static void park_waiter_yield(void *arg)
{
	(void)arg;
	gate_open(&s_yield_park_entered);
	gate_wait(&s_yield_park_release);
}

static void test_waiter_rejects_a_reused_handle_after_a_third_delete(void)
{
	osal_timer_id_t timer_id;
	osal_timer_id_t replacement;
	osal_timer_id_t pooled[META_POOL_SIZE];
	struct deleting_task first;
	struct deleting_task second;
	pthread_t first_thread;
	pthread_t second_thread;
	uint32_t index;

	timer_id = create_pool_timer("reopened-window", timer_callback,
				     NULL);

	/* The first deleter parks in the window between closing admission and
	 * queueing xTimerDelete(); the command queue is full, so its command
	 * will not queue and it will reopen the slot. */
	gate_init(&s_park_entered);
	gate_init(&s_park_release);
	gate_init(&s_yield_park_entered);
	gate_init(&s_yield_park_release);
	freertos_mock_park_delete(park_first_delete, NULL);
	freertos_mock_set_pended_capacity(0u);

	first.timer_id = timer_id;
	first.done = false;
	first.status = OSAL_ERROR;
	TEST_ASSERT_EQUAL_INT(0, pthread_mutex_init(&first.mutex, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&first_thread, NULL,
						deleting_task, &first));
	gate_wait(&s_park_entered);

	/* Hold the waiting deleter inside its resolution spin, while the
	 * retirement is still closing: the reopened window is now the third
	 * deleter's to win while the waiter cannot look. The park is armed
	 * before the waiter starts, so its first yield is the one parked - the
	 * wait must not race a spin that already fell through to a tick. */
	freertos_mock_park_yield(park_waiter_yield, NULL);
	second.timer_id = timer_id;
	second.done = false;
	second.status = OSAL_ERROR;
	TEST_ASSERT_EQUAL_INT(0, pthread_mutex_init(&second.mutex, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&second_thread, NULL,
						deleting_task, &second));
	while (freertos_mock_service_steps() == 0u) {
		(void)sched_yield();
	}
	gate_wait(&s_yield_park_entered);
	TEST_ASSERT_FALSE(deleting_task_done(&second));

	/* The first deleter cannot queue its command and reopens the slot: the
	 * timer is alive again, but the waiter is held and cannot take over. */
	gate_open(&s_park_release);
	TEST_ASSERT_EQUAL_INT(0, pthread_join(first_thread, NULL));
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_ERR_INTERNAL, first.status);

	/* A third deleter - this task - wins the reopened window: it deletes
	 * the timer for real (the service task processes the delete and the
	 * slot is reclaimed), and the next dynamic timer reuses the destroyed
	 * handle's address before the waiter resumes. */
	freertos_mock_set_pended_capacity(SIZE_MAX);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(timer_id, 0u));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(timer_id));
	replacement = create_pool_timer("replacement",
					other_timer_callback, NULL);
	TEST_ASSERT_EQUAL_PTR(timer_id, replacement);

	/* The waiter resumes: the slot it captured holds another timer now, so
	 * it must reject the id without reading the reused handle - no second
	 * delete command, no dispatch of the old metadata, and no
	 * OSAL_SUCCESS for the still-alive replacement. */
	gate_open(&s_yield_park_release);
	TEST_ASSERT_EQUAL_INT(0, pthread_join(second_thread, NULL));
	TEST_ASSERT_EQUAL_INT(OSAL_ERR_INVALID_ID, second.status);
	TEST_ASSERT_EQUAL_UINT32(1u,
				 (uint32_t)freertos_mock_delete_commands());
	TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)freertos_mock_pend_calls());
	TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)freertos_mock_pended_count());

	/* The replacement is untouched: alive, dispatching its own callback,
	 * and deletable. */
	TEST_ASSERT_FALSE(freertos_mock_timer_is_deleted(replacement));
	freertos_mock_timer_fire(replacement);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_calls);
	TEST_ASSERT_EQUAL_UINT32(1u, s_other_callback_calls);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
			      osal_timer_delete(replacement, 0u));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(replacement));

	/* The slot was reclaimed exactly once: the whole pool is allocatable
	 * again. */
	for (index = 0u; index < META_POOL_SIZE; index++) {
		pooled[index] = create_pool_timer("post", timer_callback, NULL);
	}
	for (index = 0u; index < META_POOL_SIZE; index++) {
		TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
				      osal_timer_delete(pooled[index], 0u));
	}

	gate_destroy(&s_park_entered);
	gate_destroy(&s_park_release);
	gate_destroy(&s_yield_park_entered);
	gate_destroy(&s_yield_park_release);
	(void)pthread_mutex_destroy(&first.mutex);
	(void)pthread_mutex_destroy(&second.mutex);
}

static void test_concurrent_deleters_queue_one_delete_command(void)
{
	osal_timer_id_t timer_id;
	osal_timer_id_t pooled[META_POOL_SIZE];
	struct deleting_task first;
	struct deleting_task second;
	pthread_t first_thread;
	pthread_t second_thread;
	uint32_t index;

	timer_id = create_pool_timer("two-deleters", timer_callback, NULL);

	/* The first deleter parks in the window between closing admission and
	 * queueing xTimerDelete(). */
	gate_init(&s_park_entered);
	gate_init(&s_park_release);
	freertos_mock_park_delete(park_first_delete, NULL);

	first.timer_id = timer_id;
	first.done = false;
	first.status = OSAL_ERROR;
	TEST_ASSERT_EQUAL_INT(0, pthread_mutex_init(&first.mutex, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&first_thread, NULL,
						deleting_task, &first));

	gate_wait(&s_park_entered);
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_delete_commands());
	TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)freertos_mock_pended_count());
	TEST_ASSERT_FALSE(freertos_mock_timer_is_deleted(timer_id));

	/* The second deleter finds the closing retirement: it waits for it and
	 * queues neither a delete command nor an acknowledgment of its own. */
	second.timer_id = timer_id;
	second.done = false;
	second.status = OSAL_ERROR;
	TEST_ASSERT_EQUAL_INT(0, pthread_mutex_init(&second.mutex, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&second_thread, NULL,
						deleting_task, &second));

	/* It is spinning on the retirement: the service step counter advancing
	 * while the first deleter is still parked proves the second call
	 * classified the slot as retiring and returned nothing. */
	while (freertos_mock_service_steps() == 0u) {
		(void)sched_yield();
	}
	TEST_ASSERT_FALSE(deleting_task_done(&second));
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_delete_commands());
	TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)freertos_mock_pend_calls());

	/* Let the first deleter queue the delete command and wait the teardown
	 * out: it reports that one deletion, and neither call before the timer
	 * service task really deleted the timer. The waiting call queued
	 * neither the delete command nor the acknowledgment, so it must not
	 * report the deletion: it returns OSAL_ERR_INVALID_ID once the
	 * retirement it waited on completed. */
	gate_open(&s_park_release);
	TEST_ASSERT_EQUAL_INT(0, pthread_join(first_thread, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_join(second_thread, NULL));

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, first.status);
	TEST_ASSERT_EQUAL_INT(OSAL_ERR_INVALID_ID, second.status);
	TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)freertos_mock_delete_commands());
	TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)freertos_mock_pend_calls());
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(timer_id));
	TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)freertos_mock_pended_count());

	/* The slot was reclaimed once and nothing is retiring: the whole pool is
	 * allocatable again. */
	for (index = 0u; index < META_POOL_SIZE; index++) {
		pooled[index] = create_pool_timer("post", timer_callback, NULL);
	}
	for (index = 0u; index < META_POOL_SIZE; index++) {
		TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
				      osal_timer_delete(pooled[index], 0u));
	}

	gate_destroy(&s_park_entered);
	gate_destroy(&s_park_release);
	(void)pthread_mutex_destroy(&first.mutex);
	(void)pthread_mutex_destroy(&second.mutex);
}

/* ---------------------------------------------------------------------------
 * 10. A waiting deleter, a new timer reusing the destroyed handle address on
 *     another pool slot while the old retirement is still resolving
 * ------------------------------------------------------------------------- */

static struct gate s_pend_park_entered;
static struct gate s_pend_park_release;

static void park_pend_ack(void *arg)
{
	(void)arg;
	gate_open(&s_pend_park_entered);
	gate_wait(&s_pend_park_release);
}

static void test_concurrent_waiter_is_not_fooled_by_a_reused_handle(void)
{
	osal_timer_id_t timer_id;
	osal_timer_id_t replacement;
	osal_timer_id_t pooled[META_POOL_SIZE];
	struct deleting_task first;
	struct deleting_task second;
	pthread_t first_thread;
	pthread_t second_thread;
	uint32_t index;

	timer_id = create_pool_timer("waiter-reuse", timer_callback, NULL);

	gate_init(&s_park_entered);
	gate_init(&s_park_release);
	gate_init(&s_pend_park_entered);
	gate_init(&s_pend_park_release);
	freertos_mock_park_delete(park_first_delete, NULL);
	/* The commands queue without running: the test steps the service task
	 * through the delete command and its acknowledgment one at a time. */
	freertos_mock_hold_pended(true);

	first.timer_id = timer_id;
	first.done = false;
	first.status = OSAL_ERROR;
	TEST_ASSERT_EQUAL_INT(0, pthread_mutex_init(&first.mutex, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&first_thread, NULL,
					       deleting_task, &first));
	gate_wait(&s_park_entered);

	/* The second deleter finds the closing retirement and waits for it: it
	 * queues neither a delete command nor an acknowledgment of its own. */
	second.timer_id = timer_id;
	second.done = false;
	second.status = OSAL_ERROR;
	TEST_ASSERT_EQUAL_INT(0, pthread_mutex_init(&second.mutex, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&second_thread, NULL,
					       deleting_task, &second));
	while (freertos_mock_service_steps() == 0u) {
		(void)sched_yield();
	}
	TEST_ASSERT_FALSE(deleting_task_done(&second));
	TEST_ASSERT_EQUAL_UINT32(0u,
				 (uint32_t)freertos_mock_delete_commands());
	TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)freertos_mock_pend_calls());

	/* Let the first deleter queue the delete command, and park it again
	 * before it queues the acknowledgment behind it. */
	freertos_mock_park_pend(park_pend_ack, NULL);
	gate_open(&s_park_release);
	gate_wait(&s_pend_park_entered);
	/* Exactly one delete command is queued - the first deleter's - and no
	 * acknowledgment yet: the waiting deleter may already have let the
	 * service task process the delete (its handle is destroyed), but the
	 * acknowledgment is not queued until the test releases the pend park. */
	TEST_ASSERT_EQUAL_UINT32(1u,
				 (uint32_t)freertos_mock_delete_commands());
	TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)freertos_mock_pend_calls());

	/* The service task processes only the delete command: the dynamic
	 * handle is destroyed while its retirement is still resolving. */
	freertos_mock_service_step();
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(timer_id));

	/* The next dynamic timer reuses the destroyed handle address, on
	 * another pool slot - the old slot is still retiring, so it is not
	 * allocatable and the new timer cannot take it. */
	replacement = create_pool_timer("replacement",
					other_timer_callback, NULL);
	TEST_ASSERT_EQUAL_PTR(timer_id, replacement);
	TEST_ASSERT_FALSE(freertos_mock_timer_is_deleted(replacement));

	/* Let the first deleter queue the acknowledgment and wait it out: the
	 * retirement completes and both deleters return - the owner reports
	 * the deletion it queued and waited out, the waiter reports nothing:
	 * it queued neither the delete command nor the acknowledgment, and
	 * the completed retirement of the old slot says nothing about the
	 * timer that owns the reused id now. It must not be fooled into
	 * reporting the old teardown as the deletion of the new, still-alive
	 * timer. */
	gate_open(&s_pend_park_release);
	TEST_ASSERT_EQUAL_INT(0, pthread_join(first_thread, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_join(second_thread, NULL));

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, first.status);
	TEST_ASSERT_EQUAL_INT(OSAL_ERR_INVALID_ID, second.status);
	TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)freertos_mock_delete_commands());
	TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)freertos_mock_pend_calls());
	TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)freertos_mock_pended_count());

	/* The waiter did not touch the replacement: it is alive, dispatches
	 * its own callback, and is deletable. */
	freertos_mock_hold_pended(false);
	freertos_mock_timer_fire(replacement);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_calls);
	TEST_ASSERT_EQUAL_UINT32(1u, s_other_callback_calls);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
			      osal_timer_delete(replacement, 0u));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(replacement));

	/* The old slot was reclaimed exactly once: the whole pool is
	 * allocatable again. */
	for (index = 0u; index < META_POOL_SIZE; index++) {
		pooled[index] = create_pool_timer("post", timer_callback, NULL);
	}
	for (index = 0u; index < META_POOL_SIZE; index++) {
		TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
				      osal_timer_delete(pooled[index], 0u));
	}

	gate_destroy(&s_park_entered);
	gate_destroy(&s_park_release);
	gate_destroy(&s_pend_park_entered);
	gate_destroy(&s_pend_park_release);
	(void)pthread_mutex_destroy(&first.mutex);
	(void)pthread_mutex_destroy(&second.mutex);
}

/* ---------------------------------------------------------------------------
 * 11. A waiting deleter of a static-stack timer, whose caller reuses the
 *     pre-allocated buffer while the old retirement is still resolving
 * ------------------------------------------------------------------------- */

static void test_static_waiter_survives_a_reused_buffer(void)
{
	osal_timer_id_t first_id = NULL;
	osal_timer_id_t second_id = NULL;
	osal_timer_id_t pooled[META_POOL_SIZE];
	struct deleting_task first;
	struct deleting_task second;
	pthread_t first_thread;
	pthread_t second_thread;
	uint32_t index;

	/* The timer structure of a static-stack timer lives in the caller's
	 * buffer, which the caller may release or reuse as soon as its
	 * osal_timer_delete() returned. */
	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_timer_create(&first_id, "static-waiter", 10u, false,
				  other_timer_callback, NULL,
				  s_static_arena.bytes,
				  sizeof(s_static_arena.bytes)));

	gate_init(&s_park_entered);
	gate_init(&s_park_release);
	gate_init(&s_pend_park_entered);
	gate_init(&s_pend_park_release);
	freertos_mock_park_delete(park_first_delete, NULL);
	freertos_mock_hold_pended(true);

	first.timer_id = first_id;
	first.done = false;
	first.status = OSAL_ERROR;
	TEST_ASSERT_EQUAL_INT(0, pthread_mutex_init(&first.mutex, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&first_thread, NULL,
					       deleting_task, &first));
	gate_wait(&s_park_entered);

	/* The second deleter waits for the closing retirement. */
	second.timer_id = first_id;
	second.done = false;
	second.status = OSAL_ERROR;
	TEST_ASSERT_EQUAL_INT(0, pthread_mutex_init(&second.mutex, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&second_thread, NULL,
					       deleting_task, &second));
	while (freertos_mock_service_steps() == 0u) {
		(void)sched_yield();
	}
	TEST_ASSERT_FALSE(deleting_task_done(&second));

	/* The first deleter queues the delete command and parks before it
	 * queues the acknowledgment; the service task processes only the
	 * delete: the timer stops existing and its handle - the caller's
	 * buffer - is poisoned. */
	freertos_mock_park_pend(park_pend_ack, NULL);
	gate_open(&s_park_release);
	gate_wait(&s_pend_park_entered);
	freertos_mock_service_step();
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(first_id));

	/* The caller reuses the buffer right away: the next static-stack timer
	 * takes the same address, on another pool slot (the old one is still
	 * retiring). The waiting deleter still resolves the old retirement
	 * through pool memory alone: it must not read the reused buffer, must
	 * not dispatch the new timer, and must not report the old teardown as
	 * the deletion of the new, still-alive timer. */
	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_timer_create(&second_id, "static-reuse", 10u, false,
				  other_timer_callback, NULL,
				  s_static_arena.bytes,
				  sizeof(s_static_arena.bytes)));
	TEST_ASSERT_EQUAL_PTR(first_id, second_id);
	TEST_ASSERT_FALSE(freertos_mock_timer_is_deleted(second_id));

	/* Let the first deleter queue the acknowledgment and wait it out: both
	 * deleters return - the owner with the deletion it queued, the waiter
	 * without one it could not queue and must not report. */
	gate_open(&s_pend_park_release);
	TEST_ASSERT_EQUAL_INT(0, pthread_join(first_thread, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_join(second_thread, NULL));

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, first.status);
	TEST_ASSERT_EQUAL_INT(OSAL_ERR_INVALID_ID, second.status);
	TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)freertos_mock_delete_commands());
	TEST_ASSERT_EQUAL_UINT32(1u, (uint32_t)freertos_mock_pend_calls());
	TEST_ASSERT_EQUAL_UINT32(0u, (uint32_t)freertos_mock_pended_count());

	/* The reused buffer's new timer is untouched: it is alive, dispatches
	 * its own callback, and is deletable. */
	freertos_mock_hold_pended(false);
	freertos_mock_timer_fire(second_id);
	TEST_ASSERT_EQUAL_UINT32(1u, s_other_callback_calls);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
			      osal_timer_delete(second_id, 0u));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(second_id));

	/* The old slot was reclaimed exactly once: the whole pool is
	 * allocatable again. */
	for (index = 0u; index < META_POOL_SIZE; index++) {
		pooled[index] = create_pool_timer("post", timer_callback, NULL);
	}
	for (index = 0u; index < META_POOL_SIZE; index++) {
		TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
				      osal_timer_delete(pooled[index], 0u));
	}

	gate_destroy(&s_park_entered);
	gate_destroy(&s_park_release);
	gate_destroy(&s_pend_park_entered);
	gate_destroy(&s_pend_park_release);
	(void)pthread_mutex_destroy(&first.mutex);
	(void)pthread_mutex_destroy(&second.mutex);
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
	RUN_TEST(test_acknowledgment_queue_retry_completes_in_the_same_call);
	RUN_TEST(test_delete_failure_without_queueing_keeps_the_timer_usable);
	RUN_TEST(test_static_self_delete_is_rejected_until_a_task_deletes);
	RUN_TEST(test_pre_scheduler_static_delete_is_rejected);
	RUN_TEST(test_straggler_while_closing_and_queued_is_rejected);
	RUN_TEST(test_reused_handle_does_not_complete_the_old_retirement);
	RUN_TEST(test_reused_slot_and_handle_never_dispatch_the_old_metadata);
	RUN_TEST(test_self_delete_with_full_command_queue_is_rejected);
	RUN_TEST(test_concurrent_deleters_queue_one_delete_command);
	RUN_TEST(test_concurrent_deleter_takes_over_a_delete_that_was_not_queued);
	RUN_TEST(test_waiter_rejects_a_reused_handle_after_a_third_delete);
	RUN_TEST(test_concurrent_waiter_is_not_fooled_by_a_reused_handle);
	RUN_TEST(test_static_waiter_survives_a_reused_buffer);
	return UNITY_END();
}