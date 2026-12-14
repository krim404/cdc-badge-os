/**
 * \file freertos/semphr.h (host stub)
 */
#pragma once
#include "freertos/FreeRTOS.h"

typedef struct QueueDefinition* SemaphoreHandle_t;

SemaphoreHandle_t xSemaphoreCreateRecursiveMutex();
int xSemaphoreTakeRecursive(SemaphoreHandle_t sem, TickType_t wait);
int xSemaphoreGiveRecursive(SemaphoreHandle_t sem);
