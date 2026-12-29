/**
 * \file freertos/task.h (host stub): xTaskCreate() starts a thread; the one task notification is that of the fido2 task.
 */
#pragma once
#include "freertos/FreeRTOS.h"

typedef void* TaskHandle_t;

BaseType_t xTaskCreate(void (*fn)(void*), const char* name, uint32_t stack, void* arg, UBaseType_t priority,
                       TaskHandle_t* handle);
void xTaskNotifyGive(TaskHandle_t task);
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks);
void vTaskDelay(TickType_t ticks);
TickType_t xTaskGetTickCount();
