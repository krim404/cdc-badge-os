#include "cdc_core/NvsSpace.h"

#include <cstring>

namespace cdc::core {

esp_err_t nvsCheckRoom(size_t entries, size_t reserve, const char* partition)
{
    nvs_stats_t stats{};
    const esp_err_t err = nvs_get_stats(partition, &stats);
    if (err != ESP_OK) return err;
    return stats.available_entries >= reserve && stats.available_entries - reserve >= entries
               ? ESP_OK
               : ESP_ERR_NVS_NOT_ENOUGH_SPACE;
}

esp_err_t nvsSetBulkBlob(nvs_handle_t handle, const char* key, const void* data, size_t len)
{
    size_t oldLen = 0;
    const size_t entries = nvsBlobEntries(len);
    const bool grows = nvs_get_blob(handle, key, nullptr, &oldLen) != ESP_OK || entries > nvsBlobEntries(oldLen);
    const esp_err_t err = grows ? nvsCheckRoom(entries) : ESP_OK;
    return err == ESP_OK ? nvs_set_blob(handle, key, data, len) : err;
}

esp_err_t nvsSetBulkStr(nvs_handle_t handle, const char* key, const char* value)
{
    size_t oldSize = 0;  // with terminator
    const size_t entries = nvsStrEntries(std::strlen(value));
    const bool grows = nvs_get_str(handle, key, nullptr, &oldSize) != ESP_OK || entries > nvsStrEntries(oldSize - 1);
    const esp_err_t err = grows ? nvsCheckRoom(entries) : ESP_OK;
    return err == ESP_OK ? nvs_set_str(handle, key, value) : err;
}

}  // namespace cdc::core
