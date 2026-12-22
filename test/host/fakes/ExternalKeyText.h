/**
 * \file
 * \brief The text a key of an external keyboard types (mod_blekbd
 *        translateKey()), for host tests that include KeyTranslator.cpp.
 */
#pragma once

#include "mod_blekbd/KeyTranslator.h"

#include <string>

/**
 * \brief Text of a key under \p map with the modifier byte \p modifiers.
 * \return "" when the key types no character.
 */
inline std::string externalKeyText(const cdc::keyboard::KeyMap* map, uint8_t usage, uint8_t modifiers,
                                   bool capsLock = false) {
    cdc::ui::KeyboardEvent ev;
    const auto mods = cdc::mod_blekbd::modifiersOf(modifiers, capsLock);
    const bool typed = cdc::mod_blekbd::translateKey(map, usage, mods, &ev);
    return typed && ev.kind == cdc::ui::KeyboardEvent::Kind::TEXT ? ev.text : "";
}
