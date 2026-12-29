/**
 * \file nvs_flash.h (host stub)
 */
#pragma once
#include "esp_err.h"

esp_err_t nvs_flash_init_partition(const char* label);
esp_err_t nvs_flash_deinit_partition(const char* label);
esp_err_t nvs_flash_erase_partition(const char* label);
