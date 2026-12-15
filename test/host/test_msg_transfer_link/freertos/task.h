// Host-test shim: a single task never waits.
#pragma once

#include "freertos/FreeRTOS.h"

inline void vTaskDelay(TickType_t) {}
