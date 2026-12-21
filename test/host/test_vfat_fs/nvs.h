// Host-test shim: the NVS declarations Raii.h names.
#pragma once

#include <cstdint>

typedef int esp_err_t;
typedef uint32_t nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;

#define ESP_OK 0
#define ESP_FAIL (-1)

inline esp_err_t nvs_open(const char*, nvs_open_mode_t, nvs_handle_t* h) { *h = 1; return ESP_OK; }
inline void nvs_close(nvs_handle_t) {}
inline esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
