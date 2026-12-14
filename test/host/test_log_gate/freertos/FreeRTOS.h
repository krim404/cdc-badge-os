/**
 * \file FreeRTOS.h (host stub of the FreeRTOS types cdc_log uses)
 */
#pragma once
#include <cstdint>

typedef uint32_t TickType_t;
typedef int BaseType_t;

#define pdTRUE 1
#define pdFALSE 0
#define portMAX_DELAY UINT32_MAX

inline bool xPortInIsrContext(void) { return false; }
