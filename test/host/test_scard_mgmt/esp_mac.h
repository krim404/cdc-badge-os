/**
 * \file esp_mac.h (host stub)
 * \brief The ESP-IDF MAC function mgmt.cpp uses, with the IDF error codes.
 */
#pragma once
#include <stdint.h>

typedef int esp_err_t;

#define ESP_OK   0
#define ESP_FAIL -1

extern "C" esp_err_t esp_efuse_mac_get_default(uint8_t *mac);
