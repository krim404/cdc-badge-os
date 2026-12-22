/**
 * \file KeyboardLayoutUi.h
 * \brief Menus and shell subcommands of the keyboard settings: a keyboard
 *        layout setting (cdc_ui/LayoutSetting.h), the host layout of the BLE
 *        and USB keyboards or the layout of external keyboards, and the
 *        Unicode input method of a keyboard.
 */

#pragma once

#include "cdc_keyboard/KeyboardEngine.h"

namespace cdc::keyboard {
class KeyboardProviderBase;
}

namespace cdc::ui {

class LayoutSetting;

/// Arguments of the shell subcommand `LAYOUT` (keyboardLayoutCommand()).
inline constexpr const char LAYOUT_COMMAND_ARGS[] = "[AUTO|US|<code>]";
/// Help of the shell subcommand `LAYOUT` of the host layout.
inline constexpr const char HOST_LAYOUT_COMMAND_HELP[] = "Show or set the host keyboard layout (BLE and USB)";
/// Arguments of the shell subcommand `UNICODE` (unicodeMethodCommand()).
inline constexpr const char UNICODE_COMMAND_ARGS[] = "[method]";
/// Help of the shell subcommand `UNICODE`.
inline constexpr const char UNICODE_COMMAND_HELP[] = "Show or set the Unicode input method";

/**
 * \brief Opens the layout list of \p setting: Automatic, US, every keyboard
 *        map the badge has (rescanned) under the name of its language, then
 *        "Download more", which opens the language download without switching
 *        the UI language.
 * \param title List title, translated.
 */
void openKeyboardLayoutMenu(LayoutSetting& setting, const char* title);

/**
 * \brief Shell subcommand `<command> LAYOUT [AUTO|US|<code>]` of \p setting:
 *        prints the choice and the layout in use, or applies and stores a
 *        choice like the menu.
 * \param command Name of the keyboard command for the usage text, e.g. "BLEHID".
 * \param args Subcommand arguments.
 */
void keyboardLayoutCommand(LayoutSetting& setting, const char* command, const char* args);

/// \return Translated name of \p method, as the menu and the status views show it.
const char* unicodeMethodLabel(keyboard::UnicodeMethod method);

/// \brief Opens the list of Unicode input methods of \p kb; a selection is applied and stored.
void openUnicodeMethodMenu(keyboard::KeyboardProviderBase& kb);

/**
 * \brief Shell subcommand `<command> UNICODE [method]` of \p kb: prints the
 *        method, or applies and stores one like the menu.
 * \param command Name of the keyboard command for the usage text, e.g. "BLEHID".
 * \param args Subcommand arguments.
 */
void unicodeMethodCommand(keyboard::KeyboardProviderBase& kb, const char* command, const char* args);

}  // namespace cdc::ui
