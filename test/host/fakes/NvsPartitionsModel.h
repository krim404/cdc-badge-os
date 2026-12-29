/**
 * \file NvsPartitionsModel.h
 * \brief Host model of the main NVS partition and the partition `keystore`,
 *        with injected errors.
 *
 * Include it in one source file of a test. The IDF declarations are the stubs
 * of test_keystore (nvs.h, nvs_flash.h, esp_partition.h, esp_err.h).
 */
#pragma once

#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

using Bytes = std::vector<uint8_t>;

static constexpr size_t kPlenty = 10000;

struct Partition {
    std::map<std::string, std::map<std::string, Bytes>> ns;
    bool open = false;
    size_t available = kPlenty;
    int erased = 0;
};

struct Flash {
    Partition main;
    Partition keystore;
    bool keystorePresent = true;
    esp_err_t initError = ESP_OK;
    esp_err_t markerReadError = ESP_OK;
    esp_err_t markerWriteError = ESP_OK;
    std::vector<std::pair<Partition*, std::string>> handles;
    std::function<void()> beforeWrite;  ///< Called before every change of an entry.
};
static Flash s_flash;

static Partition* partitionOf(const char* label) {
    if (std::strcmp(label, "nvs") == 0) return &s_flash.main;
    return s_flash.keystorePresent && std::strcmp(label, "keystore") == 0 ? &s_flash.keystore : nullptr;
}

const char* esp_err_to_name(esp_err_t) { return "ERR"; }

const esp_partition_t* esp_partition_find_first(esp_partition_type_t, esp_partition_subtype_t, const char* label) {
    static const esp_partition_t part = {"keystore"};
    return partitionOf(label) ? &part : nullptr;
}

esp_err_t nvs_flash_init_partition(const char* label) {
    if (s_flash.initError != ESP_OK) return s_flash.initError;
    partitionOf(label)->open = true;
    return ESP_OK;
}

esp_err_t nvs_flash_deinit_partition(const char* label) {
    partitionOf(label)->open = false;
    return ESP_OK;
}

esp_err_t nvs_flash_erase_partition(const char* label) {
    Partition* part = partitionOf(label);
    part->open = false;
    part->ns.clear();
    part->erased++;
    return ESP_OK;
}

esp_err_t nvs_open_from_partition(const char* label, const char* ns, nvs_open_mode_t mode, nvs_handle_t* handle) {
    Partition* part = partitionOf(label);
    if (!part || !part->open) return ESP_ERR_NVS_NOT_INITIALIZED;
    if (mode == NVS_READONLY && !part->ns.count(ns)) return ESP_ERR_NVS_NOT_FOUND;
    part->ns[ns];
    s_flash.handles.push_back({part, ns});
    *handle = static_cast<nvs_handle_t>(s_flash.handles.size());
    return ESP_OK;
}

esp_err_t nvs_open(const char* ns, nvs_open_mode_t mode, nvs_handle_t* handle) {
    return nvs_open_from_partition("nvs", ns, mode, handle);
}

void nvs_close(nvs_handle_t) {}
esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }

static std::map<std::string, Bytes>& space(nvs_handle_t handle) {
    const auto& h = s_flash.handles.at(handle - 1);
    return h.first->ns[h.second];
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char* key, void* out, size_t* len) {
    auto& entries = space(handle);
    const auto it = entries.find(key);
    if (it == entries.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (out && *len < it->second.size()) return ESP_ERR_NVS_INVALID_LENGTH;
    if (out) std::memcpy(out, it->second.data(), it->second.size());
    *len = it->second.size();
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char* key, const void* value, size_t len) {
    if (s_flash.beforeWrite) s_flash.beforeWrite();
    const auto* p = static_cast<const uint8_t*>(value);
    space(handle)[key].assign(p, p + len);
    return ESP_OK;
}

esp_err_t nvs_set_str(nvs_handle_t handle, const char* key, const char* value) {
    return nvs_set_blob(handle, key, value, std::strlen(value) + 1);
}

esp_err_t nvs_get_str(nvs_handle_t handle, const char* key, char* out, size_t* len) {
    return nvs_get_blob(handle, key, out, len);
}

esp_err_t nvs_get_u8(nvs_handle_t handle, const char* key, uint8_t* value) {
    if (s_flash.markerReadError != ESP_OK) return s_flash.markerReadError;
    size_t len = 1;
    return nvs_get_blob(handle, key, value, &len);
}

esp_err_t nvs_set_u8(nvs_handle_t handle, const char* key, uint8_t value) {
    if (s_flash.markerWriteError != ESP_OK) return s_flash.markerWriteError;
    return nvs_set_blob(handle, key, &value, 1);
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char* key) {
    if (s_flash.beforeWrite) s_flash.beforeWrite();
    return space(handle).erase(key) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nvs_erase_all(nvs_handle_t handle) {
    if (s_flash.beforeWrite) s_flash.beforeWrite();
    space(handle).clear();
    return ESP_OK;
}

esp_err_t nvs_get_stats(const char* label, nvs_stats_t* stats) {
    *stats = {};
    stats->available_entries = partitionOf(label)->available;
    return ESP_OK;
}

struct nvs_opaque_iterator_t {
    std::map<std::string, Bytes>* entries;
    std::map<std::string, Bytes>::iterator pos;
};

esp_err_t nvs_entry_find(const char* label, const char* ns, nvs_type_t, nvs_iterator_t* out) {
    *out = nullptr;
    auto& all = partitionOf(label)->ns;
    const auto it = all.find(ns);
    if (it == all.end() || it->second.empty()) return ESP_ERR_NVS_NOT_FOUND;
    *out = new nvs_opaque_iterator_t{&it->second, it->second.begin()};
    return ESP_OK;
}

esp_err_t nvs_entry_next(nvs_iterator_t* it) {
    if (++(*it)->pos != (*it)->entries->end()) return ESP_OK;
    delete *it;
    *it = nullptr;
    return ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nvs_entry_info(const nvs_iterator_t it, nvs_entry_info_t* info) {
    std::snprintf(info->key, sizeof(info->key), "%s", it->pos->first.c_str());
    return ESP_OK;
}

void nvs_release_iterator(nvs_iterator_t it) { delete it; }
