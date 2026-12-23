/* Host test double for freertos/task.h: only the pieces the ESP OSAL timer
 * backend needs. */
#ifndef MOCK_FREERTOS_TASK_H
#define MOCK_FREERTOS_TASK_H

#include "FreeRTOS.h"

#define taskSCHEDULER_NOT_STARTED 0
#define taskSCHEDULER_RUNNING 1
#define taskSCHEDULER_SUSPENDED 2

BaseType_t xTaskGetSchedulerState(void);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
void taskYIELD(void);
void vTaskDelay(TickType_t ticks);

#endif /* MOCK_FREERTOS_TASK_H */
