/**
 * \file freertos/FreeRTOS.h (host stub)
 * \brief One tick per millisecond.
 */
#pragma once
#include <cstdint>

typedef uint32_t TickType_t;

#define portMAX_DELAY UINT32_MAX
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
