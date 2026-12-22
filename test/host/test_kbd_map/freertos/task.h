// Host-test shim: delays return at once.
#pragma once

#include "freertos/FreeRTOS.h"

inline void vTaskDelay(TickType_t) {}
