/**
 * \file
 * \brief The favorite slots in the "system" section of the settings backup.
 */

#include "cdc_os_ui/FavoritesJson.h"

#include "cJSON.h"

namespace cdc::ui {

namespace {

constexpr const char* KEY_ID = "id";
constexpr const char* KEY_ICON = "icon";

} // namespace

bool favoritesToJson(const FavoriteSlots& slots, cJSON* array) {
    if (!array) return false;
    for (uint8_t i = 0; i < FavoriteSlots::COUNT; ++i) {
        cJSON* slot = cJSON_CreateObject();
        if (!slot || !cJSON_AddItemToArray(array, slot)) {
            cJSON_Delete(slot);
            return false;
        }
        if (slots.isEmpty(i)) continue;
        const Favorite& fav = *slots.at(i);
        if (!cJSON_AddStringToObject(slot, KEY_ID, fav.id)) return false;
        char icon[ICON_NAME_LEN];
        if (iconName(fav.icon, icon, sizeof(icon)) && !cJSON_AddStringToObject(slot, KEY_ICON, icon)) {
            return false;
        }
    }
    return true;
}

bool favoritesFromJson(const cJSON* array, FavoriteSlots& out) {
    if (!cJSON_IsArray(array) || cJSON_GetArraySize(array) != FavoriteSlots::COUNT) return false;
    FavoriteSlots next;
    uint8_t i = 0;
    for (const cJSON* slot = array->child; slot; slot = slot->next, ++i) {
        if (!cJSON_IsObject(slot)) return false;
        const cJSON* id = cJSON_GetObjectItemCaseSensitive(slot, KEY_ID);
        const cJSON* icon = cJSON_GetObjectItemCaseSensitive(slot, KEY_ICON);
        if (!id) {
            if (icon) return false;
            continue;
        }
        if (!cJSON_IsString(id) || (icon && !cJSON_IsString(icon))) return false;
        IconId iconId = IconId::NONE;
        if (icon) {
            iconId = iconByName(icon->valuestring);
            if (iconId == IconId::NONE) return false;
        }
        if (!next.assign(i, id->valuestring, iconId)) return false;
    }
    out = next;
    return true;
}

} // namespace cdc::ui
