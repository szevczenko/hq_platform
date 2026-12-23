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
 * lives in the shared lifetime protocol (common/osal_timer_meta.c), which
 * never frees a slot: the non-static timers take it from a static pool of
 * OSAL_TIMER_META_POOL_SIZE slots and a static-stack timer places it in the
 * caller's stack (the caller owns that memory).
 *
 * osal_timer_delete() closes the slot for admission before it queues the
 * delete command, and only returns OSAL_SUCCESS once the timer service task
 * has processed the delete and every admitted callback has returned — the
 * acknowledgment is pended behind the delete command and waited out. That
 * is what lets the caller release the callback context, and the buffer of a
 * static-stack timer, as soon as the call returns.
 *
 * Every path that cannot run that wait to completion is rejected before
 * anything is queued, so no deletion is ever left half-committed with the
 * caller unable to learn when it completes:
 *
 * - the timer service task itself (a callback deleting a timer) must not
 *   wait for room in its own command queue, and cannot observe the
 *   completion of a delete whose callback is still on its stack;
 * - before the scheduler starts, nothing processes the command queue;
 * - without INCLUDE_xTimerPendFunctionCall there is no way to run the
 *   acknowledgment in the timer service task at all.
 *
 * The remaining failure, a delete command that was queued but whose
 * acknowledgment could not be pended, is safe to retry: the retirement is
 * found again in the OSAL-owned pool (osal_timer_meta_find_retiring(),
 * which never reads through the timer handle — the service task may have
 * released it already), and the retry queues only the missing
 * acknowledgment, never a second delete. A delete command that could not
 * be queued at all re-opens the slot, leaving the timer fully usable.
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

	meta = (struct osal_timer_meta *)pvTimerGetTimerID(handle);
	if (meta == NULL) {
		return;
	}

	/* Admit under the pool lock, which snapshots the callback: a delete
	 * that lands from here on rejects the next dispatch, and the fields
	 * this one was admitted with — including the context the callback
	 * reads through osal_timer_get_context() — are neither rewritten nor
	 * released until it has returned. */
	if (!osal_timer_meta_admit(meta, handle, &callback)) {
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

/** Wait for the timer service task to acknowledge the deletion.
 *
 * Only called with the scheduler running and from a task other than the timer
 * service task, so the service task can be allowed to run: taskYIELD() when
 * it has a higher or equal priority, a tick of delay when the caller spins
 * above it. */
static void osal_timer_teardown_wait(struct osal_timer_meta *meta,
			     uint32_t generation)
{
	unsigned yields = 0u;

	while (osal_timer_meta_is_retiring(meta, generation)) {
		if (yields < OSAL_TIMER_TEARDOWN_YIELDS) {
			yields++;
			taskYIELD();
		} else {
			/* The service task has a lower priority than the
			 * caller: let it run for a tick. */
			vTaskDelay(1);
		}
	}
}

static struct osal_timer_meta *
osal_timer_create_meta(osal_stackptr_t stack_pointer, size_t stack_size)
{
	if (stack_pointer != NULL) {
		return osal_timer_meta_place(
			(uint8_t *)stack_pointer + OSAL_TIMER_STATIC_SIZE,
			stack_size - OSAL_TIMER_STATIC_SIZE);
	}

	return osal_timer_meta_alloc();
}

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

	meta = osal_timer_create_meta(stack_pointer, stack_size);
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

osal_status_t osal_timer_delete(osal_timer_id_t timer_id, uint32_t timeout_ms)
{
	TimerHandle_t handle = (TimerHandle_t)timer_id;
	TickType_t ticks;
	struct osal_timer_meta *meta;
	uint32_t generation = 0u;
	bool fresh = false;

	OSAL_CHECK_POINTER(timer_id);

#if !INCLUDE_xTimerPendFunctionCall
	/* Without a way to run code in the timer service task the deletion can
	 * never be acknowledged, so none is started. */
	return OSAL_TIMER_ERR_INTERNAL;
#endif

	ticks = osal_timeout_to_ticks(timeout_ms);

	/* A pool slot that retires for this handle belongs to a delete whose
	 * command was queued by an earlier call whose acknowledgment could not
	 * be pended. The timer service task may have processed that command
	 * and released the handle already, so the retirement is looked up in
	 * the OSAL-owned pool: the retry re-queues only the missing
	 * acknowledgment and never reads through the handle again. */
	meta = osal_timer_meta_find_retiring(handle, &generation);
	if (meta != NULL) {
		if (!osal_timer_scheduler_running() ||
		    osal_timer_on_service_task()) {
			return OSAL_TIMER_ERR_INTERNAL;
		}
		if (!osal_timer_teardown_queue(meta, generation,
					      portMAX_DELAY)) {
			return OSAL_TIMER_ERR_INTERNAL;
		}
		osal_timer_teardown_wait(meta, generation);
		return OSAL_SUCCESS;
	}

	if (!osal_timer_scheduler_running() || osal_timer_on_service_task()) {
		/* A deletion completed in this call needs the timer service task
		 * to run, which this context cannot let happen: it is the
		 * service task itself, or the scheduler has not started.
		 * Nothing is queued, the timer stays alive and usable; delete
		 * it from a task context with the scheduler running instead.
		 * This is also what keeps the queued delete command from
		 * outliving a caller's static-stack buffer. */
		return OSAL_TIMER_ERR_INTERNAL;
	}

	meta = (struct osal_timer_meta *)pvTimerGetTimerID(handle);
	if (meta == NULL) {
		return OSAL_ERR_INVALID_ID;
	}

	/* Close the slot for admission before the delete command is queued: a
	 * callback the service task delivers from here on is rejected, and the
	 * slot is not allocatable again until the service task acknowledged
	 * the delete and every admitted callback returned. A slot that
	 * retires already is a static-stack timer whose delete command is
	 * queued (its buffer is caller memory that stays readable), so this
	 * call only owes the acknowledgment. */
	if (!osal_timer_meta_retire(meta, handle, &generation, &fresh)) {
		return OSAL_ERR_INVALID_ID;
	}

	if (fresh) {
		if (xTimerDelete(handle, ticks) != pdPASS) {
			/* The delete command could not be queued: the timer is
			 * alive and stays fully usable. */
			(void)osal_timer_meta_unretire(meta, generation);
			return OSAL_TIMER_ERR_INTERNAL;
		}
	}

	/* The delete command is queued: the acknowledgment is pended behind it
	 * and waited out, which is what makes the contract of this call hold.
	 * Waiting for room in the command queue cannot fail here, because the
	 * service task drains it; if it does anyway, the delete stays queued
	 * and the retry path above completes it. */
	if (!osal_timer_teardown_queue(meta, generation, portMAX_DELAY)) {
		return OSAL_TIMER_ERR_INTERNAL;
	}

	osal_timer_teardown_wait(meta, generation);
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
