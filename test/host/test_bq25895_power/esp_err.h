/**
 * \file esp_err.h (host stub)
 * \brief The ESP-IDF error codes BQ25895Power.cpp uses, with their IDF values.
 */
#pragma once
#include <cstddef>

typedef int esp_err_t;

#define ESP_OK                0
#define ESP_FAIL              -1
#define ESP_ERR_INVALID_STATE 0x103

const char* esp_err_to_name(esp_err_t code);
