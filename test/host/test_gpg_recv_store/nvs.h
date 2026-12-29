/**
 * \file nvs.h (host stub)
 * \brief The NVS calls GpgRecvStore.cpp uses, with their IDF types and values,
 *        implemented by the test's model.
 */
#pragma once
#include <cstddef>
#include <cstdint>
#include "esp_err.h"

#define ESP_ERR_NVS_BASE      0x1100
#define ESP_ERR_NVS_NOT_FOUND (ESP_ERR_NVS_BASE + 0x02)
#define ESP_ERR_NVS_NOT_ENOUGH_SPACE (ESP_ERR_NVS_BASE + 0x05)

#define NVS_DEFAULT_PART_NAME "nvs"

typedef struct {
    size_t used_entries;
    size_t free_entries;
    size_t available_entries;
    size_t total_entries;
    size_t namespace_count;
} nvs_stats_t;

typedef uint32_t nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;
typedef enum { NVS_TYPE_BLOB = 0x42 } nvs_type_t;

typedef struct {
    char namespace_name[16];
    char key[16];
    nvs_type_t type;
} nvs_entry_info_t;

struct nvs_opaque_iterator_t;
typedef struct nvs_opaque_iterator_t* nvs_iterator_t;

esp_err_t nvs_entry_find(const char* part_name, const char* namespace_name, nvs_type_t type,
                         nvs_iterator_t* output_iterator);
esp_err_t nvs_entry_next(nvs_iterator_t* iterator);
esp_err_t nvs_entry_info(const nvs_iterator_t iterator, nvs_entry_info_t* out_info);
void nvs_release_iterator(nvs_iterator_t iterator);

esp_err_t nvs_open(const char* ns, nvs_open_mode_t mode, nvs_handle_t* handle);
void nvs_close(nvs_handle_t handle);
esp_err_t nvs_get_blob(nvs_handle_t handle, const char* key, void* out_value, size_t* length);
esp_err_t nvs_set_blob(nvs_handle_t handle, const char* key, const void* value, size_t length);
esp_err_t nvs_erase_key(nvs_handle_t handle, const char* key);
esp_err_t nvs_commit(nvs_handle_t handle);
esp_err_t nvs_get_stats(const char* part_name, nvs_stats_t* stats);
esp_err_t nvs_get_str(nvs_handle_t handle, const char* key, char* out, size_t* len);
esp_err_t nvs_set_str(nvs_handle_t handle, const char* key, const char* value);
