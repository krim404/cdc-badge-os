/**
 * \file freertos/semphr.h (host stub)
 * \brief Non-recursive mutex: a take while held or a give while free fails the test.
 */
#pragma once
#include "freertos/FreeRTOS.h"
#include <cstdlib>

struct HostMutex { bool held; };
typedef HostMutex* SemaphoreHandle_t;

inline SemaphoreHandle_t xSemaphoreCreateMutex() { return new HostMutex{false}; }
inline BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t) {
    if (m->held) abort();
    m->held = true;
    return pdTRUE;
}
inline BaseType_t xSemaphoreGive(SemaphoreHandle_t m) {
    if (!m->held) abort();
    m->held = false;
    return pdTRUE;
}
