/**
 * \file PsramCjson.h
 * \brief RAII scope that routes cJSON allocations to PSRAM and wipes them
 *        on release.
 *
 * Keeps cJSON parse/print trees off the scarce internal heap by swapping the
 * cJSON allocator hooks to PSRAM for the scope's lifetime and restoring the
 * defaults when the outermost scope ends. Every block released through the hooks (tree
 * nodes, strings, print buffers) is zeroized before it is freed.
 */

#pragma once

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "mbedtls/platform_util.h"

#include <cstddef>
#include <cstdlib>

namespace cdc::ui {

/**
 * \brief Routes cJSON allocations to PSRAM for the lifetime of the scope and
 *        zeroizes each block on release.
 *
 * Scopes nest on one thread: only the outermost scope installs the hooks and
 * restores the defaults, so a tree built under an outer scope is still freed
 * through `release()` after an inner scope ended.
 *
 * cJSON hooks are GLOBAL process state, so this is safe only for
 * single-threaded use: do not nest scopes across threads or run two cJSON
 * trees concurrently under different hook sets.
 */
struct PsramCjsonScope {
    static void* alloc(std::size_t sz) {
        return heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    static void release(void* ptr) {
        if (ptr) {
            mbedtls_platform_zeroize(ptr, heap_caps_get_allocated_size(ptr));
        }
        std::free(ptr);
    }
    PsramCjsonScope() {
        if (depth_++ == 0) {
            cJSON_Hooks hooks{alloc, release};
            cJSON_InitHooks(&hooks);
        }
    }
    ~PsramCjsonScope() {
        if (--depth_ == 0) cJSON_InitHooks(nullptr);
    }
    PsramCjsonScope(const PsramCjsonScope&) = delete;
    PsramCjsonScope& operator=(const PsramCjsonScope&) = delete;

private:
    /// Number of live scopes.
    static inline unsigned depth_ = 0;
};

} // namespace cdc::ui
