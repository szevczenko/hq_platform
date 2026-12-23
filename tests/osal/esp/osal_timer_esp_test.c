/*
 * ESP OSAL timer backend lifetime tests
 *
 * Compiles the real ESP-IDF timer backend (src/core/hq_osal/esp/osal_timer_impl.c)
 * on the host against a FreeRTOS timer test double whose xTimerDelete() only
 * queues deletion, like the real timer service. A callback the service task
 * still runs after osal_timer_delete() returned must not reach the user
 * callback, the metadata the callback reads must still be alive, and a slot
 * the pool handed to a new timer must never be dispatched through a stale
 * handle of the deleted timer.
 *
 * The single-threaded mock cannot preempt the backend, so the races are
 * simulated with the interleavings the backend must survive: the straggler
 * callback of a deleted timer (fired after its slot was reused) and a delete
 * that lands inside a running callback (the callback deletes its own timer,
 * which is the timer-service-task view of a delete racing the dispatch).
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "osal_assert.h"
#include "osal_timer.h"
#include "freertos_timer_mock.h"
#include "unity.h"

#define META_POOL_SIZE 16u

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

/* Counters of the callback that deletes its own timer mid-dispatch. */
static volatile uint32_t s_racing_calls;
static volatile uint32_t s_racing_create_in_flight_results;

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
	/* The delete lands between the dispatch's validity check and this
	 * callback body, i.e. exactly where a racing osal_timer_delete() from
	 * another task would land. */
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(timer_id, 0u));

	/* The quarantined slot must not be handed out while this callback is
	 * in flight; with the other META_POOL_SIZE - 1 slots taken by fillers
	 * there is no free slot, so the creation has to fail. */
	TEST_ASSERT_EQUAL_INT(
		OSAL_ERROR,
		osal_timer_create(&replacement, "racing-replacement", 10u,
				  false, other_timer_callback, NULL, NULL, 0u));
	s_racing_create_in_flight_results++;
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

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(timer_id, 0u));
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(timer_id));

	/* xTimerDelete() only queued the delete command: a straggler callback
	 * the service task delivers for the deleted timer must not reach the
	 * user callback, and the stale handle must not hand out a context. */
	TEST_ASSERT_NULL(osal_timer_get_context(timer_id));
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
	 * is ordered), which is the reuse a straggler of the deleted timer
	 * would race on the real target. */
	second = create_pool_timer("second", other_timer_callback,
				   &second_context);
	TEST_ASSERT_NULL(osal_timer_get_context(first));
	TEST_ASSERT_EQUAL_PTR(&second_context,
			      osal_timer_get_context(second));

	/* The stale handle of the deleted first timer addresses the slot the
	 * second timer now owns: it must not dispatch the second callback. */
	freertos_mock_timer_fire(first);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_calls);
	TEST_ASSERT_EQUAL_UINT32(0u, s_other_callback_calls);

	freertos_mock_timer_fire(second);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_calls);
	TEST_ASSERT_EQUAL_UINT32(1u, s_other_callback_calls);

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_timer_delete(second, 0u));
}

static void test_delete_racing_callback_dispatch_quarantines_slot(void)
{
	osal_timer_id_t fillers[META_POOL_SIZE - 1u];
	osal_timer_id_t racing;
	osal_timer_id_t replacement = NULL;
	osal_timer_id_t pooled[META_POOL_SIZE];
	uint32_t context_value = 0u;

	/* Fill every pool slot except the one the racing timer takes, so the
	 * in-flight creation inside the callback has no free slot unless the
	 * backend wrongly reuses the quarantined one. */
	for (uint32_t index = 0u; index < META_POOL_SIZE - 1u; index++) {
		fillers[index] = create_pool_timer("filler", timer_callback,
						   NULL);
	}
	racing = create_pool_timer("racing", racing_timer_callback,
				   &context_value);
	TEST_ASSERT_EQUAL_PTR(&context_value,
			      osal_timer_get_context(racing));

	/* The callback deletes its own timer (a delete racing the dispatch)
	 * and tries to allocate a slot while it is still in flight. */
	freertos_mock_timer_fire(racing);
	TEST_ASSERT_EQUAL_UINT32(1u, s_racing_calls);
	TEST_ASSERT_EQUAL_UINT32(1u, s_racing_create_in_flight_results);
	TEST_ASSERT_TRUE(freertos_mock_timer_is_deleted(racing));
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_calls);

	/* The callback has drained: the slot is free again and a straggler of
	 * the deleted timer must not dispatch. */
	freertos_mock_timer_fire(racing);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_calls);
	TEST_ASSERT_NULL(osal_timer_get_context(racing));

	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_timer_create(&replacement, "replacement", 10u, false,
				 other_timer_callback, NULL, NULL, 0u));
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

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_delete_rejects_a_straggler_callback);
	RUN_TEST(test_straggler_does_not_dispatch_after_slot_reuse);
	RUN_TEST(test_delete_racing_callback_dispatch_quarantines_slot);
	RUN_TEST(test_deleted_timers_return_their_slot_to_the_pool);
	return UNITY_END();
}