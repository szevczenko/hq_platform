/* Inspection helpers of the FreeRTOS timer test double. */
#ifndef FREERTOS_TIMER_MOCK_H
#define FREERTOS_TIMER_MOCK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/timers.h"

/* Simulate the timer service task invoking the callback of @p timer. Works
 * after the delete command was queued (the timer still exists until the
 * service task processes the command) and through a stale handle the service
 * task already destroyed, which is the straggler the OSAL must reject. */
void freertos_mock_timer_fire(TimerHandle_t timer);

/* Keep the functions pended to the timer service task queued instead of
 * running them at once: they run when the service task is given the CPU
 * (vTaskDelay(), or the end of a fired callback). */
void freertos_mock_hold_pended(bool hold);

/* Bound how many pended functions the timer command queue holds at once; a
 * further xTimerPendFunctionCall() fails, whatever it waits, like a full
 * FreeRTOS queue does. SIZE_MAX (the default) never fails. */
void freertos_mock_set_pended_capacity(size_t capacity);

/* Functions the timer service task still owes, i.e. what a deferred call
 * could still touch after the current call returned. */
size_t freertos_mock_pended_count(void);

/* Whether the scheduler has been started. */
void freertos_mock_set_scheduler_running(bool running);

/* Whether the timer service task processed the delete command of @p timer,
 * releasing a dynamically allocated handle. A delete that was only queued
 * still names a live timer. */
bool freertos_mock_timer_is_deleted(TimerHandle_t timer);

/* Free every timer the mock allocated; static timers are left alone. */
void freertos_mock_reset(void);

#endif /* FREERTOS_TIMER_MOCK_H */
