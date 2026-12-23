/* Host test double for the FreeRTOS primitives the ESP OSAL timer uses. */
#ifndef MOCK_FREERTOS_H
#define MOCK_FREERTOS_H

#include <stddef.h>
#include <stdint.h>

typedef int BaseType_t;
typedef unsigned int UBaseType_t;
typedef uint32_t TickType_t;
typedef void *TaskHandle_t;
typedef uint8_t StackType_t;

#define configMINIMAL_STACK_SIZE 768
#define pdFALSE 0
#define pdTRUE 1
#define pdPASS 1
#define pdFAIL 0
#define portMAX_DELAY 0xFFFFFFFFu
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))

/* The timer service task can run a pended function, as ESP-IDF configures it
 * whenever CONFIG_FREERTOS_USE_TIMERS is on. */
#define INCLUDE_xTimerPendFunctionCall 1

/* The host test double models the spinlock of a critical section with a real
 * recursive mutex, so a test may drive the backend from two tasks at once; the
 * lock ordering is the same as on ESP-IDF. */
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
void freertos_mock_enter_critical(portMUX_TYPE *mux);
void freertos_mock_exit_critical(portMUX_TYPE *mux);
#define taskENTER_CRITICAL(mux) freertos_mock_enter_critical(mux)
#define taskEXIT_CRITICAL(mux) freertos_mock_exit_critical(mux)
#define portYIELD_FROM_ISR(woken) ((void)(woken))

#endif /* MOCK_FREERTOS_H */
