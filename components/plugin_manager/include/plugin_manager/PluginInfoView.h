/**
 * \file PluginInfoView.h
 * \brief Summary of an installed plugin: manifest data, binary size and the
 *        permissions it requests. Doubles as the permission confirmation page.
 */

#pragma once

#include "cdc_views/InfoView.h"

#include <string>

namespace cdc::plugin_manager {

class PluginInfoView : public cdc::ui::InfoView {
public:
    bool loadForPluginId(const std::string& id);

private:
    std::string body_;
};

}  // namespace cdc::plugin_manager
