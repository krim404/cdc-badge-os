/**
 * \file PluginShopView.h
 * \brief Plugins > Download plugins: the catalog of the plugin shop
 *        (PluginShop.h).
 *
 * Opening it loads the catalog; WiFi must be connected already. The first row
 * names the shop source; Y on it opens a menu to change the source (an https
 * base URL), return to the default source or reload the catalog. Each
 * plugin row shows the name, the catalog version, a check mark when that
 * version is installed or an up arrow when an older one is, and the short
 * description. Y on a plugin downloads its manifest and shows the plugin page
 * with the permissions it requests; Y there downloads, checks and installs it,
 * N cancels. A progress page shows the download and the outcome.
 */

#pragma once

namespace cdc::plugin_manager {

/// \brief Opens the plugin shop and loads its catalog.
void showPluginShop();

}  // namespace cdc::plugin_manager
