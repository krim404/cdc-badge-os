/**
 * \file LanguageDownloadView.h
 * \brief Settings > Language > Download languages: the language catalog
 *        (LanguageDownload.h).
 *
 * Opening it brings WiFi up on demand and loads the catalog. The first row
 * names the source; Y on it opens a menu to change the source (an https base
 * URL), return to the default source or reload the catalog. Each language
 * row shows the language's own name and code, with a check mark when the badge
 * has it. Y on a language installs it with its keyboard map (download and
 * check, unless the badge has the catalog's file) and, when opened with
 * activation, switches to it; a progress page shows the download and a
 * failure. The switch closes the open views like a language change in
 * Settings > Language.
 */

#pragma once

namespace cdc::plugin_manager {

/**
 * \brief Opens the language catalog and loads it.
 * \param activate true to switch to a language once it is installed; false
 *        installs it and its keyboard map only.
 */
void showLanguageDownload(bool activate = true);

}  // namespace cdc::plugin_manager
