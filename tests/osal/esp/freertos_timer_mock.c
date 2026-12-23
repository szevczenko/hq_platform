#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "freertos_timer_mock.h"

struct mock_timer {
	void *timer_id;
	TimerCallbackFunction_t callback;
	TickType_t period_ticks;
	BaseType_t auto_reload;
	bool active;
	bool deleted;
	struct mock_timer *next;
};

static struct mock_timer *s_allocated;

static struct mock_timer *as_mock(TimerHandle_t timer)
{
	return (struct mock_timer *)timer;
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
	/* The timer service has not processed the queued command yet: the handle
	 * and the timer ID it points at remain readable until it does. */
	as_mock(timer)->deleted = true;
	return pdPASS;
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
	return as_mock(timer)->timer_id;
}

void freertos_mock_timer_fire(TimerHandle_t timer)
{
	struct mock_timer *mock = as_mock(timer);

	if (mock != NULL && mock->callback != NULL) {
		mock->callback(timer);
	}
}

bool freertos_mock_timer_is_deleted(TimerHandle_t timer)
{
	return as_mock(timer)->deleted;
}

void freertos_mock_reset(void)
{
	struct mock_timer *mock = s_allocated;

	while (mock != NULL) {
		struct mock_timer *next = mock->next;

		free(mock);
		mock = next;
	}
	s_allocated = NULL;
}
