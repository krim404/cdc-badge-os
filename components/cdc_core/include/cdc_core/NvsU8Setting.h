/**
 * \file NvsU8Setting.h
 * \brief One byte setting kept in NVS with its value cached in RAM.
 */

#pragma once

#include "cdc_core/Raii.h"
#include "nvs.h"

#include <atomic>
#include <cstdint>

namespace cdc::core {

/**
 * \brief A u8 value under \p key in NVS namespace \p ns. load() reads it once,
 *        value() reads the cache from any task, storeIfChanged() writes NVS
 *        only when the value changes.
 */
class NvsU8Setting {
public:
    constexpr NvsU8Setting(const char* ns, const char* key) : ns_(ns), key_(key) {}

    NvsU8Setting(const NvsU8Setting&) = delete;
    NvsU8Setting& operator=(const NvsU8Setting&) = delete;

    /**
     * \brief Reads the stored value into the cache.
     * \param fallback Value while none is stored or NVS cannot be read.
     * \return The cached value.
     */
    uint8_t load(uint8_t fallback) {
        uint8_t stored = fallback;
        NvsScope nvs(ns_, NVS_READONLY);
        if (!nvs || nvs_get_u8(nvs, key_, &stored) != ESP_OK) stored = fallback;
        value_.store(stored, std::memory_order_release);
        return stored;
    }

    /** \brief The cached value. */
    uint8_t value() const { return value_.load(std::memory_order_acquire); }

    /**
     * \brief Stores \p v; NVS is written only when it differs from the cache.
     * \return false if it could not be stored; the cache then stays as it was.
     */
    bool storeIfChanged(uint8_t v) {
        if (v == value()) return true;
        NvsScope nvs(ns_, NVS_READWRITE);
        if (!nvs || nvs_set_u8(nvs, key_, v) != ESP_OK || nvs.commit() != ESP_OK) return false;
        value_.store(v, std::memory_order_release);
        return true;
    }

private:
    const char* ns_;
    const char* key_;
    std::atomic<uint8_t> value_{0};
};

}  // namespace cdc::core
