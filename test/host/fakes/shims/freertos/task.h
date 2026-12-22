// Host-test shim: a single task on the host; delays return at once.
#pragma once

#include "freertos/FreeRTOS.h"

typedef void* TaskHandle_t;

inline TaskHandle_t xTaskGetCurrentTaskHandle() {
    static int task;
    return &task;
}

inline void vTaskDelay(TickType_t) {}
