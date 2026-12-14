/**
 * \file freertos/FreeRTOS.h (host stub)
 * \brief Single-threaded model: one tick per millisecond on a clock the test sets.
 */
#pragma once
#include <cstdint>

typedef uint32_t TickType_t;
typedef int BaseType_t;

#define pdTRUE 1
#define pdFALSE 0
#define portMAX_DELAY 0xFFFFFFFFu
#define portTICK_PERIOD_MS 1u
