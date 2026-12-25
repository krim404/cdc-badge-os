/**
 * \file PluginInfoView.h
 * \brief Summary of an installed plugin: manifest data, binary size and the
 *        permissions it requests. Doubles as the permission confirmation page.
 */

#pragma once

#include "cdc_views/InfoView.h"
#include "plugin_manager/PluginManifest.h"
#include "plugin_manager/PluginStorage.h"

#include <optional>
#include <string>

namespace cdc::plugin_manager {

/// \brief The space-separated capability ids \p ids as a comma-separated list
///        of their labels in the UI language.
std::string capabilityLabels(const std::string& ids);

class PluginInfoView : public cdc::ui::InfoView {
public:
    /**
     * \brief Shows installed plugin \p id from one read of its files.
     * \param mf Receives the shown manifest.
     * \return Fingerprint of exactly the bytes shown, nullopt without a valid
     *         manifest or a readable binary.
     */
    std::optional<PluginStorage::Fingerprint> loadForPluginId(const std::string& id, PluginManifest& mf);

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
