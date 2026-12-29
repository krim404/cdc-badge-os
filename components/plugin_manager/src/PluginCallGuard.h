/**
 * \file PluginCallGuard.h
 * \brief Ends plugin calls that exceed the limits of PluginCallLimit.h.
 */
#pragma once

namespace cdc::plugin_manager {

class Plugin;

/**
 * \brief Limits the plugin call that runs during its lifetime.
 *
 * A timer checks the clock of the outermost call and terminates the innermost
 * running one once a limit has run out. Nested calls share the clock, so the
 * outer calls end the same way. After the destructor nothing terminates the
 * call any more. One chain of calls runs at a time (the plugin call lock).
 */
class PluginCallGuard {
public:
    /// \param entering The export is plugin_on_enter.
    PluginCallGuard(Plugin& plugin, bool entering);
    ~PluginCallGuard();
    PluginCallGuard(const PluginCallGuard&) = delete;
    PluginCallGuard& operator=(const PluginCallGuard&) = delete;

private:
    Plugin* outer_;
};

/// Marks its lifetime as a wait of the running plugin call. For host functions
/// whose time is bounded by a network timeout.
class PluginCallWait {
public:
    PluginCallWait();
    ~PluginCallWait();
    PluginCallWait(const PluginCallWait&) = delete;
    PluginCallWait& operator=(const PluginCallWait&) = delete;
};

}  // namespace cdc::plugin_manager
