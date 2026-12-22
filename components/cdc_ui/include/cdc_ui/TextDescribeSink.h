/**
 * \file TextDescribeSink.h
 * \brief Describe sink that writes localized UTF-8 sentences, one per line,
 *        for a screen reader on the host.
 */

#pragma once

#include "cdc_ui/DescribeSink.h"

#include <cstddef>
#include <cstdint>

namespace cdc::ui {

/**
 * \brief Writes a view description as UTF-8 lines ending in '\n' into a
 *        caller buffer.
 *
 * Words come from tr(). The output is always NUL-terminated; once the buffer
 * is full, further output is dropped and overflowed() reports true. Control
 * characters of view text become spaces, so a label cannot move a terminal
 * cursor. A state marker in view text reads as its word ("[x]" checked), a
 * spelled character as itself.
 */
class TextDescribeSink : public NullDescribeSink {
public:
    /**
     * \param buf Output buffer.
     * \param cap Size of \p buf in bytes, including the terminating NUL.
     * \param detail Detail the view reports; FOCUS writes the focused entry
     *        with its position instead of a numbered list line.
     */
    TextDescribeSink(char* buf, size_t cap, DescribeDetail detail);

    /** \brief Puts CP437 text in front of the next line, e.g. "Notice: ". */
    void prefix(const char* cp437);

    /**
     * \brief Rewrites a footer hint for reading: "[X] label" becomes
     *        "X label", items are separated by ", ", keys in a row ("[0-9]
     *        [4/6 hold] Field") stay one item.
     * \param hint CP437 footer hint.
     * \param out CP437 output, always terminated.
     * \return Bytes written without the terminator.
     */
    static size_t formatKeys(const char* hint, char* out, size_t cap);

    size_t size() const { return len_; }
    bool overflowed() const { return overflow_; }

    void role(DescribeRole r) override;
    void title(const char* s) override;
    void text(const char* s) override;
    void focus(uint16_t index, uint16_t count) override;
    void item(uint16_t index, const char* label, const ItemState& st) override;
    void value(const char* s) override;
    void spelled(const char* label, const char* s, uint8_t group, SpellMode mode) override;
    void keys(const char* footerHint) override;

private:
    /// Longest formatted line in CP437 bytes, terminator included.
    static constexpr size_t LINE_BYTES = 192;

    void startLine();
    void line(const char* cp437);
    void formatLine(const char* format, ...) __attribute__((format(printf, 2, 3)));
    void putText(const char* cp437, size_t len);
    /** \brief putText() with each state marker ("[x]") as its word (markerAlt()). */
    void putSpoken(const char* cp437, size_t len);
    void putCodePoint(uint32_t cp);
    void endLine();

    char* buf_;
    size_t cap_;
    size_t len_ = 0;
    bool overflow_ = false;
    DescribeDetail detail_;
    DescribeRole role_ = DescribeRole::CUSTOM;
    const char* prefix_ = nullptr;
    uint16_t focusIndex_ = 0;
    uint16_t focusCount_ = 0;
    bool hasFocus_ = false;
};

}  // namespace cdc::ui
