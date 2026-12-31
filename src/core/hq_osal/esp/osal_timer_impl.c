#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"

#include "osal_timer.h"
#include "osal_timer_meta.h"
#include "osal_assert.h"
#include "osal_macro.h"

/**
 * ESP (FreeRTOS) timer backend.
 *
 * xTimerDelete() only queues the delete command, so a callback the timer
 * service task is running — or is about to run — for a timer still runs after
 * osal_timer_delete() was called. The per-timer callback metadata therefore
 * lives in the shared lifetime protocol (common/osal_timer_meta.c), whose
 * slots all come from a static pool of OSAL_TIMER_META_POOL_SIZE slots that
 * never goes away: the pool memory is valid forever, so every reader of a
 * slot identity — a callback admission, a waiting deleter, the teardown
 * acknowledgment the timer service task owes — may dereference it whenever it
 * runs.
 *
 * osal_timer_delete() captures the identity of a deletion under the pool lock
 * in one piece: it looks the slot up that the timer's handle names
 * (pvTimerGetTimerID()) and closes it for admission
 * (osal_timer_meta_retire_locked()) within the same lock hold, so the owner
 * validation and the generation capture cannot be split by a preemption that
 * deletes the timer and recycles its slot in between. Only that capture reads
 * the handle, and only a deleter whose capture found the slot LIVE — the one
 * that closed admission first — queues the delete command. The captured slot
 * and its generation are the identity of the deletion from there on: the
 * command queues through the handle once more, before anything can free it
 * (only this call could have queued it, and admission is closed), and the
 * acknowledgment is pended with the slot and its generation, behind the delete
 * command, and waited out. The call returns OSAL_SUCCESS only after it queued
 * the delete command itself and observed the completed teardown — the timer
 * service task processed the delete and every admitted callback returned — so
 * there is no state a caller could observe as "delete queued, error returned".
 * That is what lets the caller release the callback context, and the
 * pre-allocated buffer of a static-stack timer, as soon as the call returns.
 *
 * A timer handle is the identity of its timer only until its delete command is
 * queued: the timer service task then destroys the handle of a dynamically
 * created timer, and the allocator may hand its address to the next timer
 * while the old slot is still retiring. No lookup, owner check or reclamation
 * decision keys on a handle after the capture:
 *
 * - the fresh deleter queues xTimerDelete() while its retirement closes
 *   admission, so nobody else could have queued the deletion of that timer,
 *   and the service task cannot have destroyed the handle yet;
 * - a concurrent deleter that finds the slot closing or queued waits for that
 *   retirement to resolve through the identity it captured alone - the slot
 *   and its generation, never the handle
 *   (osal_timer_meta_resolve()). A round that finds the retirement reopened
 *   takes it over in the same lock hold: the delete command was never queued,
 *   so the timer is alive and this call owns queueing the delete command
 *   exactly like a fresh deleter - and only then, inside that locked
 *   takeover, is the handle valid to use again. A reclaimed or replaced slot
 *   means the deletion either completed without this call or moved on to
 *   another timer: the waiter returns OSAL_ERR_INVALID_ID without touching the
 *   handle, which the timer service task may have destroyed already. It never
 *   queues a second delete command and never an acknowledgment for a delete it
 *   did not queue, and it never reports a deletion it did not queue
 *   (OSAL_SUCCESS is reserved for the call that queued the delete and waited
 *   its teardown out).
 *
 * Every path that cannot run that wait to completion is rejected before
 * anything is queued:
 *
 * - the timer service task itself (a callback deleting a timer) must not
 *   wait for room in its own command queue, and cannot observe the
 *   completion of a delete whose callback is still on its stack;
 * - before the scheduler starts, nothing processes the command queue;
 * - without INCLUDE_xTimerPendFunctionCall there is no way to run the
 *   acknowledgment in the timer service task at all.
 */


/** Guards the pool scan, the admission and the slot release of the shared
 * metadata protocol against concurrent timer (de)creation. */
static portMUX_TYPE s_meta_pool_lock = portMUX_INITIALIZER_UNLOCKED;

/** taskYIELD() rounds before the delete starts to wait in ticks for a timer
 * service task that cannot run while a higher priority task spins. */
#define OSAL_TIMER_TEARDOWN_YIELDS 64u

void osal_timer_meta_lock(void)
{
	taskENTER_CRITICAL(&s_meta_pool_lock);
}

void osal_timer_meta_unlock(void)
{
	taskEXIT_CRITICAL(&s_meta_pool_lock);
}

static TickType_t osal_timeout_to_ticks(uint32_t timeout_ms)
{
	if (timeout_ms == OSAL_MAX_DELAY) {
		return portMAX_DELAY;
	}

	return pdMS_TO_TICKS(timeout_ms);
}

static TickType_t osal_period_to_ticks(uint32_t period_ms)
{
	TickType_t ticks = pdMS_TO_TICKS(period_ms);

	if (ticks == 0) {
		ticks = 1;
	}

	return ticks;
}

static bool osal_timer_scheduler_running(void)
{
	return xTaskGetSchedulerState() == taskSCHEDULER_RUNNING;
}

/** Whether the caller is the timer service task, i.e. a timer callback.
 * xTimerGetTimerDaemonTaskHandle() is only valid once the scheduler runs. */
static bool osal_timer_on_service_task(void)
{
	return osal_timer_scheduler_running() &&
	       xTimerGetTimerDaemonTaskHandle() == xTaskGetCurrentTaskHandle();
}

static void osal_timer_callback(TimerHandle_t handle)
{
	struct osal_timer_meta *meta;
	void (*callback)(osal_timer_id_t) = NULL;
	uint32_t generation = 0u;

	meta = (struct osal_timer_meta *)pvTimerGetTimerID(handle);
	if (meta == NULL) {
		return;
	}

	/* Take the identity of this dispatch — the slot and the generation of
	 * the arm it belongs to — under the pool lock, then admit with it. A
	 * delete that lands in between rejects the dispatch, and a slot that
	 * was released and armed for the next timer in between has a later
	 * generation, so a callback of the deleted timer cannot reach that new
	 * owner even when the allocator handed its handle out again.
	 *
	 * Admission snapshots the callback and the context: the fields this
	 * dispatch runs with are neither rewritten nor released until it has
	 * returned, which is what keeps osal_timer_get_context() consistent
	 * inside the callback. */
	if (!osal_timer_meta_dispatch_begin(meta, handle, &generation)) {
		return;
	}
	if (!osal_timer_meta_admit(meta, generation, &callback)) {
		return;
	}

	callback((osal_timer_id_t)handle);
	osal_timer_meta_admitted_return(meta);
}

/** Runs in the timer service task, behind the delete command of a timer: the
 * service task can no longer deliver a callback of that timer, so the slot
 * may be released for reuse. */
static void osal_timer_teardown_ack(void *meta, uint32_t generation)
{
	osal_timer_meta_reclaim((struct osal_timer_meta *)meta, generation);
}

static bool osal_timer_teardown_queue(struct osal_timer_meta *meta,
			      uint32_t generation, TickType_t ticks)
{
#if INCLUDE_xTimerPendFunctionCall
	/* Queued behind the delete command, the timer service task runs this
	 * once it cannot deliver a callback of the timer any more. The wait is
	 * portMAX_DELAY: the only context this is called from is a task that
	 * can let the service task drain the command queue. */
	return xTimerPendFunctionCall(osal_timer_teardown_ack, meta, generation,
			      ticks) == pdPASS;
#else
	/* No way to run a function in the timer service task, so a deletion
	 * can never be acknowledged: osal_timer_delete() refuses to start one
	 * and never gets here. */
	(void)meta;
	(void)generation;
	(void)ticks;
	return false;
#endif
}

/** Let the timer service task run one step.
 *
 * Only called with the scheduler running and from a task other than the timer
 * service task: taskYIELD() when the service task has a higher or equal
 * priority, a tick of delay when the caller spins above it. */
static void osal_timer_teardown_let_service_run(unsigned *yields)
{
	if (*yields < OSAL_TIMER_TEARDOWN_YIELDS) {
		(*yields)++;
		taskYIELD();
	} else {
		vTaskDelay(1);
	}
}

/** Wait for the timer service task to acknowledge the deletion. */
static void osal_timer_teardown_wait(struct osal_timer_meta *meta,
			     uint32_t generation)
{
	unsigned yields = 0u;

	while (osal_timer_meta_is_retiring(meta, generation)) {
		osal_timer_teardown_let_service_run(&yields);
	}
}

/** Queue the teardown acknowledgment behind the delete command and wait it
 * out.
 *
 * With the scheduler running and the caller not the timer service task,
 * xTimerPendFunctionCall(..., portMAX_DELAY) cannot fail on FreeRTOS; if it
 * does anyway, give the service task the CPU and retry until it accepts the
 * acknowledgment, because the delete command is queued and its completion is
 * owed by this call. */
static void osal_timer_teardown_complete(struct osal_timer_meta *meta,
				uint32_t generation)
{
	unsigned yields = 0u;

	while (!osal_timer_teardown_queue(meta, generation, portMAX_DELAY)) {
		osal_timer_teardown_let_service_run(&yields);
	}
	osal_timer_teardown_wait(meta, generation);
}

/* The callback metadata of every timer - static or dynamic - comes from the
 * shared pool: pool storage never goes away, so a concurrent deleter waiting
 * for a retirement, the teardown acknowledgment the timer service task owes
 * and a straggler callback all keep reading their slot long after the timer
 * that owns it stopped existing. */

osal_status_t osal_timer_create(osal_timer_id_t *timer_id, const char *name,
				uint32_t period_ms, bool auto_reload,
				void (*callback)(osal_timer_id_t),
				void *callback_arg,
				osal_stackptr_t stack_pointer,
				size_t stack_size)
{
	TimerHandle_t timer;
	StaticTimer_t *static_timer = NULL;
	struct osal_timer_meta *meta;
	TickType_t period_ticks;

	OSAL_CHECK_POINTER(timer_id);
	OSAL_CHECK_POINTER(callback);

	if (name != NULL) {
		OSAL_CHECK_STRING(name, OSAL_MAX_NAME_LEN,
				  OSAL_ERR_NAME_TOO_LONG);
	}

	ARGCHECK(period_ms > 0U, OSAL_TIMER_ERR_INVALID_ARGS);

	if (stack_pointer != NULL) {
		ARGCHECK(stack_size >= OSAL_TIMER_STATIC_SIZE,
			 OSAL_ERR_INVALID_SIZE);
		static_timer = (StaticTimer_t *)stack_pointer;
	}

	meta = osal_timer_meta_alloc();
	if (meta == NULL) {
		return OSAL_ERROR;
	}

	period_ticks = osal_period_to_ticks(period_ms);

	if (static_timer != NULL) {
		timer = xTimerCreateStatic((name != NULL) ? name : "",
					   period_ticks,
					   auto_reload ? pdTRUE : pdFALSE, meta,
					   osal_timer_callback, static_timer);
	} else {
		timer = xTimerCreate((name != NULL) ? name : "", period_ticks,
				     auto_reload ? pdTRUE : pdFALSE, meta,
				     osal_timer_callback);
	}

	if (timer == NULL) {
		osal_timer_meta_discard(meta);
		return OSAL_ERROR;
	}

	/* Publish the owner: from here on only this timer is admitted, and the
	 * timer is not started yet, so no callback can race the assignment. */
	(void)osal_timer_meta_arm(meta, timer, callback, callback_arg);

	*timer_id = (osal_timer_id_t)timer;
	return OSAL_SUCCESS;
}

osal_status_t osal_timer_start(osal_timer_id_t timer_id, uint32_t timeout_ms)
{
	TickType_t ticks;

	OSAL_CHECK_POINTER(timer_id);

	ticks = osal_timeout_to_ticks(timeout_ms);
	if (xTimerStart((TimerHandle_t)timer_id, ticks) != pdPASS) {
		return OSAL_TIMER_ERR_INTERNAL;
	}

	return OSAL_SUCCESS;
}

osal_status_t osal_timer_reset(osal_timer_id_t timer_id, uint32_t timeout_ms)
{
	TickType_t ticks;

	OSAL_CHECK_POINTER(timer_id);

	ticks = osal_timeout_to_ticks(timeout_ms);
	if (xTimerReset((TimerHandle_t)timer_id, ticks) != pdPASS) {
		return OSAL_TIMER_ERR_INTERNAL;
	}

	return OSAL_SUCCESS;
}

osal_status_t osal_timer_stop(osal_timer_id_t timer_id, uint32_t timeout_ms)
{
	TickType_t ticks;

	OSAL_CHECK_POINTER(timer_id);

	ticks = osal_timeout_to_ticks(timeout_ms);
	if (xTimerStop((TimerHandle_t)timer_id, ticks) != pdPASS) {
		return OSAL_TIMER_ERR_INTERNAL;
	}

	return OSAL_SUCCESS;
}

bool osal_timer_delete_can_complete(osal_timer_id_t timer_id)
{
	if (timer_id == NULL) {
		return false;
	}

#if !INCLUDE_xTimerPendFunctionCall
	/* Without a way to run code in the timer service task the deletion can
	 * never be acknowledged. */
	return false;
#else
	/* A deletion completed in this call needs the timer service task to
	 * run and the caller not to be the service task itself: it is the
	 * callback context of a timer, or the scheduler has not started. */
	return osal_timer_scheduler_running() && !osal_timer_on_service_task();
#endif
}

osal_status_t osal_timer_delete(osal_timer_id_t timer_id, uint32_t timeout_ms)
{
	TimerHandle_t handle = (TimerHandle_t)timer_id;
	TickType_t ticks;
	struct osal_timer_meta *meta;
	uint32_t generation = 0u;
	bool fresh = false;
	bool retired;
	unsigned yields = 0u;

	OSAL_CHECK_POINTER(timer_id);

#if !INCLUDE_xTimerPendFunctionCall
	/* Without a way to run code in the timer service task the deletion can
	 * never be acknowledged, so none is started. */
	return OSAL_TIMER_ERR_INTERNAL;
#endif

	if (!osal_timer_delete_can_complete(timer_id)) {
		/* Nothing is queued, the timer stays alive and usable; delete it
		 * from a task context with the scheduler running instead. This
		 * is also what keeps the queued delete command from outliving a
		 * caller's static-stack buffer. */
		return OSAL_TIMER_ERR_INTERNAL;
	}

	ticks = osal_timeout_to_ticks(timeout_ms);

	/* Capture the identity of this deletion - the slot the handle
	 * names and the generation of its current arm - under the pool
	 * lock, in one piece: the lookup and the owner validation of
	 * the retirement share this lock hold, so no preemption in
	 * between can delete the timer, recycle the slot and arm it
	 * for its next owner behind this call's back. The slot and its
	 * generation are the identity of the deletion from here on,
	 * and no lookup, owner check or reclamation decision keys on
	 * the handle outside this lock hold. */
	osal_timer_meta_lock();
	meta = (struct osal_timer_meta *)pvTimerGetTimerID(handle);
	retired = (meta != NULL) &&
		  osal_timer_meta_retire_locked(meta, handle, &generation,
						&fresh);
	osal_timer_meta_unlock();

	if (!retired) {
		/* The slot does not hold a live timer named by this
		 * id any more: nothing is retired, so nothing is
		 * queued here. */
		return OSAL_ERR_INVALID_ID;
	}

	while (!fresh) {
		/* A concurrent deleter owns the delete command and the
		 * acknowledgment of this retirement: this call queues neither.
		 * Every round resolves the captured slot and its generation -
		 * never the handle, which the timer service task may have
		 * destroyed already - and a round that finds the retirement
		 * reopened takes it over in the same lock hold, so no third
		 * deleter can slip in between the classification and the
		 * takeover. */
		switch (osal_timer_meta_resolve(meta, generation)) {
		case OSAL_TIMER_META_RESULT_RETIRING:
			osal_timer_teardown_let_service_run(&yields);
			continue;
		case OSAL_TIMER_META_RESULT_REOPENED:
			/* The delete command of this arm was never queued, so
			 * the timer is alive and this call owns its handle
			 * again: it queues the delete command below, exactly
			 * like the deleter that closed admission first. */
			fresh = true;
			break;
		default:
			/* OSAL_TIMER_META_RESULT_RECLAIMED: the retirement
			 * this call waited on completed, but this call queued
			 * neither its delete command nor its acknowledgment,
			 * so it must not report the deletion - and the timer
			 * service task has destroyed the handle by now, so
			 * the id it was called with cannot be re-validated
			 * either. OSAL_TIMER_META_RESULT_REPLACED: the slot
			 * was released and armed for another timer, so this
			 * call can confirm no teardown of the timer it named.
			 * Either way nothing was queued here, and repeating
			 * the call with the same id would name that other
			 * timer, not this one. */
			return OSAL_ERR_INVALID_ID;
		}
	}

	/* This call closed admission: only it may queue the delete command of
	 * this timer, so nothing could have freed the handle yet, and the
	 * command queues while admission is closed. */
	if (xTimerDelete(handle, ticks) != pdPASS) {
		/* The delete command could not be queued: no acknowledgment
		 * is owed, so the slot is reopened before this call returns
		 * an error and the timer stays fully usable. */
		(void)osal_timer_meta_unretire(meta, generation);
		return OSAL_TIMER_ERR_INTERNAL;
	}
	/* The delete command is queued, and this call owns the only transition
	 * that makes the acknowledgment owed - only a deleter that closed
	 * admission may move the slot on to queued, so the mark cannot fail.
	 * From here on this call never returns an error and never returns
	 * before the teardown completed. */
	(void)osal_timer_meta_mark_queued(meta, generation);
	osal_timer_teardown_complete(meta, generation);
	return OSAL_SUCCESS;
}

osal_status_t osal_timer_change_period(osal_timer_id_t timer_id,
				       uint32_t new_period_ms,
				       uint32_t timeout_ms)
{
	TickType_t ticks;
	TickType_t new_ticks;

	OSAL_CHECK_POINTER(timer_id);
	ARGCHECK(new_period_ms > 0U, OSAL_TIMER_ERR_INVALID_ARGS);

	new_ticks = osal_period_to_ticks(new_period_ms);
	ticks = osal_timeout_to_ticks(timeout_ms);

	if (xTimerChangePeriod((TimerHandle_t)timer_id, new_ticks, ticks) !=
	    pdPASS) {
		return OSAL_TIMER_ERR_INTERNAL;
	}

	return OSAL_SUCCESS;
}

bool osal_timer_is_active(osal_timer_id_t timer_id)
{
	if (timer_id == NULL) {
		return false;
	}

	return (xTimerIsTimerActive((TimerHandle_t)timer_id) != pdFALSE);
}

osal_status_t osal_timer_start_from_isr(osal_timer_id_t timer_id)
{
	BaseType_t higher_priority_task_woken = pdFALSE;

	OSAL_CHECK_POINTER(timer_id);

	if (xTimerStartFromISR((TimerHandle_t)timer_id,
			       &higher_priority_task_woken) != pdPASS) {
		return OSAL_TIMER_ERR_INTERNAL;
	}

	portYIELD_FROM_ISR(higher_priority_task_woken);
	return OSAL_SUCCESS;
}

osal_status_t osal_timer_stop_from_isr(osal_timer_id_t timer_id)
{
	BaseType_t higher_priority_task_woken = pdFALSE;

	OSAL_CHECK_POINTER(timer_id);

	if (xTimerStopFromISR((TimerHandle_t)timer_id,
			      &higher_priority_task_woken) != pdPASS) {
		return OSAL_TIMER_ERR_INTERNAL;
	}

	portYIELD_FROM_ISR(higher_priority_task_woken);
	return OSAL_SUCCESS;
}

osal_status_t osal_timer_reset_from_isr(osal_timer_id_t timer_id)
{
	BaseType_t higher_priority_task_woken = pdFALSE;

	OSAL_CHECK_POINTER(timer_id);

	if (xTimerResetFromISR((TimerHandle_t)timer_id,
			       &higher_priority_task_woken) != pdPASS) {
		return OSAL_TIMER_ERR_INTERNAL;
	}

	portYIELD_FROM_ISR(higher_priority_task_woken);
	return OSAL_SUCCESS;
}

void *osal_timer_get_context(osal_timer_id_t timer_id)
{
	struct osal_timer_meta *meta;

	if (timer_id == NULL) {
		return NULL;
	}

	meta = (struct osal_timer_meta *)pvTimerGetTimerID(
		(TimerHandle_t)timer_id);
	if (meta == NULL) {
		return NULL;
	}

	/* The owner check rejects a stale handle of a deleted timer whose slot
	 * the pool handed to a new timer, so it never hands out the new
	 * owner's context. */
	return osal_timer_meta_get_context(meta, timer_id);
}

osal_status_t osal_timer_set_context(osal_timer_id_t timer_id, void *context)
{
	struct osal_timer_meta *meta;

	OSAL_CHECK_POINTER(timer_id);

	meta = (struct osal_timer_meta *)pvTimerGetTimerID(
		(TimerHandle_t)timer_id);
	if (meta == NULL) {
		return OSAL_ERR_INVALID_ID;
	}

	if (!osal_timer_meta_set_context(meta, timer_id, context)) {
		return OSAL_ERR_INVALID_ID;
	}

	return OSAL_SUCCESS;
}
