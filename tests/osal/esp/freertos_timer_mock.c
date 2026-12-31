#define _GNU_SOURCE

#include <pthread.h>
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
 * target, so a backend that reads through a destroyed handle fails. A new
 * dynamic timer takes the destroyed storage first, letting it reuse the
 * stale handle's address deterministically. */
struct mock_deleted {
	TimerHandle_t handle;
	struct mock_deleted *next;
};

static struct mock_timer *s_allocated;
/** Storage of the dynamic timers the service task destroyed: poisoned and
 * put back into the allocator's pool, so the next dynamic timer reuses the
 * stale handle's address. */
static struct mock_timer *s_free;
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

/** A gate the test parks the deleting task with: xTimerDelete() calls it right
 * before it queues the delete command. */
static void (*s_delete_park)(void *arg);
static void *s_delete_park_arg;

/** A gate the test parks the deleting task with: xTimerPendFunctionCall()
 * calls it right before it queues a command, so the test can hold the task in
 * the window between the queued delete command and its acknowledgment. */
static void (*s_pend_park)(void *arg);
static void *s_pend_park_arg;

/** A gate the test parks a yielding task with: taskYIELD() calls it once,
 * before it lets the timer service task run, so the test can hold a waiting
 * deleter in its resolution spin while it drives the backend itself. */
static void (*s_yield_park)(void *arg);
static void *s_yield_park_arg;

/** Delete commands the mock queued, acknowledgments it accepted and the times
 * the service task was given the CPU. */
static size_t s_delete_commands;
static size_t s_pend_calls;
static size_t s_service_steps;

/* The host test can drive the backend from two tasks at once (the concurrent
 * deleters regressions), so the mock state and the critical sections of the
 * backend are real recursive mutexes here. Lock order: the backend takes a
 * critical section only for a handful of instructions and, while it holds
 * one, only calls pvTimerGetTimerID() - so mock state may be read under the
 * critical-section lock. The mock never holds its own lock while calling
 * into the backend (a pended function, a timer callback): those run with
 * the mock lock released below, so no thread ever waits for the critical
 * section lock while holding the mock lock. */
static pthread_mutex_t s_mock_state_lock;
static pthread_mutex_t s_critical_lock;
/** Serializes the timer service task's execution: a task that gives the
 * service task the CPU (taskYIELD()/vTaskDelay()) and a test driving it with
 * freertos_mock_service_step() must not execute a queued command concurrently,
 * or the test could observe a command popped but not run yet. */
static pthread_mutex_t s_service_lock;
static pthread_once_t s_locks_once = PTHREAD_ONCE_INIT;

static void mock_locks_init(void)
{
	pthread_mutexattr_t attr;

	(void)pthread_mutexattr_init(&attr);
	(void)pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	(void)pthread_mutex_init(&s_mock_state_lock, &attr);
	(void)pthread_mutex_init(&s_critical_lock, &attr);
	(void)pthread_mutex_init(&s_service_lock, &attr);
	(void)pthread_mutexattr_destroy(&attr);
}

static void service_lock(void)
{
	(void)pthread_once(&s_locks_once, mock_locks_init);
	(void)pthread_mutex_lock(&s_service_lock);
}

static void service_unlock(void)
{
	(void)pthread_mutex_unlock(&s_service_lock);
}

static void mock_lock(void)
{
	(void)pthread_once(&s_locks_once, mock_locks_init);
	(void)pthread_mutex_lock(&s_mock_state_lock);
}

static void mock_unlock(void)
{
	(void)pthread_mutex_unlock(&s_mock_state_lock);
}

/** The critical section of the backend: on ESP-IDF a spinlock that may nest,
 * here a recursive mutex, so a second task is really excluded. */
void freertos_mock_enter_critical(portMUX_TYPE *mux)
{
	(void)mux;
	(void)pthread_once(&s_locks_once, mock_locks_init);
	(void)pthread_mutex_lock(&s_critical_lock);
}

void freertos_mock_exit_critical(portMUX_TYPE *mux)
{
	(void)mux;
	(void)pthread_mutex_unlock(&s_critical_lock);
}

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
 * address again: the caller reused a static buffer, or the next dynamic
 * timer took the destroyed storage from the mock's free list. */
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

/** Run everything the service task has queued, in the order it was queued.
 *
 * The mock lock is taken per command only: a pended function runs in the
 * timer service task, which the backend reaches through its own locks (the
 * metadata pool lock), so the mock lock must never be held while one runs. */
static void run_pended(void)
{
	service_lock();
	for (;;) {
		struct mock_pended *pended;

		mock_lock();
		pended = s_pended_head;
		if (pended == NULL) {
			mock_unlock();
			break;
		}
		s_pended_head = pended->next;
		if (s_pended_head == NULL) {
			s_pended_tail = NULL;
		}
		s_pended_used--;
		mock_unlock();

		pended->function(pended->param1, pended->param2);
		free(pended);
	}
	service_unlock();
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

	mock_lock();
	if (mock == NULL || as_deleted((TimerHandle_t)param1) != NULL) {
		mock_unlock();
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
	 * that reads through a destroyed handle gets garbage and fails instead
	 * of seeing stale-but-plausible data. Dynamic storage goes back to the
	 * allocator's pool and is handed to the next dynamic timer, reusing the
	 * stale handle's address. */
	memset(mock, 0xA5, sizeof(*mock));
	if (!was_static) {
		mock->next = s_free;
		s_free = mock;
	}
	mock_unlock();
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
	struct mock_timer *mock;

	(void)name;
	mock_lock();
	if (s_free != NULL) {
		mock = s_free;
		s_free = mock->next;
	} else {
		mock = malloc(sizeof(*mock));
		if (mock == NULL) {
			mock_unlock();
			return NULL;
		}
	}

	init_mock(mock, timer_id, callback, period_in_ticks, auto_reload);
	mock->next = s_allocated;
	s_allocated = mock;
	graveyard_remove((TimerHandle_t)mock);
	mock_unlock();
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

	mock_lock();
	mock = as_mock((TimerHandle_t)static_timer);
	init_mock(mock, timer_id, callback, period_in_ticks, auto_reload);
	mock->is_static = true;
	graveyard_remove((TimerHandle_t)static_timer);
	mock_unlock();
	return (TimerHandle_t)mock;
}

BaseType_t xTimerStart(TimerHandle_t timer, TickType_t wait_ticks)
{
	(void)wait_ticks;
	if (timer == NULL) {
		return pdFAIL;
	}
	mock_lock();
	as_mock(timer)->active = true;
	mock_unlock();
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
	mock_lock();
	as_mock(timer)->active = false;
	mock_unlock();
	return pdPASS;
}

BaseType_t xTimerDelete(TimerHandle_t timer, TickType_t wait_ticks)
{
	void (*park)(void *);
	void *park_arg;
	BaseType_t queued;

	(void)wait_ticks;
	if (timer == NULL) {
		return pdFAIL;
	}

	/* The park hook runs before the command is queued, with the mock state
	 * released: it holds the deleting task in the window between closing
	 * admission and queueing the delete command, and the other task has to
	 * be able to drive the mock meanwhile. */
	mock_lock();
	park = s_delete_park;
	park_arg = s_delete_park_arg;
	s_delete_park = NULL;
	s_delete_park_arg = NULL;
	if (park != NULL) {
		mock_unlock();
		park(park_arg);
		mock_lock();
	}

	/* Like the real one, the delete only queues a command: the timer keeps
	 * existing (and expiring) until the timer service task processes it,
	 * and it occupies a slot of the timer command queue until then. */
	queued = queue_command(mock_service_delete, timer, 0u);
	if (queued == pdPASS) {
		s_delete_commands++;
	}
	mock_unlock();
	return queued;
}

BaseType_t xTimerChangePeriod(TimerHandle_t timer, TickType_t new_period_ticks,
			      TickType_t wait_ticks)
{
	(void)wait_ticks;
	if (timer == NULL) {
		return pdFAIL;
	}
	mock_lock();
	as_mock(timer)->period_ticks = new_period_ticks;
	as_mock(timer)->active = true;
	mock_unlock();
	return pdPASS;
}

BaseType_t xTimerIsTimerActive(TimerHandle_t timer)
{
	BaseType_t active;

	if (timer == NULL) {
		return pdFALSE;
	}
	mock_lock();
	active = as_mock(timer)->active ? pdTRUE : pdFALSE;
	mock_unlock();
	return active;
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
	const struct mock_deleted *deleted;
	void *timer_id;

	mock_lock();
	deleted = as_deleted(timer);
	if (deleted != NULL) {
		/* The handle names memory the timer service task released: a
		 * read through it yields garbage, not the metadata the
		 * destroyed timer used to carry. A backend that survives must
		 * therefore never read through a destroyed handle - a retry
		 * that does gets a garbage pointer and fails. */
		mock_unlock();
		return (void *)0xA5A5A5A5A5A5A5A5ull;
	}

	timer_id = (timer != NULL) ? as_mock(timer)->timer_id : NULL;
	mock_unlock();
	return timer_id;
}

BaseType_t xTimerPendFunctionCall(PendedFunction_t function, void *param1,
				  uint32_t param2, TickType_t wait_ticks)
{
	void (*park)(void *);
	void *park_arg;

	(void)wait_ticks;
	if (function == NULL) {
		return pdFAIL;
	}

	mock_lock();
	/* The command queue is full: the pend fails whatever it waits, which
	 * is what makes a full queue deterministic to test. */
	if (s_pended_used >= s_pended_capacity) {
		mock_unlock();
		return pdFAIL;
	}

	/* The pend park runs before the command is queued, with the mock state
	 * released: it holds the deleting task in the window between the queued
	 * delete command and its acknowledgment, and the test can drive the
	 * service task meanwhile. */
	park = s_pend_park;
	park_arg = s_pend_park_arg;
	s_pend_park = NULL;
	s_pend_park_arg = NULL;
	if (park != NULL) {
		mock_unlock();
		park(park_arg);
		mock_lock();
	}

	/* The service task runs a pended function as soon as it gets the CPU:
	 * immediately when it is idle - after the commands queued before it,
	 * like the real service task that works the queue in order - after the
	 * callback it is running when a timer callback pends (or while the test
	 * holds the service task). The commands run with the mock lock
	 * released: they reach into the backend, which takes its own locks. */
	if (s_current_task == NULL && !s_pended_held) {
		s_pend_calls++;
		mock_unlock();
		service_lock();
		run_pended();
		function(param1, param2);
		service_unlock();
		return pdPASS;
	}

	{
		BaseType_t queued =
			queue_command(function, param1, param2);

		if (queued == pdPASS) {
			s_pend_calls++;
		}
		mock_unlock();
		return queued;
	}
}

TaskHandle_t xTimerGetTimerDaemonTaskHandle(void)
{
	return (TaskHandle_t)&s_service_task_marker;
}

BaseType_t xTaskGetSchedulerState(void)
{
	BaseType_t state;

	mock_lock();
	state = s_scheduler_running ? taskSCHEDULER_RUNNING :
				      taskSCHEDULER_NOT_STARTED;
	mock_unlock();
	return state;
}

TaskHandle_t xTaskGetCurrentTaskHandle(void)
{
	TaskHandle_t current;

	mock_lock();
	if (s_current_task != NULL) {
		current = s_current_task;
	} else {
		current = (TaskHandle_t)&s_other_task_marker;
	}
	mock_unlock();
	return current;
}

void taskYIELD(void)
{
	void (*park)(void *);
	void *park_arg;
	bool held;

	mock_lock();
	s_service_steps++;
	park = s_yield_park;
	park_arg = s_yield_park_arg;
	s_yield_park = NULL;
	s_yield_park_arg = NULL;
	held = s_pended_held;
	mock_unlock();

	/* The park hook holds the yielding task with the mock state released,
	 * so a test can drive the timer service task meanwhile. */
	if (park != NULL) {
		park(park_arg);
	}

	if (!held) {
		run_pended();
	}
}

void vTaskDelay(TickType_t ticks)
{
	(void)ticks;
	mock_lock();
	s_service_steps++;
	mock_unlock();
	run_pended();
}

void freertos_mock_timer_fire(TimerHandle_t timer)
{
	TaskHandle_t previous;
	TimerCallbackFunction_t callback;
	bool held;

	mock_lock();
	if (as_deleted(timer) != NULL) {
		/* The service task destroyed this timer already: on the target
		 * it can no longer dispatch a callback of it, and the destroyed
		 * handle yields garbage, so there is nothing to deliver. */
		mock_unlock();
		return;
	}

	/* The handle names a live timer, or a buffer its caller reused for a
	 * new one (which re-initialized it). */
	callback = (timer != NULL) ? as_mock(timer)->callback : NULL;
	if (callback == NULL) {
		mock_unlock();
		return;
	}

	/* The service task runs the callback - with the mock lock released,
	 * because the callback reaches into the backend - and picks the queued
	 * commands up again once it returned. */
	previous = s_current_task;
	s_current_task = (TaskHandle_t)&s_service_task_marker;
	held = s_pended_held;
	mock_unlock();

	callback(timer);

	mock_lock();
	s_current_task = previous;
	mock_unlock();
	if (!held) {
		run_pended();
	}
}

void freertos_mock_hold_pended(bool hold)
{
	mock_lock();
	s_pended_held = hold;
	mock_unlock();
}

void freertos_mock_set_pended_capacity(size_t capacity)
{
	mock_lock();
	s_pended_capacity = capacity;
	mock_unlock();
}

void freertos_mock_park_delete(void (*park)(void *arg), void *arg)
{
	mock_lock();
	s_delete_park = park;
	s_delete_park_arg = arg;
	mock_unlock();
}

void freertos_mock_park_pend(void (*park)(void *arg), void *arg)
{
	mock_lock();
	s_pend_park = park;
	s_pend_park_arg = arg;
	mock_unlock();
}

void freertos_mock_park_yield(void (*park)(void *arg), void *arg)
{
	mock_lock();
	s_yield_park = park;
	s_yield_park_arg = arg;
	mock_unlock();
}

size_t freertos_mock_pended_count(void)
{
	size_t count;

	mock_lock();
	count = s_pended_used;
	mock_unlock();
	return count;
}

size_t freertos_mock_delete_commands(void)
{
	size_t count;

	mock_lock();
	count = s_delete_commands;
	mock_unlock();
	return count;
}

size_t freertos_mock_pend_calls(void)
{
	size_t count;

	mock_lock();
	count = s_pend_calls;
	mock_unlock();
	return count;
}

size_t freertos_mock_service_steps(void)
{
	size_t count;

	mock_lock();
	count = s_service_steps;
	mock_unlock();
	return count;
}

/* Run exactly one queued command in the timer service task, whatever it is.
 * Lets a test process the delete command and the acknowledgment pended behind
 * it separately, so the window between the two - the handle is destroyed,
 * the retirement is still resolving - is deterministic to hit. */
void freertos_mock_service_step(void)
{
	struct mock_pended *pended;
	TaskHandle_t previous;

	service_lock();
	mock_lock();
	pended = s_pended_head;
	if (pended == NULL) {
		mock_unlock();
		service_unlock();
		return;
	}
	s_pended_head = pended->next;
	if (s_pended_head == NULL) {
		s_pended_tail = NULL;
	}
	s_pended_used--;
	previous = s_current_task;
	s_current_task = (TaskHandle_t)&s_service_task_marker;
	mock_unlock();

	/* Runs with the mock lock released: the command reaches into the
	 * backend, which takes its own locks. */
	pended->function(pended->param1, pended->param2);
	free(pended);

	mock_lock();
	s_current_task = previous;
	s_service_steps++;
	mock_unlock();
	service_unlock();
}

void freertos_mock_set_scheduler_running(bool running)
{
	mock_lock();
	s_scheduler_running = running;
	mock_unlock();
}

bool freertos_mock_timer_is_deleted(TimerHandle_t timer)
{
	bool deleted;

	mock_lock();
	/* True once the timer service task processed the delete command; a
	 * handle that was only queued for deletion still names a live timer. */
	deleted = (as_deleted(timer) != NULL);
	mock_unlock();
	return deleted;
}

void freertos_mock_reset(void)
{
	struct mock_timer *mock;
	struct mock_deleted *deleted;

	/* Let the service task finish what was queued while the timers it
	 * refers to still exist. */
	run_pended();

	mock_lock();

	mock = s_allocated;
	while (mock != NULL) {
		struct mock_timer *next = mock->next;

		free(mock);
		mock = next;
	}
	s_allocated = NULL;

	mock = s_free;
	while (mock != NULL) {
		struct mock_timer *next = mock->next;

		free(mock);
		mock = next;
	}
	s_free = NULL;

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
	s_delete_park = NULL;
	s_delete_park_arg = NULL;
	s_pend_park = NULL;
	s_pend_park_arg = NULL;
	s_yield_park = NULL;
	s_yield_park_arg = NULL;
	s_delete_commands = 0u;
	s_pend_calls = 0u;
	s_service_steps = 0u;

	mock_unlock();
}
