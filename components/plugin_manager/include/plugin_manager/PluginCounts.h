#pragma once

/**
 * \file
 * \brief The counts plugins show (host_ui_set_count), kept in NVS across
 *        unloads and restarts.
 */

#include "plugin_manager/PluginCountTable.h"

#include <atomic>
#include <cstdint>

namespace cdc::plugin_manager {

/**
 * \brief The plugin counts of the badge. Safe from any task; the table loads
 *        from NVS on first use and is stored on each change.
 */
class PluginCounts {
public:
    static PluginCounts& instance();

    /** \brief Count of plugin \p id, 0 if it has none. */
    uint16_t get(const char* id);

    /**
     * \brief Sets the count of plugin \p id (0 removes it) and stores a change.
     * \return false if the table is full or NVS refused the write.
     */
    bool set(const char* id, uint16_t count);

    /** \brief Changes with each stored change, for views that show the counts. */
    uint32_t generation() const { return generation_.load(std::memory_order_acquire); }

private:
    PluginCounts() = default;
    void loadOnce();
    bool save();

    PluginCountTable table_;
    bool loaded_ = false;
    std::atomic<uint32_t> generation_{0};
};

} // namespace cdc::plugin_manager
