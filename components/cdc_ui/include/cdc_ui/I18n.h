/**
 * \file I18n.h
 * \brief Internationalization with English fallbacks in code, translations
 *        compiled into the firmware and overlay translations loaded at
 *        runtime from a VFAT JSON file.
 *
 * Architecture:
 *  - English fallbacks live in code as `I18nEntry` tables registered by each
 *    module at startup. They sit in rodata and are always available.
 *  - Every other language lives in its own flat file
 *    `/vfat/system/i18n/lang_<code>.json` on the plugins FAT partition, e.g.
 *    `lang_de.json`, with `<code>` matching `[a-z]{2,8}`. The file is a flat
 *    `{ "<key>": "<value>", ... }` object and its `core.lang_name` value is
 *    the language's own display name (endonym). Adding a language is just
 *    dropping a new `lang_<code>.json`; it appears in the picker automatically.
 *  - `assets/i18n/lang_de.json` is also compiled into the firmware. For German
 *    a key missing from the file on the plugins FAT is taken from the
 *    compiled-in file, so an older or edited file never mixes in English;
 *    without a file on the FAT the compiled-in one is used alone. Every other
 *    language falls back to English per key.
 *  - The texts of security prompts (src/SecurityTexts.h) come only from the
 *    firmware: from the compiled-in file of the language, else in English. The
 *    file on the plugins FAT cannot change them.
 *  - The active language's file and compiled-in table are merged into one
 *    PSRAM-backed key-value table; the set of selectable languages is the
 *    compiled-in ones plus those found by scanning the directory.
 *  - Plugin manifest strings keep their own `i18n_strings` map and are
 *    queried via `host_i18n_tr_key` - unchanged by this rewrite.
 *
 * Key conventions:
 *  - `core.*`         for firmware-wide strings.
 *  - `mod_<name>.*`   for module-specific strings.
 *  - Keys are 7-bit ASCII, snake_case, no spaces.
 */

#pragma once

#include "cdc_core/Raii.h"

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct cJSON;

namespace cdc::ui {

/**
 * \brief Single English translation entry.
 *
 * Both fields point to rodata literals. Modules declare static constexpr
 * arrays of these and register them with `I18n::registerEnglishTable()`.
 */
struct I18nEntry {
    const char* key;   ///< Stable string key, e.g. "core.save" or "mod_2fa.codes".
    const char* en;    ///< English translation - rodata literal.
};

/**
 * \brief Internationalization singleton.
 *
 * Lookup order for `tr(key)`:
 *   1. If current language is "en" or no overlay loaded: return English fallback.
 *   2. If the overlay file of the current language has the key and it is no
 *      text of a security prompt (src/SecurityTexts.h): return it.
 *   3. If the compiled-in file of the current language has the key: return it.
 *   4. Else: fall back to English. Returns "?<key>" if even English is missing.
 *
 * Thread safety: registration is expected to happen single-threaded during
 * module init. `tr()` is read-only after all modules have registered.
 */
/// One selectable overlay language: ISO code plus its own display name.
struct OverlayLanguage {
    std::string code;   ///< Language code, e.g. "de" (lower-case).
    std::string name;   ///< Endonym for the picker (CP437-encoded), e.g. "Deutsch".
};

class I18n {
public:
    /// Directory on the plugins FAT holding the per-language files (inside the
    /// hidden system folder so the partition root stays a user area).
    static constexpr const char* OVERLAY_DIR = "/vfat/system/i18n";
    /// Prefix of the language files `lang_<code>.json` in OVERLAY_DIR.
    static constexpr const char* LANGUAGE_FILE_PREFIX = "lang_";

    /// \return Path of the file `<prefix><code>.json` in OVERLAY_DIR.
    static std::string overlayPath(const char* prefix, const std::string& code);

    /// Most files of one prefix overlayCodes() lists.
    static constexpr std::size_t MAX_OVERLAY_FILES = 16;
    /// Longest `core.lang_name` of a language file in bytes, quotes included.
    static constexpr std::size_t MAX_LANG_NAME_BYTES = 64;
    /// Most keys of a language file.
    static constexpr int MAX_LANGUAGE_KEYS = 4096;

    /// \return Language codes (isValidLanguageCode()) of the first MAX_OVERLAY_FILES files
    ///         `<prefix><code>.json` in OVERLAY_DIR, unsorted.
    static std::vector<std::string> overlayCodes(const char* prefix);

    /// Singleton accessor.
    static I18n& instance();

    /**
     * \brief Initialize and load persisted language code from NVS.
     * \return true on success.
     */
    bool init();

    /**
     * \brief Rescan available languages and (re)load the active overlay.
     *
     * Scans `OVERLAY_DIR` for `lang_<code>.json` files to populate the picker
     * list, then parses the file for the current language, with the keys it
     * lacks taken from the compiled-in file of that language, into the active
     * table. A `lang_<code>.json` is a flat object:
     * \code
     * { "core.lang_name": "Deutsch", "core.save": "Speichern", ... }
     * \endcode
     * Safe to call when the current language is "en" (just rescans).
     *
     * \return true if the active overlay loaded (or language is "en"), false
     *         if the active language's file was invalid, or missing without a
     *         compiled-in file.
     */
    bool loadOverlay();

    /**
     * \brief Append English entries to the lookup table.
     *
     * Typically called once per module from its `init()`. Entries are stored
     * by-pointer (no copy); the caller must keep the array alive for the
     * lifetime of the firmware (rodata is fine). A loaded translation of one
     * of these keys whose printf conversions differ from the English text
     * (core::sameConversions()) is dropped; every overlay load drops such translations too.
     *
     * \param entries Pointer to the first entry.
     * \param count   Number of entries.
     */
    void registerEnglishTable(const I18nEntry* entries, std::size_t count);

    /**
     * \brief Look up a translation by key.
     * \param key Stable string key. Must not be null.
     * \return Pointer to translation text. Never null - returns "?<key>" if no match.
     */
    const char* tr(const char* key) const;

    /**
     * \brief Overlay-only lookup with no English fallback.
     *
     * Returns the translation from the currently active overlay language
     * (overlay file, then compiled-in file), or
     * `nullptr` if the key is missing OR the active language is "en". Useful
     * for plugin code that wants to try a namespaced key in the central
     * overlay before falling back to its own English manifest table.
     *
     * \param key Stable string key.
     * \return Pointer into PSRAM overlay storage (stable until the active
     *         language changes), or `nullptr`.
     */
    const char* overlayTr(const char* key) const;

    /// Current language code (lower-case ISO-639-1, e.g. "en", "de").
    const std::string& getLanguageCode() const { return currentLang_; }

    /**
     * \brief Set the active language by code.
     *
     * If the overlay does not contain the requested language, the call still
     * succeeds and persists the choice, but `tr()` will fall back to English
     * until an overlay covering the language is loaded.
     *
     * \param code Language code (e.g. "en", "de"). Empty defaults to "en".
     * \return true on success, false if \p code does not match `[a-z]{2,8}`.
     */
    bool setLanguageCode(const char* code);

    /**
     * \brief Makes \p code the active language and rescans the languages,
     *        with one change callback: setLanguageCode() and loadOverlay() in
     *        one step, for a language file that was just written.
     * \param code Language code (e.g. "en", "de").
     * \return false if \p code does not match `[a-z]{2,8}` or loadOverlay()
     *         failed.
     */
    bool activateLanguage(const char* code);

    /**
     * \brief Rescans the languages of the plugins FAT, for a language file that
     *        was written without a language change. The active translation
     *        table stays, no change callback runs; names languageName()
     *        returned before are invalid afterwards.
     */
    void rescanLanguages() { scanAvailableLanguages(); }

    /// Compiled-in languages and those discovered on the plugins FAT (not "en").
    const std::vector<OverlayLanguage>& availableOverlayLanguages() const { return overlayLangs_; }

    /**
     * \brief Display name (endonym) for a language code, for the picker.
     *
     * "en" returns the in-code English name ("English"); any other code
     * returns the `core.lang_name` read from its `lang_<code>.json` on the
     * plugins FAT or, without one, from the compiled-in file, falling back to
     * the code itself if unknown.
     *
     * \param code Language code (e.g. "en", "de").
     * \return CP437-encoded name; stable until the next rescan.
     */
    const char* languageName(const char* code) const;

    /**
     * \brief Callback invoked whenever the active translation table changes.
     *
     * Triggered on:
     *  - successful `loadOverlay()` (initial load or reload)
     *  - `setLanguageCode()` switching to a different language
     *
     * Pointers returned by `tr()` and `overlayTr()` point into the overlay's
     * PSRAM-backed string storage, which is freed before the callback runs.
     * UI code uses this to drop every view that may hold such a pointer and
     * to refresh cached menu labels.
     */
    using LanguageChangedCallback = std::function<void()>;
    void setOnLanguageChanged(LanguageChangedCallback cb) { onChanged_ = std::move(cb); }

private:
    I18n();

    void registerCoreEnglishTable();
    bool sortIfNeeded() const;
    const char* enLookup(const char* key) const;
    const char* overlayLookup(const char* key) const;
    void loadLanguageFromNvs();
    void saveLanguageToNvs();

    /// Scan OVERLAY_DIR for `lang_<code>.json` files into `overlayLangs_`.
    void scanAvailableLanguages();
    /// Parse a language file of the plugins FAT. \param valid false when the
    /// file exists but cannot be used. \return Parsed object (caller deletes)
    /// or nullptr when the file is missing or invalid.
    cJSON* parseOverlayFile(const std::string& path, bool& valid) const;
    /// Merge `lang_<currentLang_>.json` and the compiled-in file of the
    /// language into the overlay table, the file's keys first.
    /// \return false if the file is invalid or neither source exists.
    bool loadActiveOverlayFile();

    mutable std::vector<I18nEntry> en_;
    mutable bool                   enSorted_ = false;

    // Active-language overlay stored entirely in PSRAM: a packed
    // "key\0value\0..." blob plus a key-sorted reference index for binary
    // search. Keeps the (potentially large) translation table off the scarce
    // internal heap, which WiFi/BLE need for contiguous allocations.
    /// An overlay entry; value is nullptr for a translation dropped by registerEnglishTable().
    struct OverlayRef { const char* key; const char* value; };
    OverlayRef* overlayRef(const char* key) const;
    /**
     * \brief Whether the CP437 translation \p value of \p key has the conversions
     *        of the English text (core::sameConversions()); true without English text.
     */
    bool conversionsMatch(const char* key, const char* value) const;
    struct Overlay {
        cdc::core::PsramUniquePtr<char>       blob;
        cdc::core::PsramUniquePtr<OverlayRef> refs;
        std::size_t                           count = 0;
    };
    /// Makes \p next the active overlay, null for none. The one it replaces
    /// stays allocated until the next call, so a text another task got from
    /// tr() right before a language change stays readable.
    void activateOverlay(std::unique_ptr<Overlay> next);
    std::unique_ptr<Overlay>    overlay_;
    std::unique_ptr<Overlay>    retiredOverlay_;
    std::atomic<const Overlay*> activeOverlay_{nullptr};  ///< overlay_ for tr() on any task.
    std::vector<OverlayLanguage>          overlayLangs_;

    std::string currentLang_ = "en";

    LanguageChangedCallback onChanged_;
};

/// Look up a translation by string key.
inline const char* tr(const char* key)
{
    return I18n::instance().tr(key);
}

}  // namespace cdc::ui
