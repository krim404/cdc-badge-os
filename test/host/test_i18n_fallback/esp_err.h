// Host-test shim: the ESP-IDF error type, codes and names I18n.cpp,
// LayoutSetting.cpp and cdc_core/Raii.h use.
#pragma once

typedef int esp_err_t;

#define ESP_OK 0
#define ESP_FAIL (-1)

inline const char* esp_err_to_name(esp_err_t err) { return err == ESP_OK ? "ESP_OK" : "ESP_FAIL"; }
