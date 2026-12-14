/**
 * \file freertos/FreeRTOS.h (host stub)
 * \brief One tick per millisecond.
 */
#pragma once
#include <cstdint>

typedef uint32_t TickType_t;

#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
