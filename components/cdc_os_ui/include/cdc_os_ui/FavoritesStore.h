#pragma once

/**
 * \file
 * \brief The favorite slots of the badge, kept in NVS.
 */

#include "cdc_os_ui/FavoriteSlots.h"

namespace cdc::ui {

/**
 * \brief The favorite slots of the badge, loaded from NVS at boot and stored
 *        after each change. UI task only.
 */
class FavoritesStore {
public:
    static FavoritesStore& instance();

    /** \brief Reads the stored slots; a missing or unreadable record leaves them empty. */
    void load();

    const FavoriteSlots& slots() const { return slots_; }

    /** \brief The slots to change; save() stores the change. */
    FavoriteSlots& edit() { return slots_; }

    /**
     * \brief Stores the slots and raises generation().
     * \return false if NVS refused the write.
     */
    bool save();

    /** \brief Count of save() calls since boot; a change means the slots may have changed. */
    uint32_t generation() const { return generation_; }

private:
    FavoritesStore() = default;

    FavoriteSlots slots_;
    uint32_t generation_ = 0;
};

/**
 * \brief Writes the icon a favorite shows: the icon chosen for it, else the
 *        icon of its action.
 * \param action The resolved action of \p fav.
 * \param out ICON_BYTES bytes.
 * \return false if neither has an icon.
 */
bool favoriteIconBitmap(const Favorite& fav, const ResolvedAction& action, uint8_t* out);

} // namespace cdc::ui
