#pragma once

/**
 * \file
 * \brief The four favorite slots of the unlocked screen, free of platform code.
 *
 * A slot holds the id of a menu action (MenuActions.h) and the icon the user
 * chose, or nothing. The ids are kept as they are: an id that no longer
 * resolves (a removed plugin) stays in its slot until the user replaces or
 * removes it. FavoritesStore persists the slots.
 */

#include "cdc_os_ui/MenuActions.h"
#include "cdc_views/Icons.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cdc::ui {

/** \brief One favorite slot; an empty id is an empty slot. */
struct Favorite {
    char id[MENU_ID_MAX + 1];
    IconId icon;  ///< Chosen icon; NONE shows the icon of the action.
};

class FavoriteSlots {
public:
    static constexpr uint8_t COUNT = 4;

    /** \brief Slot \p slot, nullptr if it is out of range. */
    const Favorite* at(uint8_t slot) const { return slot < COUNT ? &slots_[slot] : nullptr; }

    /** \brief Whether slot \p slot is empty; true out of range. */
    bool isEmpty(uint8_t slot) const { return slot >= COUNT || slots_[slot].id[0] == '\0'; }

    /**
     * \brief Puts action \p id with icon \p icon into slot \p slot, replacing
     *        what it held.
     * \return false for a slot out of range, an empty or too long id or an
     *         icon that is neither NONE nor valid.
     */
    bool assign(uint8_t slot, const char* id, IconId icon) {
        if (slot >= COUNT || !id || !iconAllowed(icon)) return false;
        const size_t len = std::strlen(id);
        if (len == 0 || len > MENU_ID_MAX) return false;
        std::memcpy(slots_[slot].id, id, len + 1);
        slots_[slot].icon = icon;
        return true;
    }

    /** \brief Sets the icon of a filled slot. \return false for an empty slot or a bad icon. */
    bool setIcon(uint8_t slot, IconId icon) {
        if (isEmpty(slot) || !iconAllowed(icon)) return false;
        slots_[slot].icon = icon;
        return true;
    }

    /** \brief Empties slot \p slot. \return false out of range. */
    bool remove(uint8_t slot) {
        if (slot >= COUNT) return false;
        slots_[slot] = Favorite{};
        return true;
    }

    /**
     * \brief Swaps slot \p slot with its neighbor \p step (-1 left, +1 right).
     * \return false for a slot or neighbor out of range, an empty slot or a
     *         step other than -1 and +1.
     */
    bool move(uint8_t slot, int step) {
        if (isEmpty(slot) || (step != -1 && step != 1)) return false;
        const int other = static_cast<int>(slot) + step;
        if (other < 0 || other >= COUNT) return false;
        const Favorite tmp = slots_[slot];
        slots_[slot] = slots_[other];
        slots_[other] = tmp;
        return true;
    }

    /** \brief The slots as one record, for storage. */
    const void* record() const { return slots_; }
    static constexpr size_t RECORD_BYTES = sizeof(Favorite) * COUNT;

    /**
     * \brief Loads a record written from record().
     * \return false, leaving the slots unchanged, for a record of another
     *         size, an id without its NUL or an invalid icon.
     */
    bool load(const void* record, size_t len) {
        if (!record || len != RECORD_BYTES) return false;
        Favorite next[COUNT];
        std::memcpy(next, record, RECORD_BYTES);
        for (const Favorite& f : next) {
            if (std::memchr(f.id, '\0', sizeof(f.id)) == nullptr || !iconAllowed(f.icon)) return false;
        }
        std::memcpy(slots_, next, RECORD_BYTES);
        return true;
    }

private:
    static bool iconAllowed(IconId icon) { return icon == IconId::NONE || iconValid(icon); }

    Favorite slots_[COUNT] = {};
};

} // namespace cdc::ui
