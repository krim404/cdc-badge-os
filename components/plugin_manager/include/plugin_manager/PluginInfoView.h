/**
 * \file PluginInfoView.h
 * \brief Summary of an installed plugin: manifest data, binary size and the
 *        permissions it requests. Doubles as the permission confirmation page.
 */

#pragma once

#include "cdc_views/InfoView.h"
#include "plugin_manager/PluginManifest.h"

#include <string>

namespace cdc::plugin_manager {

/// \brief The space-separated capability ids \p ids as a comma-separated list
///        of their labels in the UI language.
std::string capabilityLabels(const std::string& ids);

class PluginInfoView : public cdc::ui::InfoView {
public:
    /// \brief Shows installed plugin \p id. \return false without a valid manifest.
    bool loadForPluginId(const std::string& id);

    /**
     * \brief Shows the plugin of manifest \p mf.
     * \param wasmBytes Size of its binary in bytes.
     * \param extra Text shown above the description, may be empty.
     */
    void loadForManifest(const PluginManifest& mf, long wasmBytes, const std::string& extra);

private:
    std::string body_;
};

}  // namespace cdc::plugin_manager
