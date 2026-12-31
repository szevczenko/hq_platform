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

/* Call @p park once, right before xTimerDelete() queues its delete command:
 * the hook holds the deleting task in the window between closing admission and
 * queueing the command, with the mock state released so another task can drive
 * the backend meanwhile. */
void freertos_mock_park_delete(void (*park)(void *arg), void *arg);

/* Call @p park once, right before xTimerPendFunctionCall() queues a command:
 * the hook holds the deleting task in the window between the queued delete
 * command and its acknowledgment, with the mock state released so the test can
 * drive the service task meanwhile. */
void freertos_mock_park_pend(void (*park)(void *arg), void *arg);

/* Call @p park once, at the start of the next taskYIELD(): the hook holds the
 * yielding task with the mock state released, so a test can keep a waiting
 * deleter parked in its resolution spin - with the mock and the backend free
 * to run meanwhile - and let another deleter win the window it cannot look
 * into. */
void freertos_mock_park_yield(void (*park)(void *arg), void *arg);

/* Functions the timer service task still owes, i.e. what a deferred call
 * could still touch after the current call returned. */
size_t freertos_mock_pended_count(void);

/* Delete commands xTimerDelete() queued, and xTimerPendFunctionCall() calls
 * the command queue accepted. */
size_t freertos_mock_delete_commands(void);
size_t freertos_mock_pend_calls(void);

/* Times the service task was given the CPU: taskYIELD(), vTaskDelay() and
 * freertos_mock_service_step(). */
size_t freertos_mock_service_steps(void);

/* Run exactly one queued command in the timer service task, whatever it is.
 * Lets a test process the delete command and the acknowledgment pended behind
 * it separately, so the window between the two - the handle is destroyed, the
 * retirement is still resolving - is deterministic to hit. */
void freertos_mock_service_step(void);

/* Whether the scheduler has been started. */
void freertos_mock_set_scheduler_running(bool running);

/* Whether the timer service task processed the delete command of @p timer,
 * releasing a dynamically allocated handle. A delete that was only queued
 * still names a live timer. */
bool freertos_mock_timer_is_deleted(TimerHandle_t timer);

/* Free every timer the mock allocated; static timers are left alone. */
void freertos_mock_reset(void);

#endif /* FREERTOS_TIMER_MOCK_H */
