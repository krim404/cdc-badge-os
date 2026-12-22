/**
 * \file TextDescribeSink.cpp
 * \brief Localized text description of a view for speech output.
 */

#include "cdc_ui/TextDescribeSink.h"
#include "cdc_ui/AltText.h"
#include "cdc_ui/I18n.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/StringUtils.h"
#include "mbedtls/platform_util.h"

#include <cctype>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace cdc::ui {

/// First printable character; bytes below it are control characters.
static constexpr uint8_t FIRST_PRINTABLE = 0x20;
static constexpr uint8_t ASCII_DEL = 0x7F;
/// Bytes of the spoken count bubble of an entry, such as "count 12".
static constexpr size_t COUNT_BYTES = 32;
/// Bytes of one spelled character, such as "capital P".
static constexpr size_t SPELL_UNIT_MAX = 32;
/// Unicode letters with case that CP437 can show: Latin-1 (without the
/// multiplication and division signs), Greek, micro sign and f with hook.
static constexpr uint32_t LATIN1_UPPER_FIRST = 0xC0;
static constexpr uint32_t LATIN1_UPPER_LAST = 0xDE;
static constexpr uint32_t LATIN1_MULTIPLY = 0xD7;
static constexpr uint32_t LATIN1_LOWER_FIRST = 0xDF;
static constexpr uint32_t LATIN1_LOWER_LAST = 0xFF;
static constexpr uint32_t LATIN1_DIVIDE = 0xF7;
static constexpr uint32_t GREEK_UPPER_FIRST = 0x391;
static constexpr uint32_t GREEK_UPPER_LAST = 0x3A9;
static constexpr uint32_t GREEK_LOWER_FIRST = 0x3B1;
static constexpr uint32_t GREEK_LOWER_LAST = 0x3C9;
static constexpr uint32_t MICRO_SIGN = 0xB5;
static constexpr uint32_t SMALL_F_WITH_HOOK = 0x192;

/** \brief Case of a character: a letter is upper or lower case, anything else has none. */
enum class LetterCase : uint8_t { NONE, LOWER, UPPER };

static LetterCase letterCase(uint32_t cp) {
    const bool upper = (cp >= 'A' && cp <= 'Z') ||
                       (cp >= LATIN1_UPPER_FIRST && cp <= LATIN1_UPPER_LAST && cp != LATIN1_MULTIPLY) ||
                       (cp >= GREEK_UPPER_FIRST && cp <= GREEK_UPPER_LAST);
    if (upper) return LetterCase::UPPER;
    const bool lower = (cp >= 'a' && cp <= 'z') ||
                       (cp >= LATIN1_LOWER_FIRST && cp <= LATIN1_LOWER_LAST && cp != LATIN1_DIVIDE) ||
                       (cp >= GREEK_LOWER_FIRST && cp <= GREEK_LOWER_LAST) || cp == MICRO_SIGN ||
                       cp == SMALL_F_WITH_HOOK;
    return lower ? LetterCase::LOWER : LetterCase::NONE;
}

/**
 * \brief Writes the spoken unit of one CP437 character: an upper case letter
 *        with its case word, a lower case letter or a digit bare, the space
 *        and the line break as a word, anything else as the symbol word and
 *        the character. In HEX mode a hex digit letter is bare.
 */
static void spellUnit(uint8_t c, SpellMode mode, char* unit, size_t cap) {
    if (c == ' ' || c == '\n') {
        snprintf(unit, cap, "%s", tr(c == ' ' ? "core.a11y_space" : "core.a11y_line_break"));
        return;
    }
    const LetterCase letter = letterCase(core::cp437::toUnicode(c));
    if (mode == SpellMode::HEX && isxdigit(c)) {
        snprintf(unit, cap, "%c", c);
    } else if (letter == LetterCase::UPPER) {
        snprintf(unit, cap, tr("core.a11y_capital"), c);
    } else if (letter == LetterCase::LOWER || (c >= '0' && c <= '9')) {
        snprintf(unit, cap, "%c", c);
    } else {
        snprintf(unit, cap, tr("core.a11y_symbol"), c);
    }
}

TextDescribeSink::TextDescribeSink(char* buf, size_t cap, DescribeDetail detail)
    : buf_(buf), cap_(cap), detail_(detail) {
    if (buf_ && cap_ > 0) buf_[0] = '\0';
}

void TextDescribeSink::prefix(const char* cp437) { prefix_ = cp437; }

void TextDescribeSink::putCodePoint(uint32_t cp) {
    char enc[core::UTF8_MAX_BYTES];
    const size_t n = core::encodeUtf8(cp, enc);
    if (overflow_ || !buf_ || len_ + n >= cap_) {
        overflow_ = true;
        return;
    }
    std::memcpy(buf_ + len_, enc, n);
    len_ += n;
    buf_[len_] = '\0';
}

void TextDescribeSink::putText(const char* cp437, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        const auto b = static_cast<uint8_t>(cp437[i]);
        putCodePoint((b < FIRST_PRINTABLE || b == ASCII_DEL) ? ' ' : core::cp437::toUnicode(b));
    }
}

void TextDescribeSink::putSpoken(const char* cp437, size_t len) {
    size_t start = 0;
    for (size_t i = 0; i < len;) {
        size_t markerLen = 0;
        const char* word = markerAlt(cp437 + i, len - i, &markerLen);
        if (!word) {
            ++i;
            continue;
        }
        putText(cp437 + start, i - start);
        putText(word, strlen(word));
        i += markerLen;
        start = i;
    }
    putText(cp437 + start, len - start);
}

void TextDescribeSink::endLine() { putCodePoint('\n'); }

void TextDescribeSink::startLine() {
    if (!prefix_) return;
    putText(prefix_, strlen(prefix_));
    prefix_ = nullptr;
}

void TextDescribeSink::line(const char* cp437) {
    startLine();
    putSpoken(cp437, strlen(cp437));
    endLine();
}

void TextDescribeSink::formatLine(const char* format, ...) {
    char text[LINE_BYTES];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    line(text);
}

void TextDescribeSink::role(DescribeRole r) {
    role_ = r;
    switch (r) {
        case DescribeRole::INPUT:  line(tr("core.a11y_input")); break;
        case DescribeRole::PIN:    line(tr("core.a11y_pin")); break;
        case DescribeRole::SLIDER: line(tr("core.a11y_slider")); break;
        case DescribeRole::DATE:   line(tr("core.a11y_date")); break;
        case DescribeRole::TIME:   line(tr("core.a11y_time")); break;
        default: break;
    }
}

void TextDescribeSink::title(const char* s) {
    if (s && *s) line(s);
}

void TextDescribeSink::text(const char* s) {
    core::forEachLine(s, [this](const char* line, size_t len) {
        if (len > 0) {
            startLine();
            putSpoken(line, len);
            endLine();
        }
        return true;
    });
}

void TextDescribeSink::focus(uint16_t index, uint16_t count) {
    focusIndex_ = index;
    focusCount_ = count;
    hasFocus_ = true;
    if (detail_ != DescribeDetail::FULL) return;
    const bool one = count == 1;
    if (role_ == DescribeRole::LIST) {
        formatLine(tr(one ? "core.a11y_list_one" : "core.a11y_list"), static_cast<unsigned>(count));
    }
    if (role_ == DescribeRole::MENU) {
        formatLine(tr(one ? "core.a11y_menu_one" : "core.a11y_menu"), static_cast<unsigned>(count));
    }
}

void TextDescribeSink::item(uint16_t index, const char* label, const ItemState& st) {
    char entry[LINE_BYTES];
    const bool alt = st.alt && *st.alt;
    char count[COUNT_BYTES] = "";
    if (st.count > 0) snprintf(count, sizeof(count), tr("core.a11y_count"), static_cast<unsigned>(st.count));
    snprintf(entry, sizeof(entry), "%s%s%s%s%s", label ? label : "", alt ? PART_SEPARATOR : "",
             alt ? st.alt : "", count[0] ? PART_SEPARATOR : "", count);
    const unsigned position = static_cast<unsigned>(index) + 1;
    if (detail_ == DescribeDetail::FOCUS) {
        if (st.numbered) {
            formatLine(tr("core.a11y_number"), position, entry);
        } else if (hasFocus_) {
            formatLine(tr("core.a11y_position"), entry, position, static_cast<unsigned>(focusCount_));
        } else {
            line(entry);
        }
        return;
    }
    const bool selected = hasFocus_ && index == focusIndex_;
    formatLine("%u %s%s", position, entry, selected ? tr("core.a11y_selected") : "");
}

void TextDescribeSink::value(const char* s) {
    if (s && *s) line(s);
}

void TextDescribeSink::spelled(const char* label, const char* s, uint8_t group, SpellMode mode) {
    if (label && *label) line(label);
    if (!s) return;
    char unit[SPELL_UNIT_MAX];
    size_t inGroup = 0;
    for (const char* p = s; *p; ++p) {
        if (inGroup > 0) {
            putText(PART_SEPARATOR, sizeof(PART_SEPARATOR) - 1);
        } else {
            startLine();
        }
        spellUnit(static_cast<uint8_t>(*p), mode, unit, sizeof(unit));
        putText(unit, strlen(unit));
        ++inGroup;
        if (group > 0 && inGroup == group) {
            endLine();
            inGroup = 0;
        }
    }
    if (inGroup > 0) endLine();
    mbedtls_platform_zeroize(unit, sizeof(unit));
}

size_t TextDescribeSink::formatKeys(const char* hint, char* out, size_t cap) {
    if (!out || cap == 0) return 0;
    size_t n = 0;
    bool labelSeen = false;  // the item has text after its keys
    bool space = false;      // a space waits before the next character
    auto put = [&](char c) {
        if (n + 1 < cap) out[n++] = c;
    };
    for (const char* p = hint ? hint : ""; *p; ++p) {
        if (*p == '[') {
            if (labelSeen) {
                for (const char* sep = PART_SEPARATOR; *sep; ++sep) put(*sep);
                labelSeen = false;
                space = false;
            }
            if (space && n > 0) put(' ');
            space = false;
            for (++p; *p && *p != ']'; ++p) put(*p);
            if (!*p) break;
            if (p[1] == ':') ++p;
            space = n > 0;  // a label glued to its key, "[Y]OK", reads "Y OK"
            continue;
        }
        if (*p == ' ') {
            space = n > 0;
            continue;
        }
        if (space) put(' ');
        space = false;
        put(*p);
        labelSeen = true;
    }
    out[n] = '\0';
    return n;
}

void TextDescribeSink::keys(const char* footerHint) {
    if (!footerHint || !*footerHint) return;
    char hint[LINE_BYTES];
    if (formatKeys(footerHint, hint, sizeof(hint)) == 0) return;
    formatLine("%s%s", tr("core.a11y_keys"), hint);
}

}  // namespace cdc::ui
