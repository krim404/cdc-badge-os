// Host-test shim: single-task recursive mutex that tracks its nesting depth
// (ViewStack) and a plain mutex that always succeeds (AlarmService).
#pragma once

#include "freertos/FreeRTOS.h"

typedef void* SemaphoreHandle_t;

extern int g_lockDepth;  // takes minus gives

inline SemaphoreHandle_t xSemaphoreCreateRecursiveMutex() {
    static int mutex;
    return &mutex;
}

inline BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t, TickType_t) {
    ++g_lockDepth;
    return pdTRUE;
}

inline BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t) {
    --g_lockDepth;
    return pdTRUE;
}

inline SemaphoreHandle_t xSemaphoreCreateMutex() {
    static int mutex;
    return &mutex;
}

inline BaseType_t xSemaphoreTake(SemaphoreHandle_t, TickType_t) { return pdTRUE; }

inline BaseType_t xSemaphoreGive(SemaphoreHandle_t) { return pdTRUE; }
