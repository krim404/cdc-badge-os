// Host-test shim: an NVS that never opens, so the language choice is not persisted.
#pragma once

#include "esp_err.h"

#include <cstddef>
#include <cstdint>

typedef uint32_t nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;

inline esp_err_t nvs_open(const char*, nvs_open_mode_t, nvs_handle_t*) { return ESP_FAIL; }
inline void nvs_close(nvs_handle_t) {}
inline esp_err_t nvs_commit(nvs_handle_t) { return ESP_FAIL; }
inline esp_err_t nvs_get_str(nvs_handle_t, const char*, char*, size_t*) { return ESP_FAIL; }
inline esp_err_t nvs_set_str(nvs_handle_t, const char*, const char*) { return ESP_FAIL; }
