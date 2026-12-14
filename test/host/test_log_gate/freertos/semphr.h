/**
 * \file semphr.h (host stub: a recursive FreeRTOS mutex over std::recursive_mutex)
 *
 * A wait of 0 tries once; any other wait blocks until the mutex is free.
 */
#pragma once
#include <mutex>

#include "freertos/FreeRTOS.h"

struct StaticSemaphore_t {
    std::recursive_mutex mutex;
};
typedef StaticSemaphore_t* SemaphoreHandle_t;

inline SemaphoreHandle_t xSemaphoreCreateRecursiveMutexStatic(StaticSemaphore_t* storage) { return storage; }

inline BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t sem, TickType_t wait) {
    if (wait == 0) return sem->mutex.try_lock() ? pdTRUE : pdFALSE;
    sem->mutex.lock();
    return pdTRUE;
}

inline BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t sem) {
    sem->mutex.unlock();
    return pdTRUE;
}
