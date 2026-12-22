// Host-test shim: the calling task, a single task on the host.
#pragma once

#include "freertos/FreeRTOS.h"

typedef void* TaskHandle_t;

inline TaskHandle_t xTaskGetCurrentTaskHandle() {
    static int task;
    return &task;
}
