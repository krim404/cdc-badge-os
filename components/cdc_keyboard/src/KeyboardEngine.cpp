/**
 * \file
 * \brief Transport-agnostic keyboard typing engine.
 */

#include "cdc_keyboard/KeyboardEngine.h"
#include "cdc_keyboard/KeyboardLayout.h"
#include "cdc_core/StringUtils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <cstdio>
#include <iterator>
#include <strings.h>

namespace cdc::keyboard {

namespace {

/// Shell names of the Unicode methods, indexed by UnicodeMethod.
constexpr const char* UNICODE_METHOD_NAMES[] = {"ASCII", "WINDOWS", "LINUX", "MACOS"};

/// Delay after an ASCII key press and after its release, in milliseconds.
constexpr uint32_t ASCII_KEY_DELAY_MS = 10;
/// Delay after each report of a Unicode input sequence, in milliseconds.
constexpr uint32_t UNICODE_KEY_DELAY_MS = 20;

/**
 * \brief ASCII replacement of a non-ASCII character for the ASCII-only method.
 * \param codepoint Unicode code point.
 * \return Replacement text, nullptr if the character has none.
 */
const char* asciiFallback(uint32_t codepoint) {
    switch (codepoint) {
        case 0x00E4: return "ae";
        case 0x00F6: return "oe";
        case 0x00FC: return "ue";
        case 0x00C4: return "Ae";
        case 0x00D6: return "Oe";
        case 0x00DC: return "Ue";
        case 0x00DF: return "ss";
        case 0x20AC: return "EUR";
        default: return nullptr;
    }
}

} // namespace

// ============================================================================
// Report emission
// ============================================================================

bool KeyboardEngine::sendKeyReport(uint8_t modifier, uint8_t keycode) {
    uint8_t one[1] = { keycode };
    return sink_.sendKeyReport(modifier, one, keycode == 0 ? 0 : 1);
}

bool KeyboardEngine::releaseAllKeys() {
    return sink_.sendKeyReport(0, nullptr, 0);
}

bool KeyboardEngine::tap(uint8_t modifier, uint8_t keycode, uint8_t heldModifier, uint32_t delayMs) {
    if (!sendKeyReport(modifier, keycode)) return false;
    vTaskDelay(pdMS_TO_TICKS(delayMs));
    if (!sendKeyReport(heldModifier, KeyCode::KEY_NONE)) return false;
    vTaskDelay(pdMS_TO_TICKS(delayMs));
    return true;
}

// ============================================================================
// Typing
// ============================================================================

bool KeyboardEngine::canType(const char* text) const {
    uint32_t codepoint = 0;
    while (*text) {
        const size_t bytes = core::decodeUtf8(text, &codepoint);
        if (bytes == 0) return false;
        if (codepoint < 128) {
            if (getKeyMapping(static_cast<char>(codepoint)).keycode == KeyCode::KEY_NONE) return false;
        } else if (unicodeMethod_ != UnicodeMethod::WINDOWS &&
                   unicodeMethod_ != UnicodeMethod::LINUX &&
                   !asciiFallback(codepoint)) {
            return false;
        }
        text += bytes;
    }
    return true;
}

bool KeyboardEngine::typeString(const char* text, uint16_t delayMs) {
    if (!text || !sink_.isConnected()) return false;
    if (busy_) return false;
    if (!canType(text)) return false;

    busy_ = true;
    cancelRequested_ = false;

    bool delivered = true;
    const char* p = text;
    while (*p && delivered && !cancelRequested_) {
        uint32_t codepoint = 0;
        const size_t bytes = core::decodeUtf8(p, &codepoint);

        delivered = codepoint < 128 ? typeAsciiChar(static_cast<char>(codepoint))
                                    : typeUnicodeChar(codepoint);

        p += bytes;

        if (delivered && delayMs > 0 && *p) {
            vTaskDelay(pdMS_TO_TICKS(delayMs));
        }
    }

    const bool released = releaseAllKeys();
    busy_ = false;
    return delivered && released && !cancelRequested_;
}

bool KeyboardEngine::typeChar(char c) {
    if (!sink_.isConnected()) return false;
    return typeAsciiChar(c);
}

bool KeyboardEngine::typeAsciiChar(char c) {
    KeyMapping mapping = getKeyMapping(c);
    if (mapping.keycode == KeyCode::KEY_NONE) {
        return false;
    }
    return tap(mapping.modifier, mapping.keycode, Modifier::NONE, ASCII_KEY_DELAY_MS);
}

bool KeyboardEngine::typeUnicodeChar(uint32_t codepoint) {
    switch (unicodeMethod_) {
        case UnicodeMethod::WINDOWS:
            return typeWindowsUnicode(codepoint);
        case UnicodeMethod::LINUX:
            return typeLinuxUnicode(codepoint);
        case UnicodeMethod::MACOS:
            return typeMacOsUnicode(codepoint);
        case UnicodeMethod::ASCII_ONLY:
        default:
            return typeAsciiFallback(codepoint);
    }
}

bool KeyboardEngine::typeWindowsUnicode(uint32_t codepoint) {
    if (!sendKeyReport(Modifier::LEFT_ALT, KeyCode::KEY_NONE)) return false;
    vTaskDelay(pdMS_TO_TICKS(UNICODE_KEY_DELAY_MS));

    char buf[16];
    snprintf(buf, sizeof(buf), "%lu", (unsigned long)codepoint);

    for (const char* p = buf; *p; p++) {
        if (!tap(Modifier::LEFT_ALT, getNumpadKeycode(*p), Modifier::LEFT_ALT, UNICODE_KEY_DELAY_MS)) {
            return false;
        }
    }

    if (!releaseAllKeys()) return false;
    vTaskDelay(pdMS_TO_TICKS(UNICODE_KEY_DELAY_MS));
    return true;
}

bool KeyboardEngine::typeLinuxUnicode(uint32_t codepoint) {
    if (!tap(Modifier::LEFT_CTRL | Modifier::LEFT_SHIFT, KeyCode::KEY_U, Modifier::NONE,
             UNICODE_KEY_DELAY_MS)) {
        return false;
    }

    char buf[16];
    snprintf(buf, sizeof(buf), "%lx", (unsigned long)codepoint);

    for (const char* p = buf; *p; p++) {
        KeyMapping mapping = getKeyMapping(*p);
        if (!tap(mapping.modifier, mapping.keycode, Modifier::NONE, UNICODE_KEY_DELAY_MS)) {
            return false;
        }
    }

    return tap(Modifier::NONE, KeyCode::KEY_ENTER, Modifier::NONE, UNICODE_KEY_DELAY_MS);
}

bool KeyboardEngine::typeMacOsUnicode(uint32_t codepoint) {
    return typeAsciiFallback(codepoint);
}

bool KeyboardEngine::typeAsciiFallback(uint32_t codepoint) {
    const char* text = asciiFallback(codepoint);
    if (!text) return false;
    for (; *text; ++text) {
        if (!typeAsciiChar(*text)) return false;
    }
    return true;
}

const char* unicodeMethodName(UnicodeMethod method) {
    const auto index = static_cast<size_t>(method);
    return index < std::size(UNICODE_METHOD_NAMES) ? UNICODE_METHOD_NAMES[index] : "?";
}

bool unicodeMethodByName(const char* name, UnicodeMethod& out) {
    if (!name) return false;
    for (size_t i = 0; i < std::size(UNICODE_METHOD_NAMES); ++i) {
        if (strcasecmp(name, UNICODE_METHOD_NAMES[i]) == 0) {
            out = static_cast<UnicodeMethod>(i);
            return true;
        }
    }
    return false;
}

} // namespace cdc::keyboard
