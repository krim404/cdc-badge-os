/**
 * \file
 * \brief Keyboard page usages to characters (under a keyboard map) and editing
 *        keys, and the press detection over successive reports.
 */

#include "mod_blekbd/KeyTranslator.h"

#include "cdc_core/StringUtils.h"

#include <cstring>

namespace cdc::mod_blekbd {

namespace {

namespace KC = keyboard::KeyCode;
namespace Mod = keyboard::Modifier;
using Kind = ui::KeyboardEvent::Kind;

constexpr uint8_t FIRST_KEY_USAGE = KC::KEY_A;

/// Code point distance of the two cases of an ASCII or Latin-1 letter.
constexpr uint32_t CASE_DISTANCE = 0x20;
/// Lower case Latin-1 letters, without the division sign.
constexpr uint32_t LATIN1_LOWER_FIRST = 0xE0;
constexpr uint32_t LATIN1_LOWER_LAST = 0xFE;
constexpr uint32_t LATIN1_DIVIDE = 0xF7;
/// Latin Extended-A: each lower case letter follows its upper case letter.
constexpr uint32_t LATIN_EXT_A_FIRST = 0x100;
constexpr uint32_t LATIN_EXT_A_LAST = 0x17F;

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

/// \brief Makes \p out the character \p cp; false for none (0).
bool setChar(ui::KeyboardEvent* out, uint32_t cp) {
    if (cp == 0) return false;
    const size_t n = core::encodeUtf8(cp, out->text);
    if (n == 0) return false;
    out->text[n] = '\0';
    out->kind = Kind::TEXT;
    return true;
}

/// \brief Whether \p lower and \p upper are the two cases of one letter.
bool isCasePair(uint32_t lower, uint32_t upper) {
    const bool latin1 = (lower >= 'a' && lower <= 'z') ||
                        (lower >= LATIN1_LOWER_FIRST && lower <= LATIN1_LOWER_LAST && lower != LATIN1_DIVIDE);
    if (latin1) return upper + CASE_DISTANCE == lower;
    return lower > LATIN_EXT_A_FIRST && lower <= LATIN_EXT_A_LAST && upper + 1 == lower;
}

/// \brief Key whose characters \p usage types: Backslash for an ISO key the layout leaves empty.
uint8_t characterKey(const keyboard::KeyMap* map, uint8_t usage) {
    const bool isoKey = usage == KC::KEY_NONUS_HASH || usage == KC::KEY_NONUS_BACKSLASH;
    return isoKey && keyboard::getKeyChar(map, usage, Mod::NONE) == 0 ? KC::KEY_BACKSLASH : usage;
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

bool translateKey(const keyboard::KeyMap* map, uint8_t usage, const KeyModifiers& mods, ui::KeyboardEvent* out) {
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

    if (usage == KC::KEY_SPACE) return setChar(out, ' ');
    if (usage == KC::KEY_KP_PERIOD) return setChar(out, map ? map->decimal : '.');
    if (const char keypad = keyboard::getKeypadChar(usage)) return setChar(out, static_cast<uint8_t>(keypad));

    const uint8_t key = characterKey(map, usage);
    const uint8_t level = mods.altGr ? Mod::RIGHT_ALT : Mod::NONE;
    const uint32_t plain = keyboard::getKeyChar(map, key, level);
    uint32_t shifted = keyboard::getKeyChar(map, key, level | Mod::LEFT_SHIFT);
    if (mods.altGr && shifted == 0) shifted = plain;
    const bool upper = mods.shift != (mods.capsLock && !mods.altGr && isCasePair(plain, shifted));
    return setChar(out, upper ? shifted : plain);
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

uint8_t KeyDecoder::feed(const keyboard::KeyMap* map, const KeyboardReport& report, uint32_t nowMs,
                         ui::KeyboardEvent* events) {
    if (!events) return 0;
    const uint8_t count = report.keyCount > MAX_REPORT_KEYS ? MAX_REPORT_KEYS : report.keyCount;
    for (uint8_t i = 0; i < count; ++i) {
        // Too many keys held: the report names none; the state stays.
        if (report.keys[i] == KC::KEY_ERROR_ROLL_OVER) return 0;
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
        } else if (usage == KC::KEY_CAPS_LOCK) {
            capsLock_ = !capsLock_;
            mods.capsLock = capsLock_;
        } else if (n < MAX_EVENTS && translateKey(map, usage, mods, &events[n])) {
            ++n;
        }
    }
    std::memcpy(pressed_, next, nextCount);
    pressedCount_ = nextCount;
    return n;
}

}  // namespace cdc::mod_blekbd
