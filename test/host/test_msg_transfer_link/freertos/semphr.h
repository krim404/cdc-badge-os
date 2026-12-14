// Host-test shim: single-task mutex. A blocking take of a mutex the task
// already holds would deadlock on the badge, so it aborts the test.
#pragma once

#include "freertos/FreeRTOS.h"

#include <cstdio>
#include <cstdlib>

struct ShimMutex {
    int depth = 0;
};
typedef ShimMutex* SemaphoreHandle_t;

inline SemaphoreHandle_t xSemaphoreCreateMutex() { return new ShimMutex(); }

inline BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks) {
    if (s->depth > 0) {
        if (ticks != portMAX_DELAY) return pdFALSE;
        std::fprintf(stderr, "self-deadlock: mutex taken twice\n");
        std::abort();
    }
    ++s->depth;
    return pdTRUE;
}
inline BaseType_t xSemaphoreGive(SemaphoreHandle_t s) {
    --s->depth;
    return pdTRUE;
}
inline BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t s, TickType_t) {
    ++s->depth;
    return pdTRUE;
}
inline BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t s) {
    --s->depth;
    return pdTRUE;
}
