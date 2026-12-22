/**
 * \file ListNav.h
 * \brief The list navigation setting (`list_nav`): lists scroll with 2 and 8,
 *        or pick their entries by number.
 */

#pragma once

#include <cstdint>

namespace cdc::ui {

/// How ListView and ContextMenuView are operated.
enum class ListNav : uint8_t {
    SCROLL = 0,   ///< 2 / 8 move the selection, 3 opens the context menu.
    NUMBERS = 1,  ///< Digits pick an entry by its number, 0 pages, long 3 opens the context menu.
};

/** \brief The list navigation in effect. */
ListNav listNav();

/** \brief Whether lists pick their entries by number. */
inline bool listNumbers() { return listNav() == ListNav::NUMBERS; }

/** \brief Loads the stored list navigation; SCROLL while none is stored. */
void loadListNav();

/**
 * \brief Stores the list navigation and applies it at once to the open
 *        lists (ViewStack::listNavChanged()). NVS is written only on a change.
 * \return false if it could not be stored; the navigation then stays as it was.
 */
bool setListNav(ListNav mode);

/** \brief Name of \p mode as the shell and the settings backup spell it: "scroll" or "numbers". */
const char* listNavName(ListNav mode);

/**
 * \brief Reads a name of listNavName(), case-insensitive.
 * \return false if \p name names no list navigation; \p mode then stays.
 */
bool parseListNav(const char* name, ListNav* mode);

}  // namespace cdc::ui
