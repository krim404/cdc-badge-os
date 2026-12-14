/**
 * \file CmdReply.h
 * \brief Reply buffer and status line of one plugin command dispatch
 *        (`PLUGIN CMD`, \ref host_cmd_reply).
 *
 * The buffer belongs to the caller of the dispatch. It accepts text only from
 * the plugin bound to it and only while bound. Appended text is UTF-8: every
 * byte that does not start a valid UTF-8 sequence and every control character
 * other than TAB and LF (C0, DEL, C1) is stored as `?`. Text that does not fit
 * the capacity is cut at a character boundary and marks the reply truncated.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::plugin_manager {

/// How a plugin command dispatch ended.
enum class CmdOutcome : uint8_t {
    NoHandler,  ///< No loaded plugin with that id exports plugin_on_cmd.
    Returned,   ///< plugin_on_cmd returned; CmdResult::rc holds its value.
    Trapped,    ///< plugin_on_cmd trapped; the plugin was unloaded.
};

/// Result of one plugin command dispatch.
struct CmdResult {
    CmdOutcome outcome = CmdOutcome::NoHandler;
    int32_t    rc      = 0;  ///< HOST_OK or a HOST_ERR_* code from the plugin
};

/// Reply text a plugin returns from its plugin_on_cmd handler.
class CmdReply {
public:
    /// \param buf Caller-owned storage of `capacity` bytes; no terminator is kept.
    CmdReply(char* buf, size_t capacity) noexcept : buf_(buf), capacity_(buf ? capacity : 0) {}

    /// Accept text from `owner` until \ref unbind.
    void bind(const void* owner) noexcept { owner_ = owner; }
    void unbind() noexcept { owner_ = nullptr; }
    /// True while bound to `caller`.
    [[nodiscard]] bool isBoundTo(const void* caller) const noexcept { return owner_ && caller == owner_; }

    /**
     * \brief Append `len` bytes of UTF-8 text sent by `caller`.
     * \return HOST_OK; HOST_ERR_BUSY when the reply is not bound to `caller`;
     *         HOST_ERR_INVALID_ARG for a null `data` with a nonzero `len`;
     *         HOST_ERR_NO_MEMORY when the text did not fit completely (the part
     *         that fits is kept, the reply is marked truncated).
     */
    int append(const void* caller, const char* data, size_t len) noexcept;

    [[nodiscard]] const char* data() const noexcept { return buf_; }
    [[nodiscard]] size_t size() const noexcept { return size_; }
    [[nodiscard]] bool truncated() const noexcept { return truncated_; }

    /// Call `emit(const char* line, size_t len)` for every line of the reply,
    /// without the LF. A final LF ends the last line and starts no new one.
    template <typename Emit>
    void forEachLine(Emit&& emit) const
    {
        size_t start = 0;
        for (size_t i = 0; i < size_; ++i) {
            if (buf_[i] != '\n') continue;
            emit(buf_ + start, i - start);
            start = i + 1;
        }
        if (start < size_) emit(buf_ + start, size_ - start);
    }

private:
    bool put(const char* bytes, size_t n) noexcept;

    char*       buf_;
    size_t      capacity_;
    size_t      size_      = 0;
    const void* owner_     = nullptr;
    bool        truncated_ = false;
};

/// Reply bytes of one dispatch, equal to HOST_CMD_REPLY_MAX of host_api.h.
inline constexpr size_t CMD_REPLY_MAX = 4096;

/// Prefix of every reply line on the serial console.
inline constexpr const char* CMD_REPLY_LINE_PREFIX = "| ";

/**
 * \brief Write the final status line of `PLUGIN CMD`: `OK`, `ERR handler <rc>`,
 *        `ERR trap` or `ERR no_handler`, followed by ` truncated` when
 *        `truncated` is set. A handler result of HOST_OK is success, any other
 *        value is reported as `ERR handler <rc>`. The line is cut to fit
 *        `out_size`.
 */
void formatCmdStatus(const CmdResult& result, bool truncated, char* out, size_t out_size);

}  // namespace cdc::plugin_manager
