#pragma once

/**
 * \file
 * \brief Focus of the unlocked screen, free of platform code: one item of the
 *        status bar, the main menu button or one item of the tile row.
 */

#include "cdc_views/KeyCodes.h"

#include <cstdint>

namespace cdc::ui {

class UnlockedNav {
public:
    enum class Row : uint8_t { BAR, MENU, TILES };

    /// Selectable status icons (StatusSlot order) and tiles (light, alarm, favorites).
    static constexpr uint8_t BAR_ITEMS = 5;
    static constexpr uint8_t TILE_ITEMS = 6;
    static constexpr uint8_t FIXED_TILES = 2;

    Row row() const { return row_; }
    /** \brief Focused item of the focused row; the menu row has one. */
    uint8_t index() const { return row_ == Row::BAR ? bar_ : row_ == Row::TILES ? tile_ : 0; }
    /** \brief Puts the focus on the main menu button. */
    void home() { row_ = Row::MENU; }
    /** \brief Favorite slot of the focused tile, -1 for a status icon or a fixed tile. */
    int favoriteSlot() const {
        return row_ == Row::TILES && tile_ >= FIXED_TILES ? tile_ - FIXED_TILES : -1;
    }

    /**
     * \brief Moves the focus: 4/6 within the row (stopping at its ends), 2/8
     *        one row up or down; the status bar and the tile row keep their
     *        own focus.
     * \return Whether \p key is a navigation key; the focus may stay where it is.
     */
    bool key(char key) {
        switch (key) {
            case KEY_LEFT:  move(-1); return true;
            case KEY_RIGHT: move(1); return true;
            case KEY_UP:    row_ = row_ == Row::TILES ? Row::MENU : Row::BAR; return true;
            case KEY_DOWN:  row_ = row_ == Row::BAR ? Row::MENU : Row::TILES; return true;
            default:        return false;
        }
    }

private:
    void move(int step) {
        if (row_ == Row::MENU) return;
        uint8_t& i = row_ == Row::BAR ? bar_ : tile_;
        const int last = (row_ == Row::BAR ? BAR_ITEMS : TILE_ITEMS) - 1;
        const int next = i + step;
        if (next >= 0 && next <= last) i = static_cast<uint8_t>(next);
    }

    Row row_ = Row::MENU;
    uint8_t bar_ = 0;
    uint8_t tile_ = 0;
};

} // namespace cdc::ui
