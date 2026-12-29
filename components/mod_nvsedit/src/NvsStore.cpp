/**
 * \file
 * \brief NVS access of the NVS browser.
 */

#include "NvsStore.h"

#include "cdc_core/FactoryReset.h"
#include "cdc_core/KeyStore.h"
#include "cdc_core/feedback_report.h"
#include "cdc_log.h"

#include <cstdio>
#include <cstring>
#include <type_traits>

namespace cdc::mod_nvsedit {

static const char* TAG = "NvsEdit";

/**
 * \brief Calls `visit` for every entry of the default partition, optionally
 *        limited to one namespace, until `visit` returns `false` or NVS
 *        reports an error.
 */
template <typename Visit>
static void forEachEntry(const char* ns, Visit visit) {
    nvs_iterator_t it = nullptr;
    esp_err_t err = nvs_entry_find(NVS_DEFAULT_PART_NAME, ns, NVS_TYPE_ANY, &it);
    while (err == ESP_OK) {
        nvs_entry_info_t info;
        if (nvs_entry_info(it, &info) != ESP_OK || !visit(info)) break;
        err = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
}

/** \brief Copies an NVS name with truncation and terminator. */
static void copyName(NvsName& dst, const char* src) {
    strncpy(dst, src, sizeof(NvsName) - 1);
    dst[sizeof(NvsName) - 1] = '\0';
}

uint8_t listNamespaces(NvsName* out, uint8_t max) {
    uint8_t count = 0;
    forEachEntry(nullptr, [&](const nvs_entry_info_t& info) {
        for (uint8_t i = 0; i < count; i++) {
            if (strcmp(out[i], info.namespace_name) == 0) return true;
        }
        if (count == max) return false;
        copyName(out[count++], info.namespace_name);
        return true;
    });
    return count;
}

uint8_t listKeys(const char* ns, NvsName* keys, nvs_type_t* types, uint8_t max) {
    uint8_t count = 0;
    forEachEntry(ns, [&](const nvs_entry_info_t& info) {
        if (count == max) return false;
        copyName(keys[count], info.key);
        types[count++] = info.type;
        return true;
    });
    return count;
}

bool isDeletableNamespace(const char* ns) {
    return strcmp(ns, core::kBootProfileNs) != 0 && strcmp(ns, core::KeyStore::MARKER_NS) != 0;
}

/**
 * \brief Opens a deletable namespace read-write, runs `erase` on it and
 *        commits. Reports the outcome for a deletable namespace as
 *        FEEDBACK_SVC_BADGE / FEEDBACK_OP_SETTINGS.
 * \return `true` when erase and commit succeeded.
 */
template <typename Erase>
static bool eraseIn(const char* ns, Erase erase) {
    if (!isDeletableNamespace(ns)) return false;
    nvs_handle_t handle;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = erase(handle);
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }
    feedback_report(FEEDBACK_SVC_BADGE, FEEDBACK_OP_SETTINGS, err == ESP_OK ? FEEDBACK_OK : FEEDBACK_FAILED);
    return err == ESP_OK;
}

bool deleteKey(const char* ns, const char* key) {
    bool ok = eraseIn(ns, [key](nvs_handle_t h) { return nvs_erase_key(h, key); });
    LOG_I(TAG, "Delete key '%s' in '%s': %s", key, ns, ok ? "ok" : "failed");
    return ok;
}

bool deleteNamespace(const char* ns) {
    bool ok = eraseIn(ns, [](nvs_handle_t h) { return nvs_erase_all(h); });
    LOG_I(TAG, "Delete namespace '%s': %s", ns, ok ? "ok" : "failed");
    return ok;
}

/**
 * \brief Reads one integer with its typed getter and prints it into `buf`,
 *        unsigned values also in hex.
 */
template <typename T>
static esp_err_t formatInt(nvs_handle_t handle, const char* key,
                           esp_err_t (*get)(nvs_handle_t, const char*, T*),
                           char* buf, size_t bufLen) {
    T val{};
    esp_err_t err = get(handle, key, &val);
    if (err != ESP_OK) return err;
    if constexpr (std::is_signed_v<T>) {
        snprintf(buf, bufLen, "%lld", static_cast<long long>(val));
    } else {
        snprintf(buf, bufLen, "%llu (0x%0*llX)", static_cast<unsigned long long>(val),
                 static_cast<int>(sizeof(T) * 2), static_cast<unsigned long long>(val));
    }
    return ESP_OK;
}

void formatValue(const char* ns, const char* key, nvs_type_t type, char* buf, size_t bufLen) {
    nvs_handle_t handle;
    if (nvs_open(ns, NVS_READONLY, &handle) != ESP_OK) {
        snprintf(buf, bufLen, "(error opening)");
        return;
    }

    esp_err_t err = ESP_OK;
    size_t len = 0;
    switch (type) {
        case NVS_TYPE_U8:  err = formatInt<uint8_t>(handle, key, nvs_get_u8, buf, bufLen); break;
        case NVS_TYPE_I8:  err = formatInt<int8_t>(handle, key, nvs_get_i8, buf, bufLen); break;
        case NVS_TYPE_U16: err = formatInt<uint16_t>(handle, key, nvs_get_u16, buf, bufLen); break;
        case NVS_TYPE_I16: err = formatInt<int16_t>(handle, key, nvs_get_i16, buf, bufLen); break;
        case NVS_TYPE_U32: err = formatInt<uint32_t>(handle, key, nvs_get_u32, buf, bufLen); break;
        case NVS_TYPE_I32: err = formatInt<int32_t>(handle, key, nvs_get_i32, buf, bufLen); break;
        case NVS_TYPE_U64: err = formatInt<uint64_t>(handle, key, nvs_get_u64, buf, bufLen); break;
        case NVS_TYPE_I64: err = formatInt<int64_t>(handle, key, nvs_get_i64, buf, bufLen); break;
        case NVS_TYPE_STR:
            err = nvs_get_str(handle, key, nullptr, &len);
            if (err == ESP_OK) snprintf(buf, bufLen, "(str, %zu bytes)", len);
            break;
        case NVS_TYPE_BLOB:
            err = nvs_get_blob(handle, key, nullptr, &len);
            if (err == ESP_OK) snprintf(buf, bufLen, "(blob, %zu bytes)", len);
            break;
        default:
            snprintf(buf, bufLen, "(unknown type)");
            break;
    }
    if (err != ESP_OK) snprintf(buf, bufLen, "(read error)");

    nvs_close(handle);
}

const char* typeName(nvs_type_t type) {
    switch (type) {
        case NVS_TYPE_U8:   return "u8";
        case NVS_TYPE_I8:   return "i8";
        case NVS_TYPE_U16:  return "u16";
        case NVS_TYPE_I16:  return "i16";
        case NVS_TYPE_U32:  return "u32";
        case NVS_TYPE_I32:  return "i32";
        case NVS_TYPE_U64:  return "u64";
        case NVS_TYPE_I64:  return "i64";
        case NVS_TYPE_STR:  return "str";
        case NVS_TYPE_BLOB: return "blob";
        default:            return "?";
    }
}

} // namespace cdc::mod_nvsedit
