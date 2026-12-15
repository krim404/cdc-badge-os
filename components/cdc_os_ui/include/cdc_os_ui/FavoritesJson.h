#pragma once

/**
 * \file
 * \brief The favorite slots in the "system" section of the settings backup.
 */

#include "cdc_os_ui/FavoriteSlots.h"

struct cJSON;

namespace cdc::ui {

/**
 * \brief Writes the slots as FavoriteSlots::COUNT objects into \p array: an
 *        empty slot as {}, a filled one as {"id": "<action id>"} with
 *        "icon": "<icon name>" when an icon was chosen for it.
 * \return false if \p array is nullptr or an object could not be added.
 */
bool favoritesToJson(const FavoriteSlots& slots, cJSON* array);

/**
 * \brief Reads slots written by favoritesToJson().
 * \return false, leaving \p out unchanged, unless \p array holds exactly
 *         FavoriteSlots::COUNT objects with valid ids and icon names.
 */
bool favoritesFromJson(const cJSON* array, FavoriteSlots& out);

} // namespace cdc::ui
