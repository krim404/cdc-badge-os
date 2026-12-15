/**
 * \file
 * \brief Keyboard page usages to characters and editing keys, US and German
 *        layouts, and the press detection over successive reports.
 */

#include "mod_blekbd/KeyTranslator.h"

#include "cdc_keyboard/KeyboardLayout.h"

#include <cstring>

namespace cdc::mod_blekbd {

namespace {

namespace KC = keyboard::KeyCode;
namespace Mod = keyboard::Modifier;
using Kind = ui::KeyboardEvent::Kind;

/// Usages without a constant in cdc_keyboard (HID Usage Tables, 10).
constexpr uint8_t KEY_NON_US_HASH = 0x32;
constexpr uint8_t KEY_CAPS_LOCK = 0x39;
constexpr uint8_t KEY_NON_US_BACKSLASH = 0x64;
constexpr uint8_t KEY_ERROR_ROLL_OVER = 0x01;
constexpr uint8_t FIRST_KEY_USAGE = KC::KEY_A;

/// A key that types a character: plain, with Shift, with AltGr.
struct CharKey {
    uint8_t usage;
    const char* plain;
    const char* shifted;
    const char* altGr;
    bool capsLock;  ///< Caps Lock swaps plain and shifted
};

constexpr CharKey kUsKeys[] = {
    {KC::KEY_1, "1", "!", nullptr, false},
    {KC::KEY_2, "2", "@", nullptr, false},
    {KC::KEY_3, "3", "#", nullptr, false},
    {KC::KEY_4, "4", "$", nullptr, false},
    {KC::KEY_5, "5", "%", nullptr, false},
    {KC::KEY_6, "6", "^", nullptr, false},
    {KC::KEY_7, "7", "&", nullptr, false},
    {KC::KEY_8, "8", "*", nullptr, false},
    {KC::KEY_9, "9", "(", nullptr, false},
    {KC::KEY_0, "0", ")", nullptr, false},
    {KC::KEY_MINUS, "-", "_", nullptr, false},
    {KC::KEY_EQUAL, "=", "+", nullptr, false},
    {KC::KEY_LEFTBRACKET, "[", "{", nullptr, false},
    {KC::KEY_RIGHTBRACKET, "]", "}", nullptr, false},
    {KC::KEY_BACKSLASH, "\\", "|", nullptr, false},
    {KEY_NON_US_HASH, "#", "~", nullptr, false},
    {KC::KEY_SEMICOLON, ";", ":", nullptr, false},
    {KC::KEY_QUOTE, "'", "\"", nullptr, false},
    {KC::KEY_GRAVE, "`", "~", nullptr, false},
    {KC::KEY_COMMA, ",", "<", nullptr, false},
    {KC::KEY_PERIOD, ".", ">", nullptr, false},
    {KC::KEY_SLASH, "/", "?", nullptr, false},
    {KEY_NON_US_BACKSLASH, "\\", "|", nullptr, false},
};

// Dead keys (^, the accents) type their own sign; they compose nothing.
constexpr CharKey kDeKeys[] = {
    {KC::KEY_1, "1", "!", nullptr, false},
    {KC::KEY_2, "2", "\"", "²", false},
    {KC::KEY_3, "3", "§", "³", false},
    {KC::KEY_4, "4", "$", nullptr, false},
    {KC::KEY_5, "5", "%", nullptr, false},
    {KC::KEY_6, "6", "&", nullptr, false},
    {KC::KEY_7, "7", "/", "{", false},
    {KC::KEY_8, "8", "(", "[", false},
    {KC::KEY_9, "9", ")", "]", false},
    {KC::KEY_0, "0", "=", "}", false},
    {KC::KEY_MINUS, "ß", "?", "\\", false},
    {KC::KEY_EQUAL, "´", "`", nullptr, false},
    {KC::KEY_LEFTBRACKET, "ü", "Ü", nullptr, true},
    {KC::KEY_RIGHTBRACKET, "+", "*", "~", false},
    {KC::KEY_BACKSLASH, "#", "'", nullptr, false},
    {KEY_NON_US_HASH, "#", "'", nullptr, false},
    {KC::KEY_SEMICOLON, "ö", "Ö", nullptr, true},
    {KC::KEY_QUOTE, "ä", "Ä", nullptr, true},
    {KC::KEY_GRAVE, "^", "°", nullptr, false},
    {KC::KEY_COMMA, ",", ";", nullptr, false},
    {KC::KEY_PERIOD, ".", ":", nullptr, false},
    {KC::KEY_SLASH, "-", "_", nullptr, false},
    {KEY_NON_US_BACKSLASH, "<", ">", "|", false},
    {KC::KEY_Q, "q", "Q", "@", true},
    {KC::KEY_E, "e", "E", "€", true},
    {KC::KEY_M, "m", "M", "µ", true},
    // QWERTZ: Y and Z swap places.
    {KC::KEY_Y, "z", "Z", nullptr, true},
    {KC::KEY_Z, "y", "Y", nullptr, true},
};

/// Keypad keys with Num Lock on; the German decimal key types a comma.
constexpr CharKey kKeypadKeys[] = {
    {KC::KEY_KP_DIVIDE, "/", "/", nullptr, false},
    {KC::KEY_KP_MULTIPLY, "*", "*", nullptr, false},
    {KC::KEY_KP_MINUS, "-", "-", nullptr, false},
    {KC::KEY_KP_PLUS, "+", "+", nullptr, false},
    {KC::KEY_KP_1, "1", "1", nullptr, false},
    {KC::KEY_KP_2, "2", "2", nullptr, false},
    {KC::KEY_KP_3, "3", "3", nullptr, false},
    {KC::KEY_KP_4, "4", "4", nullptr, false},
    {KC::KEY_KP_5, "5", "5", nullptr, false},
    {KC::KEY_KP_6, "6", "6", nullptr, false},
    {KC::KEY_KP_7, "7", "7", nullptr, false},
    {KC::KEY_KP_8, "8", "8", nullptr, false},
    {KC::KEY_KP_9, "9", "9", nullptr, false},
    {KC::KEY_KP_0, "0", "0", nullptr, false},
};

struct EditKey {
    uint8_t usage;
    Kind kind;
};

constexpr EditKey kEditKeys[] = {
    {KC::KEY_ENTER, Kind::ENTER},     {KC::KEY_KP_ENTER, Kind::ENTER},
    {KC::KEY_BACKSPACE, Kind::BACKSPACE}, {KC::KEY_DELETE, Kind::DELETE},
    {KC::KEY_LEFT, Kind::LEFT},       {KC::KEY_RIGHT, Kind::RIGHT},
    {KC::KEY_UP, Kind::UP},           {KC::KEY_DOWN, Kind::DOWN},
    {KC::KEY_HOME, Kind::HOME},       {KC::KEY_END, Kind::END},
};

template <size_t N>
const CharKey* findKey(const CharKey (&table)[N], uint8_t usage) {
    for (const CharKey& k : table) {
        if (k.usage == usage) return &k;
    }
    return nullptr;
}

bool setText(ui::KeyboardEvent* out, const char* text) {
    if (!text) return false;
    const size_t n = std::strlen(text);
    if (n == 0 || n >= sizeof(out->text)) return false;
    out->kind = Kind::TEXT;
    std::memcpy(out->text, text, n + 1);
    return true;
}

/// \brief Character of a table key under the modifiers.
bool typeKey(const CharKey& k, const KeyModifiers& mods, ui::KeyboardEvent* out) {
    if (mods.altGr) return setText(out, k.altGr);
    const bool upper = mods.shift != (k.capsLock && mods.capsLock);
    return setText(out, upper ? k.shifted : k.plain);
}

}  // namespace

KeyModifiers modifiersOf(uint8_t m, bool capsLock) {
    const bool ctrl = (m & (Mod::LEFT_CTRL | Mod::RIGHT_CTRL)) != 0;
    const bool leftAlt = (m & Mod::LEFT_ALT) != 0;
    const bool gui = (m & (Mod::LEFT_GUI | Mod::RIGHT_GUI)) != 0;
    KeyModifiers mods;
    mods.shift = (m & (Mod::LEFT_SHIFT | Mod::RIGHT_SHIFT)) != 0;
    mods.altGr = (m & Mod::RIGHT_ALT) != 0 || (ctrl && leftAlt);
    mods.control = (ctrl && !mods.altGr) || gui || (leftAlt && !ctrl);
    mods.capsLock = capsLock;
    return mods;
}

bool translateKey(KeyLayout layout, uint8_t usage, const KeyModifiers& mods, ui::KeyboardEvent* out) {
    if (!out) return false;
    *out = ui::KeyboardEvent();
    out->shift = mods.shift;

    for (const EditKey& k : kEditKeys) {
        if (k.usage == usage) {
            out->kind = k.kind;
            return true;
        }
    }
    if (mods.control) return false;

    if (usage == KC::KEY_SPACE) return setText(out, " ");
    if (usage == KC::KEY_KP_PERIOD) return setText(out, layout == KeyLayout::DE ? "," : ".");
    if (const CharKey* k = findKey(kKeypadKeys, usage)) return setText(out, k->plain);

    const CharKey* k = layout == KeyLayout::DE ? findKey(kDeKeys, usage) : findKey(kUsKeys, usage);
    if (k) return typeKey(*k, mods, out);

    if (usage >= KC::KEY_A && usage <= KC::KEY_Z) {
        if (mods.altGr) return false;
        const char lower[] = {static_cast<char>('a' + (usage - KC::KEY_A)), '\0'};
        const char upper[] = {static_cast<char>('A' + (usage - KC::KEY_A)), '\0'};
        return setText(out, mods.shift != mods.capsLock ? upper : lower);
    }
    return false;
}

void KeyDecoder::reset() {
    pressedCount_ = 0;
    capsLock_ = false;
    escapeDownMs_ = 0;
}

bool KeyDecoder::wasPressed(uint8_t usage) const {
    for (uint8_t i = 0; i < pressedCount_; ++i) {
        if (pressed_[i] == usage) return true;
    }
    return false;
}

uint8_t KeyDecoder::feed(KeyLayout layout, const KeyboardReport& report, uint32_t nowMs,
                         ui::KeyboardEvent* events) {
    if (!events) return 0;
    const uint8_t count = report.keyCount > MAX_REPORT_KEYS ? MAX_REPORT_KEYS : report.keyCount;
    for (uint8_t i = 0; i < count; ++i) {
        // Too many keys held: the report names none; the state stays.
        if (report.keys[i] == KEY_ERROR_ROLL_OVER) return 0;
    }
    auto inReport = [&](uint8_t usage) {
        for (uint8_t i = 0; i < count; ++i) {
            if (report.keys[i] == usage) return true;
        }
        return false;
    };

    uint8_t n = 0;
    if (wasPressed(KC::KEY_ESCAPE) && !inReport(KC::KEY_ESCAPE)) {
        events[n] = ui::KeyboardEvent();
        events[n].kind = nowMs - escapeDownMs_ >= LONG_PRESS_MS ? ui::KeyboardEvent::Kind::CANCEL
                                                                : ui::KeyboardEvent::Kind::ESCAPE;
        ++n;
    }

    KeyModifiers mods = modifiersOf(report.modifiers, capsLock_);
    uint8_t next[MAX_REPORT_KEYS];
    uint8_t nextCount = 0;
    for (uint8_t i = 0; i < count; ++i) {
        const uint8_t usage = report.keys[i];
        if (usage < FIRST_KEY_USAGE) continue;
        next[nextCount++] = usage;
        if (wasPressed(usage)) continue;
        if (usage == KC::KEY_ESCAPE) {
            escapeDownMs_ = nowMs;
        } else if (usage == KEY_CAPS_LOCK) {
            capsLock_ = !capsLock_;
            mods.capsLock = capsLock_;
        } else if (n < MAX_EVENTS && translateKey(layout, usage, mods, &events[n])) {
            ++n;
        }
    }
    std::memcpy(pressed_, next, nextCount);
    pressedCount_ = nextCount;
    return n;
}

}  // namespace cdc::mod_blekbd
