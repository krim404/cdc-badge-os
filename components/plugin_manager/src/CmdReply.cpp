/**
 * \file CmdReply.cpp
 * \brief Reply buffer and status line of one plugin command dispatch.
 */

#include "plugin_manager/CmdReply.h"
#include "plugin_manager/host_api.h"

#include "cdc_core/StringUtils.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace cdc::plugin_manager {

static_assert(CMD_REPLY_MAX == HOST_CMD_REPLY_MAX, "reply cap differs from host_api.h");

namespace {

constexpr size_t   UTF8_MAX_BYTES  = 4;
constexpr char     REPLACEMENT     = '?';
constexpr uint32_t CP_TAB          = 0x09;
constexpr uint32_t CP_LF           = 0x0A;

bool keepCodePoint(uint32_t cp)
{
    return cp == CP_TAB || cp == CP_LF || core::isTerminalPrintable(cp);
}

}  // namespace

bool CmdReply::put(const char* bytes, size_t n) noexcept
{
    if (n > capacity_ - size_) return false;
    std::memcpy(buf_ + size_, bytes, n);
    size_ += n;
    return true;
}

int CmdReply::append(const void* caller, const char* data, size_t len) noexcept
{
    if (!isBoundTo(caller)) return HOST_ERR_BUSY;
    if (len == 0) return HOST_OK;
    if (!data) return HOST_ERR_INVALID_ARG;
    if (truncated_) return HOST_ERR_NO_MEMORY;

    size_t i = 0;
    while (i < len) {
        // decodeUtf8 reads a NUL-terminated string; plugin text is neither
        // terminated nor free of NUL bytes.
        char cell[UTF8_MAX_BYTES + 1] = {};
        std::memcpy(cell, data + i, std::min(len - i, UTF8_MAX_BYTES));
        uint32_t cp = 0;
        const size_t n = core::decodeUtf8(cell, &cp);
        const bool keep = n != 0 && keepCodePoint(cp);
        if (!put(keep ? data + i : &REPLACEMENT, keep ? n : 1)) {
            truncated_ = true;
            return HOST_ERR_NO_MEMORY;
        }
        i += n != 0 ? n : 1;
    }
    return HOST_OK;
}

void formatCmdStatus(const CmdResult& result, bool truncated, char* out, size_t out_size)
{
    const char* suffix = truncated ? " truncated" : "";
    switch (result.outcome) {
    case CmdOutcome::NoHandler:
        std::snprintf(out, out_size, "ERR no_handler%s", suffix);
        return;
    case CmdOutcome::Trapped:
        std::snprintf(out, out_size, "ERR trap%s", suffix);
        return;
    case CmdOutcome::Returned:
        break;
    }
    if (result.rc == HOST_OK) {
        std::snprintf(out, out_size, "OK%s", suffix);
    } else {
        std::snprintf(out, out_size, "ERR handler %d%s", static_cast<int>(result.rc), suffix);
    }
}

}  // namespace cdc::plugin_manager
