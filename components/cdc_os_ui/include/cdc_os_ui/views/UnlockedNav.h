#pragma once

/**
 * \file
 * \brief Focus of the unlocked screen, free of platform code: one item of the
 *        status bar or of the tile row.
 */

#include "cdc_views/KeyCodes.h"

#include <cstdint>

namespace cdc::ui {

class UnlockedNav {
public:
    enum class Row : uint8_t { BAR, TILES };

    /// Selectable status icons (StatusSlot order) and tiles (light, alarm, favorites).
    static constexpr uint8_t BAR_ITEMS = 5;
    static constexpr uint8_t TILE_ITEMS = 6;
    static constexpr uint8_t FIXED_TILES = 2;

    Row row() const { return row_; }
    /** \brief Focused item of the focused row. */
    uint8_t index() const { return row_ == Row::BAR ? bar_ : tile_; }
    /** \brief Favorite slot of the focused tile, -1 for a status icon or a fixed tile. */
    int favoriteSlot() const {
        return row_ == Row::TILES && tile_ >= FIXED_TILES ? tile_ - FIXED_TILES : -1;
    }

    /**
     * \brief Moves the focus: 4/6 within the row (stopping at its ends), 2/8
     *        to the status bar or the tile row, which keep their own focus.
     * \return Whether \p key is a navigation key; the focus may stay where it is.
     */
    bool key(char key) {
        uint8_t& i = row_ == Row::BAR ? bar_ : tile_;
        const uint8_t last = (row_ == Row::BAR ? BAR_ITEMS : TILE_ITEMS) - 1;
        switch (key) {
            case KEY_LEFT:  if (i > 0) --i; return true;
            case KEY_RIGHT: if (i < last) ++i; return true;
            case KEY_UP:    row_ = Row::BAR; return true;
            case KEY_DOWN:  row_ = Row::TILES; return true;
            default:        return false;
        }
    }

private:
    Row row_ = Row::TILES;
    uint8_t bar_ = 0;
    uint8_t tile_ = 0;
};

} // namespace cdc::ui
