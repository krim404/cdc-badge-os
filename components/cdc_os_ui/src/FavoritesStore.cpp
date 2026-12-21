/**
 * \file
 * \brief The favorite slots of the badge, kept in NVS.
 */

#include "cdc_os_ui/FavoritesStore.h"
#include "cdc_core/Raii.h"
#include "cdc_log.h"

#include "nvs.h"

#include <cstring>

namespace cdc::ui {

namespace {

const char* TAG = "Favorites";
constexpr const char* NVS_NAMESPACE = "ui_favorites";
constexpr const char* NVS_KEY_SLOTS = "slots";

} // namespace

FavoritesStore& FavoritesStore::instance() {
    static FavoritesStore s_instance;
    return s_instance;
}

void FavoritesStore::load() {
    core::NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    if (!nvs) return;  // nothing stored yet
    uint8_t record[FavoriteSlots::RECORD_BYTES];
    size_t len = sizeof(record);
    const esp_err_t err = nvs_get_blob(nvs, NVS_KEY_SLOTS, record, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) return;
    if (err != ESP_OK || !slots_.load(record, len)) {
        LOG_E(TAG, "Favorites not readable: %s", esp_err_to_name(err));
    }
}

bool FavoritesStore::save() {
    ++generation_;
    core::NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    esp_err_t err = nvs.status();
    if (err == ESP_OK) err = nvs_set_blob(nvs, NVS_KEY_SLOTS, slots_.record(), FavoriteSlots::RECORD_BYTES);
    if (err == ESP_OK) err = nvs.commit();
    if (err != ESP_OK) LOG_E(TAG, "Favorites not stored: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

bool favoriteIconBitmap(const Favorite& fav, const ResolvedAction& action, uint8_t* out) {
    if (fav.icon != IconId::NONE) return iconToBitmap(fav.icon, out);
    if (action.hasBitmap) {
        std::memcpy(out, action.bitmap, ICON_BYTES);
        return true;
    }
    return iconToBitmap(action.icon, out);
}

} // namespace cdc::ui
