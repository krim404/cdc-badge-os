// Host-test shim: semaphore types; WifiHandlers.cpp takes no semaphore.
#pragma once

#include "freertos/FreeRTOS.h"

struct ShimSemaphore;
typedef ShimSemaphore* SemaphoreHandle_t;

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks);
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t s, TickType_t ticks);
BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t s);
