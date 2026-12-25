/**
 * \file KeyMap.h
 * \brief Keyboard map files: the keyboard layout of a language as data, for
 *        typing into a host and for reading an external keyboard.
 *
 * A keyboard map `kbd_<code>.json` sits next to the language file
 * `lang_<code>.json` (cdc::ui::I18n::OVERLAY_DIR on the badge, assets/i18n in
 * the repo) and lists the key of every character the layout types:
 *
 * \code
 * {"name": "German", "source": "xkeyboard-config 2.49, symbols/de(basic) on symbols/pc",
 *  "decimal": ",", "keys": {"y": "1d", "Y": "s1d", "@": "a14", "^": "d35", ...}}
 * \endcode
 *
 * `name` is the layout's name, kMaxKeyMapNameBytes at most. `source` names the data the map was built from
 * and is not read. `decimal`, optional, is the one character the keypad
 * decimal key types, "." without it. Each member of `keys` is one character
 * (one code point isMappedChar() accepts: not a control character, not the
 * space, the no-break space or the soft hyphen) and its key: the optional
 * flags `s` (Shift), `a` (AltGr, the right Alt key) and `d` (dead key: a Space
 * follows, so the character itself comes out), in this order, then the HID
 * usage of the key as two lowercase hex digits, one of kMapUsages. No two
 * characters share a key and its modifiers, so a key of an external keyboard
 * reads back as one character. A character the map does not list has no key
 * under the layout. Control characters and the space have their US key on
 * every layout. tools/kbd_maps.py builds and checks the maps of assets/i18n
 * with the same rules.
 */

#pragma once

#include "cdc_keyboard/KeyboardLayout.h"

#include <cstddef>
#include <cstdint>

namespace cdc::keyboard {

/// Largest keyboard map file in bytes.
inline constexpr size_t kMaxKeyMapBytes = 16u * 1024u;
/// Longest name of a keyboard map in bytes.
inline constexpr size_t kMaxKeyMapNameBytes = 64;
/// Most characters a keyboard map lists.
inline constexpr size_t kMaxKeyMapKeys = 256;

/// HID usages from \p first to \p last, both included.
struct UsageRange {
    uint8_t first;
    uint8_t last;
};

/**
 * HID usages a keyboard map may name: the character keys of the main block,
 * the usages of tools/kbd_maps.py KEY_USAGE (tools/tests/test_kbd_maps.py
 * checks that both agree).
 */
inline constexpr UsageRange kMapUsages[] = {
    {KeyCode::KEY_A, KeyCode::KEY_0},
    {KeyCode::KEY_MINUS, KeyCode::KEY_BACKSLASH},
    {KeyCode::KEY_SEMICOLON, KeyCode::KEY_SLASH},
    {KeyCode::KEY_NONUS_BACKSLASH, KeyCode::KEY_NONUS_BACKSLASH},
};

/**
 * \brief Parses and checks a keyboard map. A map that breaks a rule of the
 *        format (size, JSON, name, decimal, a key or value, a character
 *        listed twice, a key and modifiers listed twice, too many keys) is
 *        refused as a whole with a log line.
 * \param json Map text, need not be NUL-terminated.
 * \param len Length of \p json in bytes.
 * \param code Language code the map belongs to, stored in \p out.
 * \param out Receives the map; written only on success.
 * \return true if the map is valid.
 */
bool parseKeyMap(const char* json, size_t len, const char* code, KeyMap& out);

}  // namespace cdc::keyboard
