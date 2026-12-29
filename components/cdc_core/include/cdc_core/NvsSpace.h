/**
 * \file NvsSpace.h
 * \brief Entry arithmetic of the NVS format and the space check of bulk writers.
 *
 * The PIN record is written before every PIN comparison, so a full main NVS
 * partition refuses every PIN. Whoever stores data that grows with use (cards,
 * keys, certificates, plugin data) writes through nvsSetBulkBlob() or
 * nvsSetBulkStr(), or asks nvsCheckRoom() first; these leave
 * NVS_FIRMWARE_RESERVE_ENTRIES free. A value that needs no more entries than
 * the one it replaces adds nothing and may pass through the reserve, so data
 * can always be edited, shortened or removed from a list. Settings and records
 * of fixed size use nvs_set_* and may take from the reserve.
 */
#pragma once

#include "nvs.h"

#include <cstddef>
#include <cstdint>

namespace cdc::core {

/// Size of one NVS entry (ESP-IDF NVS format).
constexpr size_t NVS_ENTRY_SIZE = 32;

/// Data bytes one NVS page holds for one blob chunk (125 entries).
constexpr size_t NVS_CHUNK_DATA_MAX = 4000;

/// Free entries bulk writers leave in the main partition: two flash pages of 126 entries.
constexpr size_t NVS_FIRMWARE_RESERVE_ENTRIES = 2 * 126;

constexpr uint64_t ceilDiv(uint64_t n, uint64_t d) { return n / d + (n % d != 0); }

/// Upper bound of the NVS entries a blob of `len` bytes occupies: one index
/// entry, one header per chunk and the data entries. The first chunk may be a
/// short page tail, so there is at most one chunk more than full pages need.
constexpr size_t nvsBlobEntries(size_t len)
{
    const size_t chunks = ceilDiv(len, NVS_CHUNK_DATA_MAX) + 1;
    return 1 + 2 * chunks + ceilDiv(len, NVS_ENTRY_SIZE);
}

/// NVS entries a string of `len` characters occupies: header plus data with terminator.
constexpr size_t nvsStrEntries(size_t len) { return 1 + ceilDiv(len + 1, NVS_ENTRY_SIZE); }

/// NVS entries an integer value occupies.
constexpr size_t NVS_INT_ENTRIES = 1;

/**
 * \brief Checks that a partition can take \p entries and keeps \p reserve free.
 *
 * NVS holds the old copy of a value until the new one is written, so a
 * replacement needs room for the whole new value.
 * \return ESP_OK, ESP_ERR_NVS_NOT_ENOUGH_SPACE, or the error of nvs_get_stats().
 */
esp_err_t nvsCheckRoom(size_t entries, size_t reserve = NVS_FIRMWARE_RESERVE_ENTRIES,
                       const char* partition = NVS_DEFAULT_PART_NAME);

/// nvs_set_blob() in the main partition; a value larger than the stored one
/// has to pass nvsCheckRoom(), else ESP_ERR_NVS_NOT_ENOUGH_SPACE.
esp_err_t nvsSetBulkBlob(nvs_handle_t handle, const char* key, const void* data, size_t len);

/// nvs_set_str() with the rule of nvsSetBulkBlob().
esp_err_t nvsSetBulkStr(nvs_handle_t handle, const char* key, const char* value);

}  // namespace cdc::core
