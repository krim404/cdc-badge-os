/**
 * \file host_api_log.cpp
 * \brief host_log / host_log_hex: plugin lines on the firmware log.
 *
 * Every plugin line carries the fixed tag `plg:<plugin id>`; the plugin's own
 * tag starts the message. cdc_log replaces control characters in the message.
 * No plugin line is logged above INFO, so each reaches only a console with an
 * authenticated session and never the error log.
 */

#include "plugin_manager/host_api.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginId.h"
#include "cdc_log.h"

#include <cstdio>

extern "C" void* plg_get_active_plugin(void);

namespace {

constexpr char   kTagPrefix[]     = "plg:";
constexpr size_t kTagSize         = sizeof(kTagPrefix) + cdc::plugin_manager::PLUGIN_ID_MAX_LEN;
constexpr size_t kHexBytesMax     = 256;   // host_log_hex prints at most this many bytes
constexpr size_t kHexBytesPerLine = 16;

/// Log tag of the calling plugin: `plg:<id>`, or `plg:?` without a caller.
struct PluginTag {
    char text[kTagSize];
    PluginTag()
    {
        auto* p = static_cast<const cdc::plugin_manager::Plugin*>(plg_get_active_plugin());
        std::snprintf(text, sizeof(text), "%s%s", kTagPrefix, p ? p->id().c_str() : "?");
    }
};

}  // namespace

extern "C" {

void host_log(uint8_t level, const char* tag, const char* msg)
{
    const PluginTag t;
    if (!tag) tag = "";
    if (!msg) msg = "";
    switch (level) {
        case LOG_LEVEL_ERROR:   LOG_I(t.text, "error: %s: %s", tag, msg); break;
        case LOG_LEVEL_WARN:    LOG_I(t.text, "warn: %s: %s", tag, msg); break;
        case LOG_LEVEL_INFO:    LOG_I(t.text, "%s: %s", tag, msg); break;
        case LOG_LEVEL_DEBUG:   LOG_D(t.text, "%s: %s", tag, msg); break;
        default:                LOG_V(t.text, "%s: %s", tag, msg); break;
    }
}

void host_log_hex(const char* tag, const char* label, const uint8_t* data, size_t len)
{
    const PluginTag t;
    if (!tag)   tag   = "";
    if (!label) label = "";
    const size_t shown = len < kHexBytesMax ? len : kHexBytesMax;
    LOG_I(t.text, "%s: %s (%zu bytes, %zu shown)", tag, label, len, shown);
    char line[kHexBytesPerLine * 3 + 1];
    for (size_t off = 0; off < shown; off += kHexBytesPerLine) {
        const size_t chunk = shown - off < kHexBytesPerLine ? shown - off : kHexBytesPerLine;
        int written = 0;
        for (size_t i = 0; i < chunk; ++i) {
            written += std::snprintf(line + written, sizeof(line) - written,
                                     "%02X ", data[off + i]);
        }
        LOG_I(t.text, "  %04zu  %s", off, line);
    }
}

}  // extern "C"
