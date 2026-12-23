/*
 * OSAL timer metadata lifetime tests
 *
 * The ESP timer backend cannot destroy a timer in the call itself: FreeRTOS
 * only queues the delete command, so the timer service task may still deliver
 * a callback of the deleted timer. This suite drives the admission/retirement
 * protocol that closes that window (src/core/hq_osal/common/osal_timer_meta.c)
 * with the timer service task and the deleting task as real threads, so the
 * interleavings are deterministic:
 *
 * 1. the timer's expiry is paused at the admission point while another task
 *    deletes the timer, and is let resume afterwards: the paused expiry must
 *    not dispatch;
 * 2. a callback that was admitted before the delete runs to completion with
 *    its own metadata, and its slot is not handed to a new timer until it
 *    returned;
 * 3. a slot retired by a delete is not allocatable until the timer service
 *    acknowledged the deletion, and a late acknowledgment of a recycled slot
 *    does not release the slot's new owner;
 * 4. the single-admission invariant: a second concurrent admission is refused
 *    and a context change only reaches the next admission, never the running
 *    dispatch;
 * 5. what a retirement of a generation resolves to is classified in one go:
 *    reopened (the timer is alive, and the resolving round takes the
 *    retirement over in the same lock hold), still retiring, exactly
 *    reclaimed, or a slot that moved on to another timer;
 * 6. a dispatch that was taken before the slot was retired does not reach the
 *    slot's next owner, not even when the slot and the owner address are both
 *    reused by the timer that owns them afterwards.
 */

#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "osal_timer_meta.h"
#include "unity.h"

/* The lock hooks of the protocol: a mutex, because the two tasks of these
 * tests run in real threads. The ESP backend takes its critical section. */
static pthread_mutex_t s_meta_lock = PTHREAD_MUTEX_INITIALIZER;

void osal_timer_meta_lock(void)
{
	(void)pthread_mutex_lock(&s_meta_lock);
}

void osal_timer_meta_unlock(void)
{
	(void)pthread_mutex_unlock(&s_meta_lock);
}

/* Stand-ins for the timer handles that own a slot. */
static int s_owner_a;
static int s_owner_b;
static uint32_t s_context_a;
static uint32_t s_context_b;
static uint32_t s_context_c;

static uint32_t s_callback_a_calls;
static uint32_t s_callback_b_calls;

static void callback_a(osal_timer_id_t timer_id)
{
	(void)timer_id;
	s_callback_a_calls++;
}

static void callback_b(osal_timer_id_t timer_id)
{
	(void)timer_id;
	s_callback_b_calls++;
}

/** One-shot gate that keeps a test thread at a chosen point until opened. */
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

static struct osal_timer_meta *create_timer(const void *owner,
					    void (*callback)(osal_timer_id_t),
					    void *context)
{
	struct osal_timer_meta *meta = osal_timer_meta_alloc();

	TEST_ASSERT_NOT_NULL(meta);
	TEST_ASSERT_TRUE(osal_timer_meta_arm(meta, owner, callback, context));
	return meta;
}

/** Admit a dispatch the way a timer backend does: snapshot the identity of the
 * arm the dispatch belongs to, then admit with it. */
static bool admit(struct osal_timer_meta *meta, const void *owner,
		  void (**callback)(osal_timer_id_t))
{
	uint32_t generation = 0u;

	if (!osal_timer_meta_dispatch_begin(meta, owner, &generation)) {
		return false;
	}

	return osal_timer_meta_admit(meta, generation, callback);
}

/** Retire a slot the way the backend does: under the platform lock, with the
 * owner validated inside the same lock hold. */
static bool retire_slot(struct osal_timer_meta *meta, const void *owner,
			uint32_t *generation, bool *fresh)
{
	bool retired;

	osal_timer_meta_lock();
	retired = osal_timer_meta_retire_locked(meta, owner, generation,
						 fresh);
	osal_timer_meta_unlock();
	return retired;
}

/** Delete a timer the way the ESP backend does: close the slot, then let the
 * timer service task acknowledge that the delete was processed. */
static void delete_timer(struct osal_timer_meta *meta, const void *owner)
{
	uint32_t generation = 0u;
	bool fresh = false;

	TEST_ASSERT_TRUE(
		retire_slot(meta, owner, &generation, &fresh));
	TEST_ASSERT_TRUE(fresh);
	TEST_ASSERT_TRUE(osal_timer_meta_mark_queued(meta, generation));
	osal_timer_meta_reclaim(meta, generation);
}

/** Fill every pool slot but one, so the next allocation gets the last one and
 * a later one fails unless a slot was released. */
static void fill_pool(struct osal_timer_meta *fillers[],
		      struct osal_timer_meta **last)
{
	uint32_t index;

	for (index = 0u; index < OSAL_TIMER_META_POOL_SIZE - 1u; index++) {
		fillers[index] = osal_timer_meta_alloc();
		TEST_ASSERT_NOT_NULL(fillers[index]);
	}
	*last = osal_timer_meta_alloc();
	TEST_ASSERT_NOT_NULL(*last);
}

static void release_fillers(struct osal_timer_meta *fillers[])
{
	uint32_t index;

	for (index = 0u; index < OSAL_TIMER_META_POOL_SIZE - 1u; index++) {
		osal_timer_meta_discard(fillers[index]);
	}
}

void setUp(void)
{
	s_callback_a_calls = 0u;
	s_callback_b_calls = 0u;
}

void tearDown(void)
{
}

/* ---------------------------------------------------------------------------
 * 1. Delete versus expiry: the admission is paused while another task deletes
 * ------------------------------------------------------------------------- */

struct paused_expiry {
	struct osal_timer_meta *meta;
	const void *owner;
	struct gate entered;
	struct gate resume;
	bool admitted;
};

static void *paused_expiry_task(void *arg)
{
	struct paused_expiry *expiry = (struct paused_expiry *)arg;
	void (*callback)(osal_timer_id_t) = NULL;

	/* The timer expired, but the admission has not happened yet: the
	 * "timer service task" is held here while the other task deletes. */
	gate_open(&expiry->entered);
	gate_wait(&expiry->resume);

	expiry->admitted =
		admit(expiry->meta, expiry->owner, &callback);
	if (expiry->admitted) {
		callback(NULL);
		osal_timer_meta_admitted_return(expiry->meta);
	}

	return NULL;
}

static void test_paused_expiry_does_not_dispatch_after_the_delete(void)
{
	struct osal_timer_meta *meta;
	struct paused_expiry expiry;
	pthread_t thread;
	uint32_t generation = 0u;
	bool fresh = false;

	meta = create_timer(&s_owner_a, callback_a, &s_context_a);

	expiry.meta = meta;
	expiry.owner = &s_owner_a;
	expiry.admitted = true;
	gate_init(&expiry.entered);
	gate_init(&expiry.resume);
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&thread, NULL,
						paused_expiry_task, &expiry));

	/* Wait until the expiry task is really parked before the admission
	 * point, so the delete is guaranteed to land ahead of it. */
	gate_wait(&expiry.entered);

	/* The other task deletes the timer while the expiry is paused before
	 * admission: the slot is closed for admission and retired. */
	TEST_ASSERT_TRUE(
		retire_slot(meta, &s_owner_a, &generation, &fresh));
	TEST_ASSERT_TRUE(fresh);
	TEST_ASSERT_TRUE(osal_timer_meta_mark_queued(meta, generation));
	osal_timer_meta_reclaim(meta, generation);

	/* Let the paused expiry resume: it must be refused, and the callback
	 * must not run. */
	gate_open(&expiry.resume);
	TEST_ASSERT_EQUAL_INT(0, pthread_join(thread, NULL));
	gate_destroy(&expiry.entered);
	gate_destroy(&expiry.resume);

	TEST_ASSERT_FALSE(expiry.admitted);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_a_calls);
	TEST_ASSERT_NULL(osal_timer_meta_get_context(meta, &s_owner_a));
}

/* ---------------------------------------------------------------------------
 * 2. A callback admitted before the delete runs to completion, and keeps its
 *    slot until it returned
 * ------------------------------------------------------------------------- */

struct running_callback {
	struct osal_timer_meta *meta;
	const void *owner;
	struct gate admitted;
	struct gate finish;
	bool admit_result;
	void *context_in_callback;
	uint32_t calls;
};

static void *running_callback_task(void *arg)
{
	struct running_callback *run = (struct running_callback *)arg;
	void (*callback)(osal_timer_id_t) = NULL;

	run->admit_result =
		admit(run->meta, run->owner, &callback);
	if (!run->admit_result) {
		gate_open(&run->admitted);
		return NULL;
	}

	gate_open(&run->admitted);
	/* The delete lands while the callback is running. */
	gate_wait(&run->finish);

	run->context_in_callback =
		osal_timer_meta_get_context(run->meta, run->owner);
	callback(NULL);
	run->calls++;
	osal_timer_meta_admitted_return(run->meta);

	return NULL;
}

static void test_delete_waits_for_the_admitted_callback(void)
{
	struct osal_timer_meta *fillers[OSAL_TIMER_META_POOL_SIZE - 1u];
	struct osal_timer_meta *reused = NULL;
	struct osal_timer_meta *meta = NULL;
	struct running_callback run;
	pthread_t thread;
	uint32_t generation = 0u;
	uint32_t retry_generation = 0u;
	bool fresh = false;
	bool retry_fresh = true;

	fill_pool(fillers, &meta);
	TEST_ASSERT_TRUE(osal_timer_meta_arm(meta, &s_owner_a, callback_a,
					     &s_context_a));

	run.meta = meta;
	run.owner = &s_owner_a;
	run.admit_result = false;
	run.context_in_callback = NULL;
	run.calls = 0u;
	gate_init(&run.admitted);
	gate_init(&run.finish);
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&thread, NULL,
						running_callback_task, &run));
	gate_wait(&run.admitted);
	TEST_ASSERT_TRUE(run.admit_result);

	/* The delete is acknowledged while the callback is still running: the
	 * slot must not be handed to a new timer before that callback returned,
	 * and the callback must still see the context it was admitted with. */
	TEST_ASSERT_TRUE(retire_slot(meta, &s_owner_a, &generation,
					       &fresh));
	TEST_ASSERT_TRUE(osal_timer_meta_mark_queued(meta, generation));
	osal_timer_meta_reclaim(meta, generation);
	/* A retry of the delete re-identifies the retirement whose
	 * reclamation is still owed, so the slot stays closed either way -
	 * and reports that its delete command is queued already. */
	TEST_ASSERT_TRUE(retire_slot(meta, &s_owner_a,
					       &retry_generation,
					       &retry_fresh));
	TEST_ASSERT_FALSE(retry_fresh);
	TEST_ASSERT_EQUAL_UINT32(generation, retry_generation);
	TEST_ASSERT_NULL(osal_timer_meta_alloc());

	gate_open(&run.finish);
	TEST_ASSERT_EQUAL_INT(0, pthread_join(thread, NULL));
	gate_destroy(&run.admitted);
	gate_destroy(&run.finish);

	TEST_ASSERT_EQUAL_UINT32(1u, run.calls);
	TEST_ASSERT_EQUAL_PTR(&s_context_a, run.context_in_callback);

	/* The callback has returned: the slot is allocatable again. */
	reused = create_timer(&s_owner_b, callback_b, &s_context_b);
	delete_timer(reused, &s_owner_b);
	release_fillers(fillers);
}

/* ---------------------------------------------------------------------------
 * 3. Slot states of a delete
 * ------------------------------------------------------------------------- */

static void test_retired_slot_is_not_allocatable_before_the_acknowledgment(void)
{
	struct osal_timer_meta *fillers[OSAL_TIMER_META_POOL_SIZE - 1u];
	struct osal_timer_meta *meta = NULL;
	struct osal_timer_meta *reused = NULL;
	uint32_t generation = 0u;
	uint32_t retry_generation = 0u;
	bool fresh = false;
	bool retry_fresh = true;

	fill_pool(fillers, &meta);
	TEST_ASSERT_TRUE(osal_timer_meta_arm(meta, &s_owner_a, callback_a,
					     &s_context_a));

	/* The deleter closed admission but has not queued the delete
	 * command yet: the slot stays closed for allocation, but no
	 * acknowledgment is owed - a reclaim before the queueing transition
	 * must not release it. */
	TEST_ASSERT_TRUE(retire_slot(meta, &s_owner_a, &generation,
					       &fresh));
	TEST_ASSERT_TRUE(fresh);
	TEST_ASSERT_TRUE(osal_timer_meta_is_retiring(meta, generation));
	TEST_ASSERT_NULL(osal_timer_meta_alloc());
	osal_timer_meta_reclaim(meta, generation);
	TEST_ASSERT_TRUE(osal_timer_meta_is_retiring(meta, generation));

	/* A concurrent deleter re-identifies the same retirement, and the
	 * queueing transition belongs to the first deleter only. */
	TEST_ASSERT_TRUE(retire_slot(meta, &s_owner_a,
					       &retry_generation,
					       &retry_fresh));
	TEST_ASSERT_FALSE(retry_fresh);
	TEST_ASSERT_EQUAL_UINT32(generation, retry_generation);
	TEST_ASSERT_TRUE(osal_timer_meta_is_retiring(meta, retry_generation));

	/* The delete command is queued: from here on the acknowledgment is
	 * owed, and only once. */
	TEST_ASSERT_TRUE(osal_timer_meta_mark_queued(meta, generation));
	TEST_ASSERT_FALSE(osal_timer_meta_mark_queued(meta, generation));
	TEST_ASSERT_TRUE(osal_timer_meta_is_retiring(meta, retry_generation));

	/* The service task acknowledged the deletion: the slot is free. */
	osal_timer_meta_reclaim(meta, generation);
	TEST_ASSERT_FALSE(osal_timer_meta_is_retiring(meta, generation));
	reused = create_timer(&s_owner_b, callback_b, &s_context_b);
	delete_timer(reused, &s_owner_b);
	release_fillers(fillers);
}

static void test_stale_owner_never_reaches_the_next_owner(void)
{
	struct osal_timer_meta *meta;
	struct osal_timer_meta *next;
	void (*callback)(osal_timer_id_t) = NULL;

	meta = create_timer(&s_owner_a, callback_a, &s_context_a);
	delete_timer(meta, &s_owner_a);

	/* The slot is handed to the next timer. */
	next = create_timer(&s_owner_b, callback_b, &s_context_b);

	/* A straggler of the deleted timer must neither dispatch nor read the
	 * context of the timer that owns the slot now. */
	TEST_ASSERT_FALSE(admit(next, &s_owner_a, &callback));
	TEST_ASSERT_NULL(osal_timer_meta_get_context(next, &s_owner_a));

	TEST_ASSERT_TRUE(admit(next, &s_owner_b, &callback));
	TEST_ASSERT_EQUAL_PTR(callback_b, callback);
	TEST_ASSERT_EQUAL_PTR(&s_context_b,
			      osal_timer_meta_get_context(next, &s_owner_b));
	osal_timer_meta_admitted_return(next);

	TEST_ASSERT_FALSE(
		osal_timer_meta_set_context(next, &s_owner_a, &s_context_c));
	delete_timer(next, &s_owner_b);
}

static void test_late_acknowledgment_of_a_recycled_slot_is_ignored(void)
{
	struct osal_timer_meta *meta;
	struct osal_timer_meta *recycled;
	uint32_t generation = 0u;
	bool fresh = false;

	meta = create_timer(&s_owner_a, callback_a, &s_context_a);
	TEST_ASSERT_TRUE(retire_slot(meta, &s_owner_a, &generation,
					       &fresh));
	TEST_ASSERT_TRUE(osal_timer_meta_mark_queued(meta, generation));
	osal_timer_meta_reclaim(meta, generation);

	/* The pool hands the released slot to the next timer (the scan is
	 * ordered), and the timer service task still delivers the
	 * acknowledgment of the deleted one. */
	recycled = osal_timer_meta_alloc();
	TEST_ASSERT_EQUAL_PTR(meta, recycled);
	TEST_ASSERT_TRUE(osal_timer_meta_arm(recycled, &s_owner_b, callback_b,
					     &s_context_b));
	osal_timer_meta_reclaim(recycled, generation);

	TEST_ASSERT_EQUAL_PTR(&s_context_b, osal_timer_meta_get_context(
						    recycled, &s_owner_b));
	delete_timer(recycled, &s_owner_b);
}

/* ---------------------------------------------------------------------------
 * 4. The dispatched callback keeps the context it was admitted with
 * ------------------------------------------------------------------------- */

static void test_context_snapshot_survives_a_concurrent_change_and_delete(void)
{
	struct osal_timer_meta *meta;
	void (*callback)(osal_timer_id_t) = NULL;
	uint32_t generation = 0u;
	bool fresh = false;

	meta = create_timer(&s_owner_a, callback_a, &s_context_a);
	TEST_ASSERT_TRUE(admit(meta, &s_owner_a, &callback));

	/* The application replaces the context while the callback runs. */
	TEST_ASSERT_TRUE(
		osal_timer_meta_set_context(meta, &s_owner_a, &s_context_b));
	TEST_ASSERT_EQUAL_PTR(&s_context_a,
			      osal_timer_meta_get_context(meta, &s_owner_a));

	/* And the timer is deleted while it runs. */
	TEST_ASSERT_TRUE(retire_slot(meta, &s_owner_a, &generation,
					       &fresh));
	TEST_ASSERT_TRUE(osal_timer_meta_mark_queued(meta, generation));
	osal_timer_meta_reclaim(meta, generation);
	TEST_ASSERT_EQUAL_PTR(&s_context_a,
			      osal_timer_meta_get_context(meta, &s_owner_a));
	TEST_ASSERT_FALSE(
		osal_timer_meta_set_context(meta, &s_owner_a, &s_context_c));

	/* The callback returned: the slot is released, the stale handle reads
	 * nothing any more. */
	osal_timer_meta_admitted_return(meta);
	TEST_ASSERT_NULL(osal_timer_meta_get_context(meta, &s_owner_a));
}

static void test_context_change_applies_to_the_next_admission_only(void)
{
	struct osal_timer_meta *meta;
	void (*first_callback)(osal_timer_id_t) = NULL;
	void (*second_callback)(osal_timer_id_t) = NULL;

	meta = create_timer(&s_owner_a, callback_a, &s_context_a);

	TEST_ASSERT_TRUE(
		admit(meta, &s_owner_a, &first_callback));
	TEST_ASSERT_EQUAL_PTR(callback_a, first_callback);

	/* Single-admission invariant: a second concurrent dispatch of the same
	 * slot is refused, so the dispatch asking for the context is known. */
	TEST_ASSERT_FALSE(
		admit(meta, &s_owner_a, &second_callback));

	/* Changing the context while the admitted callback runs leaves the
	 * dispatch with the context it was admitted with. */
	TEST_ASSERT_TRUE(
		osal_timer_meta_set_context(meta, &s_owner_a, &s_context_b));
	TEST_ASSERT_EQUAL_PTR(&s_context_a,
			      osal_timer_meta_get_context(meta, &s_owner_a));

	osal_timer_meta_admitted_return(meta);

	/* The next admission picks up the changed context. */
	TEST_ASSERT_TRUE(
		admit(meta, &s_owner_a, &second_callback));
	TEST_ASSERT_EQUAL_PTR(callback_a, second_callback);
	TEST_ASSERT_EQUAL_PTR(&s_context_b,
			      osal_timer_meta_get_context(meta, &s_owner_a));
	osal_timer_meta_admitted_return(meta);

	delete_timer(meta, &s_owner_a);
}

/* ---------------------------------------------------------------------------
 * 5. The retry helpers of the deleting backend
 * ------------------------------------------------------------------------- */

static void test_unretire_reopens_a_slot_whose_delete_was_not_queued(void)
{
	struct osal_timer_meta *meta;
	void (*callback)(osal_timer_id_t) = NULL;
	uint32_t generation = 0u;
	bool fresh = false;

	meta = create_timer(&s_owner_a, callback_a, &s_context_a);
	TEST_ASSERT_TRUE(retire_slot(meta, &s_owner_a, &generation,
					       &fresh));
	TEST_ASSERT_TRUE(fresh);
	TEST_ASSERT_TRUE(osal_timer_meta_is_retiring(meta, generation));

	/* The delete command could not be queued: the slot admits its owner
	 * again, as if no delete had been attempted. */
	TEST_ASSERT_TRUE(osal_timer_meta_unretire(meta, generation));
	TEST_ASSERT_TRUE(admit(meta, &s_owner_a, &callback));
	osal_timer_meta_admitted_return(meta);

	/* A stale generation does not reopen a retirement. */
	TEST_ASSERT_TRUE(retire_slot(meta, &s_owner_a, &generation,
					       &fresh));
	TEST_ASSERT_TRUE(fresh);
	TEST_ASSERT_FALSE(osal_timer_meta_unretire(meta, generation + 1u));

	/* Once the delete command is queued the retirement cannot be
	 * reopened: only the pre-queue closing state can. */
	TEST_ASSERT_TRUE(osal_timer_meta_mark_queued(meta, generation));
	TEST_ASSERT_FALSE(osal_timer_meta_unretire(meta, generation));

	/* A retirement whose reclamation was acknowledged does not reopen
	 * either. */
	osal_timer_meta_reclaim(meta, generation);
	TEST_ASSERT_FALSE(osal_timer_meta_unretire(meta, generation));
}

/* ---------------------------------------------------------------------------
 * 6. Two concurrent deleters, one parked before queueing the delete command
 * ------------------------------------------------------------------------- */

struct second_deleter {
	struct osal_timer_meta *meta;
	const void *owner;
	struct gate entered;
	uint32_t generation;
	bool retire_ok;
	bool fresh;
	osal_timer_meta_result_t result;
};

static void *second_deleter_task(void *arg)
{
	struct second_deleter *second = (struct second_deleter *)arg;

	second->retire_ok = retire_slot(
		second->meta, second->owner, &second->generation,
		&second->fresh);
	gate_open(&second->entered);

	if (second->retire_ok && !second->fresh) {
		/* Wait for the retirement the first deleter started to
		 * resolve, then act on what the slot holds: only a completed
		 * retirement of that generation may be reported as a deletion,
		 * and a reopened one is taken over in the same lock hold. */
		do {
			second->result = osal_timer_meta_resolve(
				second->meta, second->generation);
			(void)sched_yield();
		} while (second->result == OSAL_TIMER_META_RESULT_RETIRING);
	}

	return NULL;
}

static void test_concurrent_deleters_serialize(void)
{
	struct osal_timer_meta *fillers[OSAL_TIMER_META_POOL_SIZE - 1u];
	struct osal_timer_meta *meta;
	struct osal_timer_meta *reused;
	struct second_deleter second;
	pthread_t thread;
	uint32_t generation = 0u;
	bool fresh = false;
	uint32_t index;

	meta = create_timer(&s_owner_a, callback_a, &s_context_a);
	for (index = 0u; index < OSAL_TIMER_META_POOL_SIZE - 1u; index++) {
		fillers[index] = osal_timer_meta_alloc();
		TEST_ASSERT_NOT_NULL(fillers[index]);
	}

	/* The first deleter closed admission and is parked in the window
	 * before it queues xTimerDelete(): the state is closing, not queued. */
	TEST_ASSERT_TRUE(retire_slot(meta, &s_owner_a, &generation,
					       &fresh));
	TEST_ASSERT_TRUE(fresh);

	second.meta = meta;
	second.owner = &s_owner_a;
	second.generation = 0u;
	second.retire_ok = false;
	second.fresh = true;
	second.result = OSAL_TIMER_META_RESULT_RETIRING;
	gate_init(&second.entered);
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&thread, NULL,
						second_deleter_task, &second));
	gate_wait(&second.entered);
	gate_destroy(&second.entered);

	/* The second deleter found the closing retirement: it must not have
	 * started one of its own, and it waits - the timer is not deleted. */
	TEST_ASSERT_TRUE(second.retire_ok);
	TEST_ASSERT_FALSE(second.fresh);
	TEST_ASSERT_EQUAL_UINT32(generation, second.generation);
	TEST_ASSERT_TRUE(osal_timer_meta_is_retiring(meta, generation));
	TEST_ASSERT_NULL(osal_timer_meta_alloc());

	/* Exactly one delete command is queued: only the first deleter owns
	 * the closing -> queued transition. */
	TEST_ASSERT_TRUE(osal_timer_meta_mark_queued(meta, generation));
	TEST_ASSERT_FALSE(osal_timer_meta_mark_queued(meta, generation));
	TEST_ASSERT_TRUE(osal_timer_meta_is_retiring(meta, generation));

	/* The service acknowledged the deletion once: the slot is reclaimed
	 * exactly once, and the waiting deleter observes the timer gone. */
	osal_timer_meta_reclaim(meta, generation);
	TEST_ASSERT_EQUAL_INT(0, pthread_join(thread, NULL));
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_META_RESULT_RECLAIMED, second.result);
	TEST_ASSERT_FALSE(osal_timer_meta_is_retiring(meta, generation));

	reused = osal_timer_meta_alloc();
	TEST_ASSERT_EQUAL_PTR(meta, reused);
	osal_timer_meta_discard(reused);
	for (index = 0u; index < OSAL_TIMER_META_POOL_SIZE - 1u; index++) {
		osal_timer_meta_discard(fillers[index]);
	}
}

/* ---------------------------------------------------------------------------
 * 7. A dispatch that was taken before the delete does not reach the slot's next
 *    owner, not even when the slot and the owner address are reused
 * ------------------------------------------------------------------------- */

static void test_paused_admission_does_not_dispatch_a_reused_slot(void)
{
	struct osal_timer_meta *meta;
	struct osal_timer_meta *reused;
	void (*callback)(osal_timer_id_t) = NULL;
	uint32_t stale_generation = 0u;
	uint32_t generation = 0u;
	bool fresh = false;

	meta = create_timer(&s_owner_a, callback_a, &s_context_a);

	/* The expiry began its dispatch and is held there, before it admits:
	 * the identity it took is the slot and the generation of the arm it
	 * belongs to. */
	TEST_ASSERT_TRUE(osal_timer_meta_dispatch_begin(meta, &s_owner_a,
							&stale_generation));

	/* Another task deletes the timer, the timer service acknowledged the
	 * delete, and the slot goes to the next timer, armed for the same owner
	 * address - the allocator handed the freed timer handle out again. */
	TEST_ASSERT_TRUE(retire_slot(meta, &s_owner_a, &generation,
					       &fresh));
	TEST_ASSERT_TRUE(fresh);
	TEST_ASSERT_TRUE(osal_timer_meta_mark_queued(meta, generation));
	osal_timer_meta_reclaim(meta, generation);
	reused = create_timer(&s_owner_a, callback_b, &s_context_b);
	TEST_ASSERT_EQUAL_PTR(meta, reused);

	/* The paused expiry resumes with the arm it began in: it must not
	 * dispatch the slot's new owner, not even though that owner sits at the
	 * same address the stale dispatch named. */
	TEST_ASSERT_FALSE(
		osal_timer_meta_admit(meta, stale_generation, &callback));
	TEST_ASSERT_NULL(callback);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_b_calls);
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_a_calls);

	/* The new owner's own dispatch does run, with its own metadata, and it
	 * is the only admitted dispatch (the refused one took nothing). */
	TEST_ASSERT_TRUE(admit(meta, &s_owner_a, &callback));
	TEST_ASSERT_EQUAL_PTR(callback_b, callback);
	TEST_ASSERT_EQUAL_PTR(&s_context_b,
			      osal_timer_meta_get_context(meta, &s_owner_a));
	TEST_ASSERT_EQUAL_UINT32(0u, s_callback_b_calls);
	osal_timer_meta_admitted_return(meta);

	delete_timer(meta, &s_owner_a);
}

static void test_resolve_classifies_what_the_slot_holds(void)
{
	struct osal_timer_meta *meta;
	struct osal_timer_meta *allocated;
	uint32_t generation = 0u;
	bool fresh = false;

	meta = create_timer(&s_owner_a, callback_a, &s_context_a);

	/* Closing: the retirement is not resolved yet. */
	TEST_ASSERT_TRUE(retire_slot(meta, &s_owner_a, &generation,
					       &fresh));
	TEST_ASSERT_TRUE(fresh);
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_META_RESULT_RETIRING,
			      osal_timer_meta_resolve(meta, generation));

	/* Reopened: the delete command was never queued, so the timer is
	 * alive - and the resolving round takes the retirement over in the
	 * same lock hold, closing the slot for admission again. */
	TEST_ASSERT_TRUE(osal_timer_meta_unretire(meta, generation));
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_META_RESULT_REOPENED,
			      osal_timer_meta_resolve(meta, generation));
	TEST_ASSERT_TRUE(osal_timer_meta_is_retiring(meta, generation));
	TEST_ASSERT_TRUE(osal_timer_meta_unretire(meta, generation));

	/* A retirement started again after the reopen is in progress. */
	TEST_ASSERT_TRUE(retire_slot(meta, &s_owner_a, &generation,
					       &fresh));
	TEST_ASSERT_TRUE(fresh);
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_META_RESULT_RETIRING,
			      osal_timer_meta_resolve(meta, generation));

	/* Only the completed retirement of the exact generation proves the
	 * deletion. */
	TEST_ASSERT_TRUE(osal_timer_meta_mark_queued(meta, generation));
	osal_timer_meta_reclaim(meta, generation);
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_META_RESULT_RECLAIMED,
			      osal_timer_meta_resolve(meta, generation));

	/* A slot that is handed to the next timer - armed or not yet - is
	 * another identity: the generation of the retirement says nothing about
	 * the timer that owns the slot now. */
	allocated = osal_timer_meta_alloc();
	TEST_ASSERT_EQUAL_PTR(meta, allocated);
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_META_RESULT_REPLACED,
			      osal_timer_meta_resolve(meta, generation));
	TEST_ASSERT_TRUE(osal_timer_meta_arm(allocated, &s_owner_a, callback_b,
					     &s_context_b));
	TEST_ASSERT_EQUAL_INT(OSAL_TIMER_META_RESULT_REPLACED,
			      osal_timer_meta_resolve(meta, generation));
	delete_timer(allocated, &s_owner_a);
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_paused_expiry_does_not_dispatch_after_the_delete);
	RUN_TEST(test_delete_waits_for_the_admitted_callback);
	RUN_TEST(
		test_retired_slot_is_not_allocatable_before_the_acknowledgment);
	RUN_TEST(test_stale_owner_never_reaches_the_next_owner);
	RUN_TEST(test_late_acknowledgment_of_a_recycled_slot_is_ignored);
	RUN_TEST(test_context_snapshot_survives_a_concurrent_change_and_delete);
	RUN_TEST(test_context_change_applies_to_the_next_admission_only);
	RUN_TEST(test_unretire_reopens_a_slot_whose_delete_was_not_queued);
	RUN_TEST(test_concurrent_deleters_serialize);
	RUN_TEST(test_paused_admission_does_not_dispatch_a_reused_slot);
	RUN_TEST(test_resolve_classifies_what_the_slot_holds);
	return UNITY_END();
}
