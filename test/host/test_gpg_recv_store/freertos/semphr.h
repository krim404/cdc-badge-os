/**
 * \file semphr.h (host stub)
 * \brief Declarations of the semaphore calls cdc_core/Raii.h names; the test
 *        does not use them.
 */
#pragma once
#include "freertos/FreeRTOS.h"

typedef void* SemaphoreHandle_t;

BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t ticks);
BaseType_t xSemaphoreGive(SemaphoreHandle_t sem);
BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t sem, TickType_t ticks);
BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t sem);
