/**
 * \file freertos/FreeRTOS.h (host stub): one tick is one millisecond.
 */
#pragma once
#include <cstdint>

typedef int BaseType_t;
typedef unsigned UBaseType_t;
typedef uint32_t TickType_t;
#define pdFALSE 0
#define pdTRUE 1
#define pdPASS 1
#define configMAX_PRIORITIES 25
#define portTICK_PERIOD_MS 1
#define portMAX_DELAY 0xFFFFFFFFu
#define pdMS_TO_TICKS(ms) (static_cast<TickType_t>(ms))
