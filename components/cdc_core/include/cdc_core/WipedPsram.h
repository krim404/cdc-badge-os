/**
 * \file WipedPsram.h
 * \brief A PSRAM object that may hold secrets: zero-filled when allocated,
 *        wiped before it is freed.
 */

#pragma once

#include "esp_heap_caps.h"
#include "mbedtls/platform_util.h"

#include <cstring>
#include <memory>
#include <type_traits>

namespace cdc::core {

/// Deleter that wipes a PSRAM object before it frees it.
template <typename T>
struct WipingCapsDeleter {
    void operator()(T* p) const noexcept {
        if (!p) return;
        mbedtls_platform_zeroize(p, sizeof(T));
        heap_caps_free(p);
    }
};

/// Owner of a PSRAM object allocated by wipedPsramAlloc().
template <typename T>
using WipedPsramPtr = std::unique_ptr<T, WipingCapsDeleter<T>>;

/**
 * \brief Allocates one zero-filled \p T in PSRAM (8-bit capable region).
 * \return Empty pointer if the allocation failed.
 */
template <typename T>
WipedPsramPtr<T> wipedPsramAlloc() noexcept {
    static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>,
                  "a wiped PSRAM object is plain data");
    void* raw = heap_caps_malloc(sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw) std::memset(raw, 0, sizeof(T));
    return WipedPsramPtr<T>{static_cast<T*>(raw)};
}

}  // namespace cdc::core
