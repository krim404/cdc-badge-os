/**
 * \file Prerequisites.h
 * \brief Walks the prerequisites list of a plugin manifest before plugin_on_enter.
 *
 * Each prerequisite either checks a precondition (`time_synced`,
 * `battery_min`, `unlocked`, ...) or brings up a resource (`wifi_connected`,
 * only for a plugin with the `wifi` capability). An unknown name fails the
 * start. A failed check follows the entry's `on_fail`: `abort` (default, also
 * for unknown values) fails the start, `warn` logs and continues, `callback`
 * calls plugin_on_prerequisite_failed(index, HOST_ERR_* code) and continues if
 * it returns 0. Acquired resources are tracked on the Plugin so PluginManager
 * releases them in reverse order when the plugin unloads.
 */

#pragma once

#include "plugin_manager/Plugin.h"

namespace cdc::plugin_manager {

enum class PrereqResult {
    Ok,            // every prerequisite holds, or its failure was accepted by on_fail
    HardFailed,    // the host must not start the plugin
};

class Prerequisites {
public:
    /**
     * \brief Walk the plugin's prerequisite list in order. Marks acquired
     *        resources on the Plugin so release() can undo them later.
     * \param out_failed_name Set to the failing prerequisite name if !=Ok.
     * \param out_on_fail     Set to its on_fail value if !=Ok.
     * \return HardFailed also when plugin_on_prerequisite_failed is missing,
     *         traps (see Plugin::lastCallTrapped) or returns non-zero.
     */
    [[nodiscard]] static PrereqResult walk(Plugin& plugin,
                                           std::string& out_failed_name,
                                           std::string& out_on_fail);

    /**
     * \brief Release every resource the plugin acquired during walk(),
     *        in reverse order of acquisition.
     */
    static void release(Plugin& plugin);
};

}  // namespace cdc::plugin_manager
