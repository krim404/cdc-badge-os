/**
 * \file BuiltinLanguages.h
 * \brief The languages compiled into the firmware (EMBED_TXTFILES of
 *        assets/i18n, NUL-terminated): the language file and, if the
 *        language has one, its keyboard map.
 */

#pragma once

#include <string>

extern "C" const char kLangDeJson[] asm("_binary_lang_de_json_start");
extern "C" const char kKbdDeJson[] asm("_binary_kbd_de_json_start");

namespace cdc::ui {

/// A language compiled into the firmware.
struct BuiltinLanguage {
    const char* code;
    const char* languageJson;  ///< `lang_<code>.json`.
    const char* keyboardJson;  ///< `kbd_<code>.json`; nullptr without a keyboard map.
};

inline constexpr BuiltinLanguage BUILTIN_LANGUAGES[] = {
    {"de", kLangDeJson, kKbdDeJson},
};

/// \return The compiled-in language \p code, nullptr if there is none.
inline const BuiltinLanguage* findBuiltinLanguage(const std::string& code) {
    for (const auto& lang : BUILTIN_LANGUAGES) {
        if (code == lang.code) return &lang;
    }
    return nullptr;
}

}  // namespace cdc::ui
