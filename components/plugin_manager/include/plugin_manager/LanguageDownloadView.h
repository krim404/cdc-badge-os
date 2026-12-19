/**
 * \file LanguageDownloadView.h
 * \brief Settings > Language > Download languages: the language catalog
 *        (LanguageDownload.h).
 *
 * Opening it brings WiFi up on demand and loads the catalog. The first row
 * names the source; Y on it opens a menu to change the source (an https base
 * URL), return to the default source or reload the catalog. Each language
 * row shows the language's own name and code, with a check mark when the badge
 * has it. Y on a language installs it (download and check, unless the badge
 * has the catalog's file) and switches to it; a progress page shows the
 * download and a failure. The switch closes the open views like a language
 * change in Settings > Language.
 */

#pragma once

namespace cdc::plugin_manager {

/// \brief Opens the language catalog and loads it.
void showLanguageDownload();

}  // namespace cdc::plugin_manager
