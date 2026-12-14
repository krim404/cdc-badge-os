/**
 * \file nvs.h (host stub)
 * \brief The NVS calls BeaconManager.cpp and cdc_core/Raii.h use, implemented by the test's model.
 */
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
esp_err_t nvs_get_u8(nvs_handle_t handle, const char* key, uint8_t* out);
esp_err_t nvs_set_u8(nvs_handle_t handle, const char* key, uint8_t value);
esp_err_t nvs_get_str(nvs_handle_t handle, const char* key, char* out, size_t* len);
esp_err_t nvs_set_str(nvs_handle_t handle, const char* key, const char* value);
esp_err_t nvs_erase_key(nvs_handle_t handle, const char* key);
