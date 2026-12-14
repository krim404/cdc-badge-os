// Host-test shim: the NVS calls TropicStorage.cpp and cdc_core/Raii.h use,
// implemented by the test's model.
#pragma once

#include <cstddef>
#include <cstdint>

typedef int esp_err_t;
typedef uint32_t nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;

#define ESP_OK 0
#define ESP_FAIL (-1)

esp_err_t nvs_open(const char* ns, nvs_open_mode_t mode, nvs_handle_t* handle);
void nvs_close(nvs_handle_t handle);
esp_err_t nvs_commit(nvs_handle_t handle);
esp_err_t nvs_get_blob(nvs_handle_t handle, const char* key, void* out, size_t* len);
esp_err_t nvs_set_blob(nvs_handle_t handle, const char* key, const void* in, size_t len);
esp_err_t nvs_erase_key(nvs_handle_t handle, const char* key);
