#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"

#include "osal_timer.h"
#include "osal_assert.h"
#include "osal_macro.h"

/**
 * Per-timer callback metadata: the callback the OSAL runs for a timer, the
 * context osal_timer_get_context() hands the application, and the lifetime
 * bookkeeping that keeps a straggler callback of a deleted timer from
 * reaching a slot the pool already handed to a new timer.
 *
 * xTimerDelete() only queues the delete command, so a callback the timer
 * service task is running — or is about to run — for a timer reads (and
 * dispatches through) the meta after osal_timer_delete() returned. The meta
 * is therefore never freed: the non-static timers take it from a static pool,
 * and the lifetime is generation-checked and reference-counted, all under the
 * pool lock:
 *
 * - `owner` is the TimerHandle_t that currently owns the meta. Dispatch and
 *   context access compare it against the handle they were given, so a
 *   straggler callback of a deleted timer (or a context read through a stale
 *   handle after the slot was reused) is rejected instead of dispatching the
 *   replacement timer's callback. osal_timer_delete() clears it first.
 * - `inflight` counts the dispatches that snapped the callback and have not
 *   returned yet. osal_timer_delete() may only return the slot to the pool
 *   while it is zero; otherwise it sets `quarantined` and the last dispatch's
 *   epilogue frees the slot. A quarantined slot is never handed out again
 *   until every old callback has drained, which also removes the window
 *   between the dispatch's validity check and the indirect call: a delete that
 *   lands in it cannot free the slot under the running callback's feet.
 *
 * A timer whose caller supplied a static stack keeps its meta in that stack;
 * the caller owns the memory, but the generation check protects it the same
 * way.
 */
struct osal_timer_meta {
	void (*callback)(osal_timer_id_t);
	void *context;
	TimerHandle_t owner;
	uint8_t inflight;
	bool from_pool;
	bool quarantined;
};

/** Meta slots of the timers created without a static stack; never freed. */
#define OSAL_TIMER_META_POOL_SIZE 16u
static struct osal_timer_meta s_meta_pool[OSAL_TIMER_META_POOL_SIZE];
/** Guards the pool scan of osal_timer_meta_create() and the slot release of
 * osal_timer_delete() against concurrent timer (de)creation. */
static portMUX_TYPE s_meta_pool_lock = portMUX_INITIALIZER_UNLOCKED;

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

static void osal_timer_callback(TimerHandle_t handle)
{
	struct osal_timer_meta *meta;
	void (*callback)(osal_timer_id_t);

	meta = (struct osal_timer_meta *)pvTimerGetTimerID(handle);
	if (meta == NULL) {
		return;
	}

	/* Generation-checked, reference-counted dispatch: the slot's owner
	 * must still be the timer that expired, and the pool slot stays
	 * allocated (quarantined) until this dispatch returns, so a concurrent
	 * osal_timer_delete() cannot reuse it under the running callback. */
	taskENTER_CRITICAL(&s_meta_pool_lock);
	if (meta->owner != handle || meta->callback == NULL) {
		taskEXIT_CRITICAL(&s_meta_pool_lock);
		return;
	}
	meta->inflight++;
	callback = meta->callback;
	taskEXIT_CRITICAL(&s_meta_pool_lock);

	callback((osal_timer_id_t)handle);

	taskENTER_CRITICAL(&s_meta_pool_lock);
	meta->inflight--;
	if (meta->inflight == 0u && meta->quarantined) {
		/* The delete that quarantined the slot could not free it while
		 * this callback was running; the slot is pool-reusable now. */
		meta->callback = NULL;
		meta->context = NULL;
		meta->owner = NULL;
		meta->quarantined = false;
		meta->from_pool = false;
	}
	taskEXIT_CRITICAL(&s_meta_pool_lock);
}

static struct osal_timer_meta *
osal_timer_meta_create(osal_stackptr_t stack_pointer, size_t stack_size)
{
	if (stack_pointer != NULL) {
		uint8_t *base = (uint8_t *)stack_pointer;
		uintptr_t addr = (uintptr_t)(base + OSAL_TIMER_STATIC_SIZE);
		uintptr_t align = sizeof(void *);
		uintptr_t end = (uintptr_t)base + stack_size;

		addr = (addr + (align - 1U)) & ~(align - 1U);
		if (addr + sizeof(struct osal_timer_meta) <= end) {
			struct osal_timer_meta *meta =
				(struct osal_timer_meta *)addr;

			memset(meta, 0, sizeof(*meta));
			return meta;
		}
	}

	/* The pool scan is a critical section: two tasks creating a timer at
	 * the same time must not be handed the same slot (malloc, which the
	 * scan replaces, is thread-safe in ESP-IDF). */
	taskENTER_CRITICAL(&s_meta_pool_lock);
	for (size_t index = 0; index < OSAL_TIMER_META_POOL_SIZE;
	     index++) {
		struct osal_timer_meta *meta = &s_meta_pool[index];

		if (!meta->from_pool) {
			memset(meta, 0, sizeof(*meta));
			meta->from_pool = true;
			taskEXIT_CRITICAL(&s_meta_pool_lock);
			return meta;
		}
	}
	taskEXIT_CRITICAL(&s_meta_pool_lock);
	return NULL;
}

/**
 * Invalidate a meta after osal_timer_delete() queued the timer's deletion.
 *
 * The generation is invalidated first — under the pool lock — so no callback
 * the timer service task still runs for the deleted timer dispatches or hands
 * out the context, even after the pool hands the slot to a new timer. A pool
 * slot is returned to the pool only when no dispatch is running for it; while
 * one is, it is quarantined and the last dispatch's epilogue frees it. The
 * slot memory itself is never freed.
 */
static void osal_timer_meta_release(struct osal_timer_meta *meta)
{
	if (meta == NULL) {
		return;
	}

	taskENTER_CRITICAL(&s_meta_pool_lock);
	meta->owner = NULL;
	if (meta->from_pool) {
		if (meta->inflight == 0u) {
			meta->callback = NULL;
			meta->context = NULL;
			meta->from_pool = false;
		} else {
			meta->quarantined = true;
		}
	}
	taskEXIT_CRITICAL(&s_meta_pool_lock);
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

	meta = osal_timer_meta_create(stack_pointer, stack_size);
	if (meta == NULL) {
		return OSAL_ERROR;
	}

	meta->callback = callback;
	meta->context = callback_arg;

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
		osal_timer_meta_release(meta);
		return OSAL_ERROR;
	}

	/* Publish the generation: from here on the dispatch accepts callbacks
	 * for this timer only. The timer is not started yet, so no callback
	 * can race the assignment. */
	meta->owner = timer;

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
	TickType_t ticks;
	struct osal_timer_meta *meta;

	OSAL_CHECK_POINTER(timer_id);

	meta = (struct osal_timer_meta *)pvTimerGetTimerID(
		(TimerHandle_t)timer_id);
	ticks = osal_timeout_to_ticks(timeout_ms);

	if (xTimerDelete((TimerHandle_t)timer_id, ticks) != pdPASS) {
		return OSAL_TIMER_ERR_INTERNAL;
	}

	/* xTimerDelete() only queued the delete command: a callback the timer
	 * service task still runs for this timer - or is about to run - reads
	 * the meta after this return. The generation is invalidated and the
	 * slot is quarantined until those callbacks have drained; see
	 * osal_timer_meta_release(). */
	osal_timer_meta_release(meta);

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
	void *context = NULL;

	if (timer_id == NULL) {
		return NULL;
	}

	meta = (struct osal_timer_meta *)pvTimerGetTimerID(
		(TimerHandle_t)timer_id);
	if (meta == NULL) {
		return NULL;
	}

	/* Generation check under the pool lock: a stale handle of a deleted
	 * timer whose slot the pool already reused must not hand out the
	 * replacement timer's context. */
	taskENTER_CRITICAL(&s_meta_pool_lock);
	if (meta->owner == (TimerHandle_t)timer_id) {
		context = meta->context;
	}
	taskEXIT_CRITICAL(&s_meta_pool_lock);

	return context;
}

osal_status_t osal_timer_set_context(osal_timer_id_t timer_id, void *context)
{
	struct osal_timer_meta *meta;
	osal_status_t status = OSAL_ERR_INVALID_ID;

	OSAL_CHECK_POINTER(timer_id);

	meta = (struct osal_timer_meta *)pvTimerGetTimerID(
		(TimerHandle_t)timer_id);
	if (meta == NULL) {
		return OSAL_ERR_INVALID_ID;
	}

	taskENTER_CRITICAL(&s_meta_pool_lock);
	if (meta->owner == (TimerHandle_t)timer_id) {
		meta->context = context;
		status = OSAL_SUCCESS;
	}
	taskEXIT_CRITICAL(&s_meta_pool_lock);

	return status;
}
