/**
 * \file host_str_conv.cpp
 * \brief Implementation of the plugin-boundary UTF-8 <-> CP437 helpers.
 */

#include "host_str_conv.h"

#include "plugin_manager/host_api.h"
#include "plugin_manager/Plugin.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/StringUtils.h"
#include "esp_heap_caps.h"
#include "mbedtls/platform_util.h"

#include <cstdio>
#include <cstring>

extern "C" void* plg_get_active_plugin(void);

namespace cdc::plugin_manager {

std::string toDisplay(const char* utf8)
{
    if (!utf8 || !*utf8) return std::string();
    size_t cap = std::strlen(utf8) + 1;
    // std::string aborts when an allocation fails.
    if (heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT) <= cap) return std::string();
    std::string out;
    out.resize(cap);
    cdc::ui::render::decodeWebText(utf8, &out[0], cap, cdc::ui::render::DisplayTarget::Cp437);
    out.resize(std::strlen(out.c_str()));
    return out;
}

int copyUtf8(const char* cp437, char* out, size_t out_size)
{
    if (!out || out_size == 0) return HOST_ERR_INVALID_ARG;
    std::string u = cp437 ? cdc::core::cp437::toUtf8(cp437) : std::string();
    size_t n = u.size();
    if (n >= out_size) {
        n = out_size - 1;
        // Back off so the buffer never ends inside a multi-byte UTF-8 sequence.
        while (n > 0 && cdc::core::isUtf8Continuation(u[n])) --n;
    }
    std::memcpy(out, u.data(), n);
    out[n] = '\0';
    mbedtls_platform_zeroize(&u[0], u.size());
    return static_cast<int>(n);
}

void callerName(char* out, size_t out_size)
{
    if (host_i18n_tr_meta("name", out, static_cast<uint32_t>(out_size)) > 0) return;
    auto* p = static_cast<Plugin*>(plg_get_active_plugin());
    std::snprintf(out, out_size, "%s", p ? p->id().c_str() : "");
}

}  // namespace cdc::plugin_manager
