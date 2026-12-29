/**
 * \file nvs.h (host stub)
 * \brief The NVS calls of mod_fido2, implemented by the model in fakes.cpp.
 */
#pragma once
#include <cstddef>
#include <cstdint>
#include "esp_err.h"

#define NVS_DEFAULT_PART_NAME "nvs"
#define ESP_ERR_NVS_NOT_FOUND 0x1102
#define ESP_ERR_NVS_NOT_ENOUGH_SPACE 0x1105
#define ESP_ERR_NVS_INVALID_LENGTH 0x110c

typedef uint32_t nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;

esp_err_t nvs_open(const char* ns, nvs_open_mode_t mode, nvs_handle_t* handle);
void nvs_close(nvs_handle_t handle);
esp_err_t nvs_commit(nvs_handle_t handle);
esp_err_t nvs_get_blob(nvs_handle_t handle, const char* key, void* out, size_t* len);
esp_err_t nvs_set_blob(nvs_handle_t handle, const char* key, const void* in, size_t len);
esp_err_t nvs_get_str(nvs_handle_t handle, const char* key, char* out, size_t* len);
esp_err_t nvs_set_str(nvs_handle_t handle, const char* key, const char* in);
esp_err_t nvs_get_u8(nvs_handle_t handle, const char* key, uint8_t* out);
esp_err_t nvs_set_u8(nvs_handle_t handle, const char* key, uint8_t in);
esp_err_t nvs_erase_key(nvs_handle_t handle, const char* key);
