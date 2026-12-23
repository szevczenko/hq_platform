/* Inspection helpers of the FreeRTOS timer test double. */
#ifndef FREERTOS_TIMER_MOCK_H
#define FREERTOS_TIMER_MOCK_H

#include <stdbool.h>

#include "freertos/timers.h"

/* Simulate the timer service task invoking the callback of @p timer after a
 * delete command was queued (xTimerDelete() has no immediate free). */
void freertos_mock_timer_fire(TimerHandle_t timer);

/* Whether xTimerDelete() was called for @p timer. */
bool freertos_mock_timer_is_deleted(TimerHandle_t timer);

/* Free every timer the mock allocated; static timers are left alone. */
void freertos_mock_reset(void);

#endif /* FREERTOS_TIMER_MOCK_H */
