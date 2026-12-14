/**
 * \file PluginActionQueue.h
 * \brief Bounded FIFO of plugin_on_action calls waiting for the tick task.
 *
 * View callbacks (list select, input save, canvas keys, view hide/show) and key
 * presses while a plugin view has focus run on
 * the task that dispatches the key, under the ViewStack lock. They never call
 * into the plugin there: they push the action here, and the plugin tick task
 * delivers it under the plugin call lock. Not thread-safe; the owner locks.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::plugin_manager {

/// Arguments of one plugin_on_action(id, idx, data) call, or of one
/// plugin_on_button(id) call when `button` is set.
struct PluginAction {
    uint32_t id;
    uint32_t idx;
    uint32_t data;
    bool     button = false;
};

class PluginActionQueue {
public:
    static constexpr size_t kCapacity = 16;

    /// Snapshot of the queued actions, oldest first.
    struct Batch {
        PluginAction items[kCapacity];
        size_t       count = 0;
    };

    /// Append `a`. \return false, keeping the queue unchanged, when it is full.
    bool push(const PluginAction& a)
    {
        if (queued_.count == kCapacity) return false;
        queued_.items[queued_.count++] = a;
        return true;
    }

    /// True while no action is queued.
    [[nodiscard]] bool empty() const { return queued_.count == 0; }

    /// Remove and return every queued action.
    Batch take()
    {
        Batch out = queued_;
        queued_.count = 0;
        return out;
    }

private:
    Batch queued_{};
};

}  // namespace cdc::plugin_manager
