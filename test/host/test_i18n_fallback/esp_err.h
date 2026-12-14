// Host-test shim: the ESP-IDF error type and codes I18n.cpp and cdc_core/Raii.h use.
#pragma once

typedef int esp_err_t;

#define ESP_OK 0
#define ESP_FAIL (-1)
