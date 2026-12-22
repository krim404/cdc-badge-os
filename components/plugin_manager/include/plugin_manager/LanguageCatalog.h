/**
 * \file LanguageCatalog.h
 * \brief Catalog of downloadable UI languages: its default source and its
 *        entries.
 *
 * Language files belong to one firmware version. The default source is
 * `<FEATURE_LANG_CATALOG_URL><APP_VERSION>/`; its catalog is `catalog.json` in
 * that folder (catalogUrl()), written by `tools/build_lang_catalog.py
 * --device`:
 *
 * \code
 * {"languages": [{"code": "fr", "name": "Français", "file": "lang_fr.json",
 *                 "size": 41234, "sha256": "<64 hex digits>",
 *                 "kbd": "kbd_fr.json", "kbd_size": 2345, "kbd_sha256": "<64 hex digits>"}, ...]}
 * \endcode
 *
 * `code` is a language code (isValidLanguageCode()) other than `en`, `name`
 * the language's own name (UTF-8), `file` the file's URL or path relative to
 * the catalog (resolveUrl()), `size` its bytes (at most
 * kMaxLanguageFileBytes) and `sha256` its digest. The badge stores the file as
 * `lang_<code>.json`, whatever `file` names. `kbd`, `kbd_size` and
 * `kbd_sha256` describe the language's keyboard map (cdc_keyboard/KeyMap.h,
 * at most kMaxKeyMapBytes) the same way; the badge stores it as
 * `kbd_<code>.json`. An entry without them has no map.
 */

#pragma once

#include "plugin_manager/ShopCatalog.h"

#include <cstddef>
#include <string>
#include <vector>

namespace cdc::plugin_manager::shop {

/// One language of the catalog.
struct LanguageEntry {
    std::string code;
    std::string name;  ///< Endonym, UTF-8; `code` when the catalog gives none.
    CatalogFile file;
    CatalogFile kbd;   ///< Keyboard map; absent when the catalog lists none.
};

/**
 * \brief Default source of the language catalog for a firmware version.
 * \param base https base URL of the version folders.
 * \param version Firmware version, e.g. "0.9.2".
 * \return \p base, a `/` unless it ends with one, \p version and `/`.
 */
std::string languageSource(const char* base, const char* version);

/**
 * \brief Parses a language catalog. Entries with an invalid or `en` code, a
 *        missing or invalid file, a file over kMaxLanguageFileBytes or a code
 *        seen before are skipped. An invalid keyboard map or one over
 *        kMaxKeyMapBytes is dropped from its entry.
 * \param json Catalog text, need not be NUL-terminated.
 * \param len Length of \p json, at most kCatalogMaxBytes.
 * \param url Catalog URL the file URLs resolve against.
 * \param out Receives the entries in catalog order.
 * \return false when the text is not a catalog object with a `languages` array.
 */
bool parseLanguageCatalog(const char* json, size_t len, const std::string& url,
                          std::vector<LanguageEntry>& out);

/// \return The entry of language \p code, or nullptr.
const LanguageEntry* findLanguage(const std::vector<LanguageEntry>& entries, const std::string& code);

}  // namespace cdc::plugin_manager::shop
