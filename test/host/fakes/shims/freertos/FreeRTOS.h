// Host-test shim: FreeRTOS base types and constants used by ViewStack.
#pragma once

#include <cstdint>

typedef int BaseType_t;
typedef uint32_t TickType_t;

#define pdFALSE 0
#define pdTRUE 1
#define portMAX_DELAY 0xFFFFFFFFu
#define pdMS_TO_TICKS(ms) (static_cast<TickType_t>(ms))
