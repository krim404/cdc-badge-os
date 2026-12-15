#pragma once

/**
 * \file
 * \brief The counts plugins show on their favorite tile and in the plugin
 *        list (host_ui_set_count), free of platform code. PluginCounts keeps
 *        them in NVS.
 */

#include "plugin_manager/PluginId.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cdc::plugin_manager {

/** \brief The count of one plugin; an empty id is a free entry. */
struct PluginCountEntry {
    char id[PLUGIN_ID_MAX_LEN + 1];
    uint16_t count;
};

/**
 * \brief Counts of up to CAPACITY plugins. A count of 0 is not stored.
 */
class PluginCountTable {
public:
    static constexpr uint8_t CAPACITY = 16;
    static constexpr size_t RECORD_BYTES = sizeof(PluginCountEntry) * CAPACITY;

    /** \brief Count of plugin \p id, 0 if it has none. */
    uint16_t get(const char* id) const {
        const PluginCountEntry* e = find(id);
        return e ? e->count : 0;
    }

    /**
     * \brief Sets the count of plugin \p id; 0 removes it.
     * \return Whether the table changed. A new count while all CAPACITY
     *         entries are taken, or an invalid id, changes nothing.
     */
    bool set(const char* id, uint16_t count) {
        if (!isValidPluginId(id)) return false;
        PluginCountEntry* e = find(id);
        if (count == 0) {
            if (!e) return false;
            *e = PluginCountEntry{};
            return true;
        }
        if (e) {
            if (e->count == count) return false;
            e->count = count;
            return true;
        }
        for (PluginCountEntry& f : entries_) {
            if (f.id[0] != '\0') continue;
            std::memcpy(f.id, id, std::strlen(id) + 1);
            f.count = count;
            return true;
        }
        return false;
    }

    const void* record() const { return entries_; }

    /**
     * \brief Loads a record written from record().
     * \return false, leaving the table unchanged, for a record of another size
     *         or an entry with an invalid id.
     */
    bool load(const void* record, size_t len) {
        if (!record || len != RECORD_BYTES) return false;
        PluginCountEntry next[CAPACITY];
        std::memcpy(next, record, RECORD_BYTES);
        for (const PluginCountEntry& e : next) {
            if (std::memchr(e.id, '\0', sizeof(e.id)) == nullptr) return false;
            if (e.id[0] != '\0' && (!isValidPluginId(e.id) || e.count == 0)) return false;
        }
        std::memcpy(entries_, next, RECORD_BYTES);
        return true;
    }

private:
    PluginCountEntry* find(const char* id) {
        return const_cast<PluginCountEntry*>(static_cast<const PluginCountTable*>(this)->find(id));
    }
    const PluginCountEntry* find(const char* id) const {
        if (!id || id[0] == '\0') return nullptr;
        for (const PluginCountEntry& e : entries_) {
            if (std::strcmp(e.id, id) == 0) return &e;
        }
        return nullptr;
    }

    PluginCountEntry entries_[CAPACITY] = {};
};

} // namespace cdc::plugin_manager
