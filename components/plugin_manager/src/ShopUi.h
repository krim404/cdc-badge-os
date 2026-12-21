/**
 * \file ShopUi.h
 * \brief UI parts shared by the download catalog views (plugin shop,
 *        language download): WiFi on demand and the source menu.
 *        Main task only.
 */

#pragma once

#include "plugin_manager/ShopJob.h"

#include <string>

namespace cdc::plugin_manager::shop {

/// A job started once WiFi is up; \p connected is false when no connection came up.
using WifiJob = void (*)(bool connected);

/**
 * \brief Runs \p job at once with WiFi up, else after the shared on-demand
 *        WiFi request (cdc::ui::requestWifiConnection()), which opens the WiFi
 *        setup when no network is stored. The started job holds its own
 *        connection.
 */
void withWifi(WifiJob job);

/// i18n keys of a source menu.
struct SourceTexts {
    const char* title;     ///< Source row and menu title, e.g. "Shop".
    const char* change;    ///< Menu entry that edits the URL.
    const char* reset;     ///< Menu entry that returns to the default.
    const char* prompt;    ///< Title of the URL input.
    const char* invalid;   ///< Error toast for an invalid URL.
    const char* untrusted = nullptr;  ///< Warning after a change away from the default, or nullptr.
};

/// \return Source row label: the title, then the source without its scheme.
std::string sourceLabel(const SourceSetting& source, const SourceTexts& texts);

/**
 * \brief Opens the source menu: change the URL, return to the default or
 *        reload. \p reload runs after each successful change and for reload.
 * \param texts Static storage.
 */
void showSourceMenu(SourceSetting& source, const SourceTexts& texts, void (*reload)());

}  // namespace cdc::plugin_manager::shop
