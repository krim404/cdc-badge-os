/**
 * \file freertos/task.h (host stub)
 */
#pragma once
#include "freertos/FreeRTOS.h"

extern TickType_t g_ticks;
inline TickType_t xTaskGetTickCount() { return g_ticks; }
