/* Host test double for the FreeRTOS software-timer API. */
#ifndef MOCK_FREERTOS_TIMERS_H
#define MOCK_FREERTOS_TIMERS_H

#include "FreeRTOS.h"

typedef void *TimerHandle_t;
typedef void (*TimerCallbackFunction_t)(TimerHandle_t);

typedef struct StaticTimer {
	void *storage[16];
} StaticTimer_t;

TimerHandle_t xTimerCreate(const char *name,
			   TickType_t period_in_ticks,
			   BaseType_t auto_reload,
			   void *timer_id,
			   TimerCallbackFunction_t callback);
TimerHandle_t xTimerCreateStatic(const char *name,
				 TickType_t period_in_ticks,
				 BaseType_t auto_reload,
				 void *timer_id,
				 TimerCallbackFunction_t callback,
				 StaticTimer_t *static_timer);
BaseType_t xTimerStart(TimerHandle_t timer, TickType_t wait_ticks);
BaseType_t xTimerReset(TimerHandle_t timer, TickType_t wait_ticks);
BaseType_t xTimerStop(TimerHandle_t timer, TickType_t wait_ticks);
BaseType_t xTimerDelete(TimerHandle_t timer, TickType_t wait_ticks);
BaseType_t xTimerChangePeriod(TimerHandle_t timer,
			      TickType_t new_period_ticks,
			      TickType_t wait_ticks);
BaseType_t xTimerIsTimerActive(TimerHandle_t timer);
BaseType_t xTimerStartFromISR(TimerHandle_t timer,
			      BaseType_t *higher_priority_task_woken);
BaseType_t xTimerStopFromISR(TimerHandle_t timer,
			     BaseType_t *higher_priority_task_woken);
BaseType_t xTimerResetFromISR(TimerHandle_t timer,
			      BaseType_t *higher_priority_task_woken);
void *pvTimerGetTimerID(TimerHandle_t timer);

typedef void (*PendedFunction_t)(void *param1, uint32_t param2);
BaseType_t xTimerPendFunctionCall(PendedFunction_t function, void *param1,
				  uint32_t param2, TickType_t wait_ticks);
TaskHandle_t xTimerGetTimerDaemonTaskHandle(void);

#endif /* MOCK_FREERTOS_TIMERS_H */
