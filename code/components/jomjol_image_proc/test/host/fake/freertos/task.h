// Host fake of FreeRTOS task.h: the current task is the test's (fake_set_current_task)
#pragma once
#include "FreeRTOS.h"
typedef void *TaskHandle_t;
TaskHandle_t xTaskGetCurrentTaskHandle(void);
void vTaskDelay(TickType_t ticks);
