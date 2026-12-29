/**
 * \file freertos/semphr.h (host stub): a binary semaphore between real threads.
 */
#pragma once
#include "freertos/FreeRTOS.h"
#include <chrono>
#include <condition_variable>
#include <mutex>

struct HostSemaphore {
    std::mutex mutex;
    std::condition_variable cv;
    bool given = false;
};
typedef HostSemaphore* SemaphoreHandle_t;

inline SemaphoreHandle_t xSemaphoreCreateBinary() { return new HostSemaphore; }
inline SemaphoreHandle_t xSemaphoreCreateMutex() {
    auto* s = new HostSemaphore;
    s->given = true;
    return s;
}
inline BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks) {
    std::unique_lock<std::mutex> lock(s->mutex);
    if (!s->cv.wait_for(lock, std::chrono::milliseconds(ticks), [s] { return s->given; })) return pdFALSE;
    s->given = false;
    return pdTRUE;
}
inline BaseType_t xSemaphoreGive(SemaphoreHandle_t s) {
    std::lock_guard<std::mutex> lock(s->mutex);
    s->given = true;
    s->cv.notify_one();
    return pdTRUE;
}
inline BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t s, TickType_t ticks) { return xSemaphoreTake(s, ticks); }
inline BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t s) { return xSemaphoreGive(s); }
