/**
 * \file A11yKeyboard.h
 * \brief Speech output transport KBD: types the announcements through the
 *        keyboard provider on a task of its own.
 *
 * The transport never types Enter, Tab, Escape or any other control key:
 * an announcement goes out as one line of printable text (typedText()).
 */

#pragma once

#include "cdc_core/StringUtils.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cdc::serial::a11y {

/// Typed after every line of an announcement in place of its line break.
inline constexpr char TYPED_LINE_END[] = ". ";

/**
 * \brief Writes UTF-8 announcement lines as the transport types them: every
 *        '\n' becomes TYPED_LINE_END, every other control character
 *        (isTerminalPrintable() false) a space; a byte that starts no valid
 *        UTF-8 character is left out. The output is cut at a character
 *        boundary to fit and always terminated.
 * \param cap Size of \p out, at least 1.
 * \return Bytes written without the terminator.
 */
inline size_t typedText(const char* text, char* out, size_t cap) {
    static constexpr size_t LINE_END_LEN = sizeof(TYPED_LINE_END) - 1;
    size_t n = 0;
    for (const char* p = text ? text : ""; *p;) {
        uint32_t cp = 0;
        const size_t bytes = core::decodeUtf8(p, &cp);
        const char* piece = p;
        size_t len = bytes;
        if (bytes == 0) {
            ++p;
            continue;
        }
        if (cp == '\n') {
            piece = TYPED_LINE_END;
            len = LINE_END_LEN;
        } else if (!core::isTerminalPrintable(cp)) {
            piece = " ";
            len = 1;
        }
        if (n + len >= cap) break;
        std::memcpy(out + n, piece, len);
        n += len;
        p += bytes;
    }
    out[n] = '\0';
    return n;
}

/**
 * \brief Pause of the transport after the user's auto-type: nothing is typed
 *        until the screen is repeated on request (A11yAnnouncer::repeatCount()
 *        changes, long press 5), so no announcement lands in the field the
 *        user typed into.
 */
class KeyboardPause {
public:
    /** \brief Starts the pause at the current repeat count. */
    void start(uint32_t repeats) {
        startRepeats_.store(repeats);
        paused_.store(true);
    }

    /** \brief Whether typing is paused; ends the pause once \p repeats moved on. */
    bool check(uint32_t repeats) {
        if (paused_.load() && repeats != startRepeats_.load()) paused_.store(false);
        return paused_.load();
    }

private:
    std::atomic<uint32_t> startRepeats_{0};
    std::atomic<bool> paused_{false};
};

/**
 * \brief Starts the transport: the lock of its text and the hand-over of the
 *        keyboard to the user's auto-type (core::setBackgroundTypingStop()).
 */
void initKeyboard();

/**
 * \brief Hands an announcement to the typing task as typedText(); it
 *        replaces any unfinished one. While paused after the user's
 *        auto-type (KeyboardPause) nothing is typed. The text buffers are
 *        allocated on first use.
 * \param text UTF-8 lines, each ending in '\n'.
 */
void typeAnnouncement(const char* text);

/** \brief Whether the transport is paused after the user's auto-type. */
bool keyboardPaused();

/** \brief Drops the text to type, stops the typing and frees the text buffers. */
void stopKeyboard();

}  // namespace cdc::serial::a11y
