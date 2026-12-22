#pragma once

#include "serial_cmd/SerialCmd.h"
#include <cstddef>
#include <cstdint>

namespace cdc::serial {

/**
 * \brief Line editing state of one console transport.
 *
 * Holds the pending command line, its overflow mark, the UTF-8 decoder and the
 * ANSI escape parser of one transport, so bytes of one transport never change
 * how the bytes of another are parsed. Echo goes to the active console output
 * route; every byte of an `AUTH` argument is echoed as `*`.
 */
class LineEditor {
public:
    static constexpr size_t CAPACITY = SerialCmd::CMD_BUFFER_SIZE;

    /**
     * \brief What a byte completed.
     */
    enum class Event : uint8_t {
        NONE,           ///< Byte consumed, nothing to do for the caller.
        SUBMIT,         ///< CR or LF: the line is complete (see overflowed()).
        CANCEL,         ///< Ctrl+C: the line was wiped.
        HISTORY_OLDER,  ///< `ESC [ A` (arrow up).
        HISTORY_NEWER,  ///< `ESC [ B` (arrow down).
    };

    /**
     * \brief Feeds one input byte.
     * \param c Input byte.
     * \return Event the byte completed.
     */
    Event feed(uint8_t c);

    /**
     * \brief Returns the pending line, NUL-terminated after SUBMIT.
     * \return Mutable line buffer of CAPACITY bytes.
     */
    char* buffer() { return buf_; }

    /**
     * \brief Returns whether the pending line lost bytes at the buffer limit.
     * \return `true` if the line must be discarded instead of executed.
     */
    bool overflowed() const { return overflow_; }

    /**
     * \brief Wipes the line, its overflow mark, the UTF-8 decoder and the
     *        escape parser.
     */
    void clear();

    /**
     * \brief Erases the visible line and replaces it with new content.
     * \param text Replacement line, cut to CAPACITY - 1 bytes.
     */
    void replace(const char* text);

    /**
     * \brief Echoes the pending line again, `AUTH` arguments as `*`, after
     *        other output erased it from the terminal line.
     */
    void redraw();

    /**
     * \brief Returns whether a command line is an `AUTH` login.
     * \param line NUL-terminated command line, leading blanks allowed.
     * \return `true` for `AUTH` with or without arguments.
     */
    static bool isAuthLine(const char* line);

private:
    enum class Escape : uint8_t { NONE, ESC, BRACKET };

    Event feedEscape(uint8_t c);
    void feedText(uint8_t c);
    void append(uint8_t b);
    bool masksByteAt(size_t pos) const;
    void echo(uint8_t b, bool mask);
    void eraseVisible();

    char buf_[CAPACITY] = {};
    size_t len_ = 0;
    bool overflow_ = false;
    uint8_t utf8Pending_ = 0;  ///< Continuation bytes still expected.
    uint32_t utf8Cp_ = 0;      ///< Code point of the pending UTF-8 sequence.
    Escape escape_ = Escape::NONE;
};

} // namespace cdc::serial
