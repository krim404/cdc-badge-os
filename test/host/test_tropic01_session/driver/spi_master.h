/**
 * \file driver/spi_master.h (host stub)
 */
#pragma once
#include <cstdint>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

typedef struct spi_device_t* spi_device_handle_t;

esp_err_t spi_device_acquire_bus(spi_device_handle_t handle, TickType_t wait);
void spi_device_release_bus(spi_device_handle_t handle);
