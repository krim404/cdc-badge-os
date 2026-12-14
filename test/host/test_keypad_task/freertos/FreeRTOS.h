/**
 * \file freertos/FreeRTOS.h (host stub)
 * \brief Host model of the keypad task: one tick per millisecond on a virtual
 *        clock. xTaskCreateWithCaps() records the task instead of starting it.
 *        The task blocks only in xSemaphoreTake(), which advances the clock by
 *        the timeout and calls keypadTaskStep() to play the user.
 */
#pragma once
#include <cstdint>

typedef uint32_t TickType_t;
typedef int BaseType_t;
typedef unsigned UBaseType_t;
typedef void* SemaphoreHandle_t;
typedef void* TaskHandle_t;
typedef void (*TaskFunction_t)(void*);

#define pdPASS  1
#define pdTRUE  1
#define pdFALSE 0
#define portTICK_PERIOD_MS 1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))

struct portMUX_TYPE { int unused; };
#define portMUX_INITIALIZER_UNLOCKED {0}
#define portENTER_CRITICAL(mux) ((void)(mux))
#define portEXIT_CRITICAL(mux)  ((void)(mux))
#define portYIELD_FROM_ISR(woken) ((void)(woken))

extern uint32_t g_nowMs;
extern TaskFunction_t g_taskFn;
extern void* g_taskArg;
void keypadTaskStep();

inline TickType_t xTaskGetTickCount() { return g_nowMs; }
inline void vTaskDelay(TickType_t ticks) { g_nowMs += ticks; }
inline SemaphoreHandle_t xSemaphoreCreateBinary() { return &g_nowMs; }
inline void vSemaphoreDelete(SemaphoreHandle_t) {}
inline BaseType_t xSemaphoreGive(SemaphoreHandle_t) { return pdTRUE; }
inline BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t, BaseType_t*) { return pdTRUE; }
inline BaseType_t xSemaphoreTake(SemaphoreHandle_t, TickType_t timeout) {
    g_nowMs += timeout;
    keypadTaskStep();
    return pdFALSE;
}
inline BaseType_t xTaskCreateWithCaps(TaskFunction_t fn, const char*, uint32_t, void* arg,
                                      UBaseType_t, TaskHandle_t*, uint32_t) {
    g_taskFn = fn;
    g_taskArg = arg;
    return pdPASS;
}
