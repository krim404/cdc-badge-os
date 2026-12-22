#pragma once

#include "cdc_keyboard/KeyboardLayout.h"
#include "cdc_ui/KeyboardInput.h"
#include "mod_blekbd/HidReportParser.h"

#include <cstddef>
#include <cstdint>

namespace cdc::mod_blekbd {

/// Modifier state for one key press.
struct KeyModifiers {
    bool shift = false;
    bool altGr = false;     ///< Right Alt, or Ctrl together with left Alt
    bool control = false;   ///< Ctrl without AltGr: no characters
    bool capsLock = false;
};

/// \brief Modifier state of a report's modifier byte (HID usages E0 to E7).
KeyModifiers modifiersOf(uint8_t modifierByte, bool capsLock);

/**
 * \brief Translates a pressed key (Keyboard page usage) under a keyboard map
 *        (keyboard::getKeyChar()). Caps Lock swaps the cases of a key whose
 *        two characters are the cases of one letter; AltGr takes the AltGr
 *        character also with Shift when the layout has no other; the ISO key
 *        right of the left Shift and the ISO hash key type as Backslash when
 *        the layout puts nothing on them, as hosts do; the keypad types its
 *        digits and signs, its decimal key the map's decimal character.
 * \param map Keyboard map; nullptr for US QWERTY.
 * \param out Receives the event: a character (UTF-8) or an editing key.
 * \return false for a key without meaning on the badge (function keys,
 *         Escape, Caps Lock, modifiers, a character key with Ctrl, a key the
 *         layout puts no character on).
 */
bool translateKey(const keyboard::KeyMap* map, uint8_t usage, const KeyModifiers& mods, ui::KeyboardEvent* out);

/**
 * \brief Turns successive keyboard reports into key events: a key counts when
 *        it appears in a report; Escape counts when it is released, as a
 *        long Escape (system cancel) after LONG_PRESS_MS; Caps Lock toggles.
 *        Key repeat is not generated.
 */
class KeyDecoder {
public:
    /// Hold time of Escape for the system cancel, as the keypad's long N.
    static constexpr uint32_t LONG_PRESS_MS = 800;
    /// Events one report yields at most.
    static constexpr uint8_t MAX_EVENTS = MAX_REPORT_KEYS + 1;

    /// \brief Forgets the pressed keys and Caps Lock (new link).
    void reset();

    /**
     * \brief Feeds one report.
     * \param map Keyboard map of the keys (translateKey()); nullptr for US QWERTY.
     * \param nowMs Monotonic milliseconds of its arrival.
     * \param events Output array of MAX_EVENTS entries.
     * \return Number of events written.
     */
    uint8_t feed(const keyboard::KeyMap* map, const KeyboardReport& report, uint32_t nowMs,
                 ui::KeyboardEvent* events);

private:
    bool wasPressed(uint8_t usage) const;

    uint8_t pressed_[MAX_REPORT_KEYS] = {};
    uint8_t pressedCount_ = 0;
    bool capsLock_ = false;
    uint32_t escapeDownMs_ = 0;
};

}  // namespace cdc::mod_blekbd
