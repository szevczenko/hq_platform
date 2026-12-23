#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "freertos_timer_mock.h"

struct mock_timer {
	void *timer_id;
	TimerCallbackFunction_t callback;
	TickType_t period_ticks;
	BaseType_t auto_reload;
	bool active;
	/** The struct lives in the caller's StaticTimer_t buffer, not in
	 * storage the mock owns and may free. */
	bool is_static;
	struct mock_timer *next;
};

/** A function the timer service task still has to run. */
struct mock_pended {
	PendedFunction_t function;
	void *param1;
	uint32_t param2;
	struct mock_pended *next;
};

/** A timer whose delete the service task processed: the handle is destroyed
 * - reads through it yield garbage, like the freed memory it names on the
 * target, so a backend that reads through a destroyed handle fails. The
 * destroyed storage is quarantined until freertos_mock_reset(): returning it
 * to the allocator would let a new timer take the stale address, which would
 * alias the two and make the destroyed-handle semantics undeterministic. */
struct mock_deleted {
	TimerHandle_t handle;
	struct mock_deleted *next;
};

static struct mock_timer *s_allocated;
/** Storage of the timers the service task destroyed: poisoned, off the
 * allocated list, and freed only by freertos_mock_reset(). */
static struct mock_timer *s_destroyed;
static struct mock_deleted *s_deleted;
static struct mock_pended *s_pended_head;
static struct mock_pended *s_pended_tail;
/** Slots of the simulated timer command queue in use, and its capacity. */
static size_t s_pended_used;
static size_t s_pended_capacity = (size_t)-1;

/** Stands for the timer service task, and for any other task. */
static uint8_t s_service_task_marker;
static uint8_t s_other_task_marker;
/** Set while the mock runs a timer callback, i.e. inside the service task. */
static TaskHandle_t s_current_task;
static bool s_scheduler_running = true;
static bool s_pended_held;

static struct mock_timer *as_mock(TimerHandle_t timer)
{
	return (struct mock_timer *)timer;
}

static const struct mock_deleted *as_deleted(TimerHandle_t timer)
{
	const struct mock_deleted *entry;

	for (entry = s_deleted; entry != NULL; entry = entry->next) {
		if (entry->handle == timer) {
			return entry;
		}
	}

	return NULL;
}

/** A timer created at an address a destroyed one used to have owns that
 * address again - the caller reused a static buffer, or the mock never
 * returns destroyed dynamic storage, so this only happens for the former. */
static void graveyard_remove(TimerHandle_t timer)
{
	struct mock_deleted **link = &s_deleted;

	while (*link != NULL) {
		if ((*link)->handle == timer) {
			struct mock_deleted *gone = *link;

			*link = gone->next;
			free(gone);
			return;
		}
		link = &(*link)->next;
	}
}

/** Run everything the service task has queued, in the order it was queued. */
static void run_pended(void)
{
	while (s_pended_head != NULL) {
		struct mock_pended *pended = s_pended_head;

		s_pended_head = pended->next;
		if (s_pended_head == NULL) {
			s_pended_tail = NULL;
		}
		s_pended_used--;
		pended->function(pended->param1, pended->param2);
		free(pended);
	}
}

/** The timer service task processes a queued delete command: the timer stops
 * existing and its handle is destroyed - the contents are poisoned, so a
 * backend that reads through a destroyed handle gets garbage and fails
 * instead of seeing stale-but-plausible data. */
static void mock_service_delete(void *param1, uint32_t param2)
{
	struct mock_timer *mock = as_mock((TimerHandle_t)param1);
	struct mock_timer **link = &s_allocated;
	struct mock_deleted *deleted;
	bool was_static;

	(void)param2;

	if (mock == NULL || as_deleted((TimerHandle_t)param1) != NULL) {
		return;
	}

	was_static = mock->is_static;

	deleted = malloc(sizeof(*deleted));
	if (deleted == NULL) {
		abort();
	}
	deleted->handle = (TimerHandle_t)param1;
	deleted->next = s_deleted;
	s_deleted = deleted;

	while (*link != NULL && *link != mock) {
		link = &(*link)->next;
	}
	if (*link != NULL) {
		*link = mock->next;
	}

	/* The handle stops existing: its contents are poisoned, so a backend
	 * that reads through a destroyed handle gets garbage and fails
	 * instead of seeing stale-but-plausible data. The storage is
	 * quarantined until freertos_mock_reset() - returning it to the
	 * allocator would let a new timer take the stale address, which would
	 * alias the two and make the straggler simulations undeterministic. */
	memset(mock, 0xA5, sizeof(*mock));
	if (!was_static) {
		mock->next = s_destroyed;
		s_destroyed = mock;
	}
}

static void init_mock(struct mock_timer *mock, void *timer_id,
		      TimerCallbackFunction_t callback,
		      TickType_t period_ticks, BaseType_t auto_reload)
{
	memset(mock, 0, sizeof(*mock));
	mock->timer_id = timer_id;
	mock->callback = callback;
	mock->period_ticks = period_ticks;
	mock->auto_reload = auto_reload;
}

static BaseType_t queue_command(PendedFunction_t function, void *param1,
				uint32_t param2)
{
	struct mock_pended *pended;

	/* The command queue is full: the command fails whatever it waits,
	 * which is what makes a full queue deterministic to test. */
	if (s_pended_used >= s_pended_capacity) {
		return pdFAIL;
	}

	pended = malloc(sizeof(*pended));
	if (pended == NULL) {
		return pdFAIL;
	}
	pended->function = function;
	pended->param1 = param1;
	pended->param2 = param2;
	pended->next = NULL;
	if (s_pended_tail != NULL) {
		s_pended_tail->next = pended;
	} else {
		s_pended_head = pended;
	}
	s_pended_tail = pended;
	s_pended_used++;
	return pdPASS;
}

TimerHandle_t xTimerCreate(const char *name, TickType_t period_in_ticks,
			   BaseType_t auto_reload, void *timer_id,
			   TimerCallbackFunction_t callback)
{
	struct mock_timer *mock = malloc(sizeof(*mock));

	(void)name;
	if (mock == NULL) {
		return NULL;
	}

	init_mock(mock, timer_id, callback, period_in_ticks, auto_reload);
	mock->next = s_allocated;
	s_allocated = mock;
	graveyard_remove((TimerHandle_t)mock);
	return (TimerHandle_t)mock;
}

TimerHandle_t xTimerCreateStatic(const char *name, TickType_t period_in_ticks,
				 BaseType_t auto_reload, void *timer_id,
				 TimerCallbackFunction_t callback,
				 StaticTimer_t *static_timer)
{
	struct mock_timer *mock;

	(void)name;
	if (static_timer == NULL) {
		return NULL;
	}

	mock = as_mock((TimerHandle_t)static_timer);
	init_mock(mock, timer_id, callback, period_in_ticks, auto_reload);
	mock->is_static = true;
	graveyard_remove((TimerHandle_t)static_timer);
	return (TimerHandle_t)mock;
}

BaseType_t xTimerStart(TimerHandle_t timer, TickType_t wait_ticks)
{
	(void)wait_ticks;
	if (timer == NULL) {
		return pdFAIL;
	}
	as_mock(timer)->active = true;
	return pdPASS;
}

BaseType_t xTimerReset(TimerHandle_t timer, TickType_t wait_ticks)
{
	return xTimerStart(timer, wait_ticks);
}

BaseType_t xTimerStop(TimerHandle_t timer, TickType_t wait_ticks)
{
	(void)wait_ticks;
	if (timer == NULL) {
		return pdFAIL;
	}
	as_mock(timer)->active = false;
	return pdPASS;
}

BaseType_t xTimerDelete(TimerHandle_t timer, TickType_t wait_ticks)
{
	(void)wait_ticks;
	if (timer == NULL) {
		return pdFAIL;
	}
	/* Like the real one, the delete only queues a command: the timer keeps
	 * existing (and expiring) until the timer service task processes it,
	 * and it occupies a slot of the timer command queue until then. */
	return queue_command(mock_service_delete, timer, 0u);
}

BaseType_t xTimerChangePeriod(TimerHandle_t timer, TickType_t new_period_ticks,
			      TickType_t wait_ticks)
{
	(void)wait_ticks;
	if (timer == NULL) {
		return pdFAIL;
	}
	as_mock(timer)->period_ticks = new_period_ticks;
	as_mock(timer)->active = true;
	return pdPASS;
}

BaseType_t xTimerIsTimerActive(TimerHandle_t timer)
{
	if (timer == NULL) {
		return pdFALSE;
	}
	return as_mock(timer)->active ? pdTRUE : pdFALSE;
}

BaseType_t xTimerStartFromISR(TimerHandle_t timer,
			      BaseType_t *higher_priority_task_woken)
{
	if (higher_priority_task_woken != NULL) {
		*higher_priority_task_woken = pdFALSE;
	}
	return xTimerStart(timer, 0u);
}

BaseType_t xTimerStopFromISR(TimerHandle_t timer,
			     BaseType_t *higher_priority_task_woken)
{
	if (higher_priority_task_woken != NULL) {
		*higher_priority_task_woken = pdFALSE;
	}
	return xTimerStop(timer, 0u);
}

BaseType_t xTimerResetFromISR(TimerHandle_t timer,
			      BaseType_t *higher_priority_task_woken)
{
	if (higher_priority_task_woken != NULL) {
		*higher_priority_task_woken = pdFALSE;
	}
	return xTimerReset(timer, 0u);
}

void *pvTimerGetTimerID(TimerHandle_t timer)
{
	const struct mock_deleted *deleted = as_deleted(timer);

	if (deleted != NULL) {
		/* The handle names memory the timer service task released: a
		 * read through it yields garbage, not the metadata the
		 * destroyed timer used to carry. A backend that survives must
		 * therefore never read through a destroyed handle - a retry
		 * that does gets a garbage pointer and fails. */
		return (void *)0xA5A5A5A5A5A5A5A5ull;
	}

	return as_mock(timer)->timer_id;
}

BaseType_t xTimerPendFunctionCall(PendedFunction_t function, void *param1,
				  uint32_t param2, TickType_t wait_ticks)
{
	(void)wait_ticks;
	if (function == NULL) {
		return pdFAIL;
	}

	/* The command queue is full: the pend fails whatever it waits, which
	 * is what makes a full queue deterministic to test. */
	if (s_pended_used >= s_pended_capacity) {
		return pdFAIL;
	}

	/* The service task runs a pended function as soon as it gets the CPU:
	 * immediately when it is idle - after the commands queued before it,
	 * like the real service task that works the queue in order - after the
	 * callback it is running when a timer callback pends (or while the test
	 * holds the service task). */
	if (s_current_task == NULL && !s_pended_held) {
		run_pended();
		function(param1, param2);
		return pdPASS;
	}

	return queue_command(function, param1, param2);
}

TaskHandle_t xTimerGetTimerDaemonTaskHandle(void)
{
	return (TaskHandle_t)&s_service_task_marker;
}

BaseType_t xTaskGetSchedulerState(void)
{
	return s_scheduler_running ? taskSCHEDULER_RUNNING :
				     taskSCHEDULER_NOT_STARTED;
}

TaskHandle_t xTaskGetCurrentTaskHandle(void)
{
	if (s_current_task != NULL) {
		return s_current_task;
	}
	return (TaskHandle_t)&s_other_task_marker;
}

void taskYIELD(void)
{
	if (!s_pended_held) {
		run_pended();
	}
}

void vTaskDelay(TickType_t ticks)
{
	(void)ticks;
	run_pended();
}

void freertos_mock_timer_fire(TimerHandle_t timer)
{
	const struct mock_deleted *deleted = as_deleted(timer);
	struct mock_timer *mock = as_mock(timer);
	TaskHandle_t previous = s_current_task;
	TimerCallbackFunction_t callback;

	if (deleted != NULL) {
		/* The service task destroyed this timer already: on the target
		 * it can no longer dispatch a callback of it, and the destroyed
		 * handle yields garbage, so there is nothing to deliver. */
		return;
	}

	/* The handle names a live timer, or a buffer its caller reused for a
	 * new one (which re-initialized it). */
	callback = (mock != NULL) ? mock->callback : NULL;
	if (callback == NULL) {
		return;
	}

	/* The service task runs the callback, and picks the queued commands up
	 * again once it returned. */
	s_current_task = (TaskHandle_t)&s_service_task_marker;
	callback(timer);
	s_current_task = previous;
	if (!s_pended_held) {
		run_pended();
	}
}

void freertos_mock_hold_pended(bool hold)
{
	s_pended_held = hold;
}

void freertos_mock_set_pended_capacity(size_t capacity)
{
	s_pended_capacity = capacity;
}

size_t freertos_mock_pended_count(void)
{
	return s_pended_used;
}

void freertos_mock_set_scheduler_running(bool running)
{
	s_scheduler_running = running;
}

bool freertos_mock_timer_is_deleted(TimerHandle_t timer)
{
	/* True once the timer service task processed the delete command; a
	 * handle that was only queued for deletion still names a live timer. */
	return as_deleted(timer) != NULL;
}

void freertos_mock_reset(void)
{
	struct mock_timer *mock;
	struct mock_deleted *deleted;

	/* Let the service task finish what was queued while the timers it
	 * refers to still exist. */
	run_pended();

	mock = s_allocated;
	while (mock != NULL) {
		struct mock_timer *next = mock->next;

		free(mock);
		mock = next;
	}
	s_allocated = NULL;

	mock = s_destroyed;
	while (mock != NULL) {
		struct mock_timer *next = mock->next;

		free(mock);
		mock = next;
	}
	s_destroyed = NULL;

	deleted = s_deleted;
	while (deleted != NULL) {
		struct mock_deleted *next = deleted->next;

		free(deleted);
		deleted = next;
	}
	s_deleted = NULL;

	s_pended_held = false;
	s_scheduler_running = true;
	s_current_task = NULL;
	s_pended_capacity = (size_t)-1;
}
