/**
 * Line editor of one console transport: buffering, echo, UTF-8 decoding and
 * ANSI escape parsing
 */

#include "serial_cmd/LineEditor.h"
#include "serial_cmd/Console.h"
#include "cdc_core/Cp437.h"
#include <cctype>
#include <cstring>
#include <strings.h>

namespace cdc::serial {

static constexpr const char* AUTH_KEYWORD = "AUTH";
static constexpr size_t AUTH_KEYWORD_LEN = 4;

/**
 * \brief Returns the length of the leading blanks of a text.
 * \param text Text to scan.
 * \param len Number of bytes of \p text to consider.
 * \return Number of leading whitespace bytes.
 */
static size_t leadingBlanks(const char* text, size_t len) {
    size_t i = 0;
    while (i < len && isspace(static_cast<unsigned char>(text[i]))) i++;
    return i;
}

bool LineEditor::isAuthLine(const char* line) {
    const char* cmd = line + leadingBlanks(line, strlen(line));
    return strncasecmp(cmd, AUTH_KEYWORD, AUTH_KEYWORD_LEN) == 0 &&
           (cmd[AUTH_KEYWORD_LEN] == '\0' || isspace(static_cast<unsigned char>(cmd[AUTH_KEYWORD_LEN])));
}

/**
 * \brief Returns whether the byte at \p pos belongs to an `AUTH` argument,
 *        that is, the line before it is `AUTH` and a blank after optional
 *        blanks.
 * \param pos Position of the byte in the line.
 * \return `true` if the byte must be echoed as `*`.
 */
bool LineEditor::masksByteAt(size_t pos) const {
    const size_t start = leadingBlanks(buf_, pos);
    return pos - start > AUTH_KEYWORD_LEN &&
           strncasecmp(buf_ + start, AUTH_KEYWORD, AUTH_KEYWORD_LEN) == 0 &&
           isspace(static_cast<unsigned char>(buf_[start + AUTH_KEYWORD_LEN]));
}

/**
 * \brief Echoes one byte of the line: `*` when masked, CP437 as UTF-8.
 * \param b Byte of the line.
 * \param mask Whether the byte belongs to an `AUTH` argument.
 */
void LineEditor::echo(uint8_t b, bool mask) {
    if (mask || b < 0x80) {
        Console::putchar(mask ? '*' : static_cast<char>(b));
    } else {
        // The line holds CP437, the terminal shows UTF-8.
        const char cp437[] = {static_cast<char>(b), '\0'};
        Console::print(cdc::core::cp437::toUtf8(cp437).c_str());
    }
}

LineEditor::Event LineEditor::feed(uint8_t c) {
    if (escape_ != Escape::NONE) return feedEscape(c);

    switch (c) {
        case 0x1B:  // ESC
            escape_ = Escape::ESC;
            return Event::NONE;

        case '\r':
        case '\n':
            Console::print("\r\n");
            buf_[len_] = '\0';
            return Event::SUBMIT;

        case 0x7F:  // Backspace (DEL)
        case 0x08:  // Backspace (BS)
            if (len_ > 0) {
                len_--;
                Console::print("\b \b");
                // An emptied line holds nothing of the discarded bytes.
                if (len_ == 0) overflow_ = false;
            }
            return Event::NONE;

        case 0x03:  // Ctrl+C
            Console::print("^C\r\n");
            clear();
            return Event::CANCEL;

        case 0x15:  // Ctrl+U
            eraseVisible();
            clear();
            return Event::NONE;

        default:
            feedText(c);
            return Event::NONE;
    }
}

/**
 * \brief Processes one byte of an ANSI CSI sequence: `ESC [` followed by `A`
 *        or `B` selects history navigation, any other byte ends the sequence.
 * \param c Input byte.
 * \return Event the byte completed.
 */
LineEditor::Event LineEditor::feedEscape(uint8_t c) {
    if (escape_ == Escape::ESC) {
        escape_ = (c == '[') ? Escape::BRACKET : Escape::NONE;
        return Event::NONE;
    }

    escape_ = Escape::NONE;
    switch (c) {
        case 'A': return Event::HISTORY_OLDER;
        case 'B': return Event::HISTORY_NEWER;
        default:  return Event::NONE;
    }
}

/**
 * \brief Decodes UTF-8 input to CP437 and appends printable bytes.
 * \param c Input byte that is no control key.
 */
void LineEditor::feedText(uint8_t c) {
    if (utf8Pending_) {
        if ((c & 0xC0) == 0x80) {
            utf8Cp_ = (utf8Cp_ << 6) | (c & 0x3F);
            if (--utf8Pending_ == 0) {
                const uint8_t cp437 = cdc::core::cp437::fromUnicode(utf8Cp_);
                if (cp437) append(cp437);
            }
            return;
        }
        // A broken sequence is dropped; the byte that broke it starts anew.
        utf8Pending_ = 0;
    }

    if ((c & 0xE0) == 0xC0) {
        utf8Cp_ = c & 0x1F;
        utf8Pending_ = 1;
        return;
    }
    if ((c & 0xF0) == 0xE0) {
        utf8Cp_ = c & 0x0F;
        utf8Pending_ = 2;
        return;
    }
    if ((c & 0xF8) == 0xF0) {
        utf8Cp_ = c & 0x07;
        utf8Pending_ = 3;
        return;
    }

    // Printable ASCII, or a raw CP437/Latin-1 byte from a terminal without UTF-8.
    if ((c >= 0x20 && c < 0x7F) || c >= 0x80) append(c);
}

/**
 * \brief Appends one byte and echoes it, or marks the line as overflowed when
 *        the buffer is full.
 * \param b Byte to append.
 */
void LineEditor::append(uint8_t b) {
    if (len_ >= CAPACITY - 1) {
        overflow_ = true;
        return;
    }
    const bool mask = masksByteAt(len_);
    buf_[len_++] = static_cast<char>(b);
    echo(b, mask);
}

void LineEditor::redraw() {
    for (size_t i = 0; i < len_; ++i) echo(static_cast<uint8_t>(buf_[i]), masksByteAt(i));
}

/**
 * \brief Erases the visible line on the terminal.
 */
void LineEditor::eraseVisible() {
    while (len_ > 0) {
        Console::print("\b \b");
        len_--;
    }
}

void LineEditor::clear() {
    memset(buf_, 0, sizeof(buf_));
    len_ = 0;
    overflow_ = false;
    utf8Pending_ = 0;
    escape_ = Escape::NONE;
}

void LineEditor::replace(const char* text) {
    eraseVisible();
    overflow_ = false;
    strncpy(buf_, text, CAPACITY - 1);
    buf_[CAPACITY - 1] = '\0';
    len_ = strlen(buf_);
    Console::print(cdc::core::cp437::toUtf8(buf_).c_str());
}

} // namespace cdc::serial
