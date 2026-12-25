/**
 * \file
 * \brief Export/import of OS-level NVS settings for the backup container.
 *
 * These settings have no owning IModule, so the central BackupManager cannot
 * reach them through the module loop. This helper serializes them into the
 * top-level "system" section and restores them best-effort. Every value is
 * read/written exclusively through the owning service's public API, so the NVS
 * namespaces and keys are never re-encoded here.
 */

#include "cdc_os_ui/SystemSettingsBackup.h"
#include "cdc_os_ui/FavoritesJson.h"
#include "cdc_os_ui/FavoritesStore.h"
#include "cdc_os_ui/WifiHandlers.h"
#include "cdc_os_ui/SettingsHandlers.h"
#include "cdc_os_ui/views/LockScreenView.h"

#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/UsbKeepUnlocked.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_hal/ISleepController.h"
#include "cdc_hal/IRtc.h"
#include "cdc_hal/IWifiController.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/LayoutSetting.h"
#include "cdc_ui/ListNav.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_log.h"

#include "cJSON.h"

#include <cstring>
#include <cstdio>

namespace cdc::os_ui {

namespace {

constexpr const char* TAG = "SysBackup";

/// Bumped only on an incompatible layout change of the "system" section.
constexpr int kSchemaVer = 1;

/// Adds a string field only when the source value is non-empty.
void addStr(cJSON* obj, const char* key, const char* value) {
    if (value && value[0] != '\0') {
        cJSON_AddStringToObject(obj, key, value);
    }
}

/// Reads a JSON string field, returning nullptr when absent/empty/malformed.
const char* getStr(const cJSON* obj, const char* key) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring && item->valuestring[0] != '\0') {
        return item->valuestring;
    }
    return nullptr;
}

/// Backup keys of the keyboard layout choices.
constexpr const char* KEY_HOST_LAYOUT = "kbd_layout";
constexpr const char* KEY_EXTERNAL_LAYOUT = "kbd_layout_external";

/// Restores the layout choice \p key of \p in into \p setting, counted in \p r.
void importLayout(const cJSON* in, const char* key, cdc::ui::LayoutSetting& setting,
                  cdc::core::IModule::BackupResult& r) {
    if (const char* choice = getStr(in, key)) {
        if (setting.select(choice)) r.imported++; else r.failed++;
    }
}

/// Reads a JSON number into \p out, returning false when absent/malformed.
bool getNum(const cJSON* obj, const char* key, double* out) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(item)) {
        *out = item->valuedouble;
        return true;
    }
    return false;
}

/// Reads a JSON boolean into \p out, returning false when absent/malformed.
bool getBool(const cJSON* obj, const char* key, bool* out) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsBool(item)) {
        *out = cJSON_IsTrue(item);
        return true;
    }
    return false;
}

} // namespace

bool SystemSettingsBackup::exportSystemSettings(cJSON* out) {
    if (!out) return false;

    cJSON_AddNumberToObject(out, "schema_ver", kSchemaVer);

    // Language (I18n owns NVS "i18n"/"langc").
    addStr(out, "language", cdc::ui::I18n::instance().getLanguageCode().c_str());

    // Backlight (IDisplay owns NVS "display"/"backlight").
    if (auto* display = hal::getDisplayInstance()) {
        cJSON_AddNumberToObject(out, "backlight", display->getBacklight());
    }

    // List navigation (ListNav owns NVS "a11y"/"list_nav").
    cJSON_AddStringToObject(out, "list_nav", cdc::ui::listNavName(cdc::ui::listNav()));

    // Keyboard layout choices (LayoutSetting owns NVS "kbd_layout"/"choice"
    // and "mod_blekbd"/"choice").
    cJSON_AddStringToObject(out, KEY_HOST_LAYOUT, cdc::ui::LayoutSetting::host().choice().c_str());
    cJSON_AddStringToObject(out, KEY_EXTERNAL_LAYOUT, cdc::ui::LayoutSetting::external().choice().c_str());

    // Light-sleep interval in seconds (ISleepController owns NVS "sleep"/"interval").
    if (auto* sleep = hal::getSleepControllerInstance()) {
        cJSON_AddNumberToObject(out, "sleep_interval", sleep->getLightSleepInterval());
    }

    // Timezone offset in hours and daylight saving switch (IRtc owns NVS
    // "rtc"/"tz_offset" and "rtc"/"dst").
    if (auto* rtc = hal::getRtcInstance()) {
        cJSON_AddNumberToObject(out, "tz_offset", rtc->getTimezoneOffset());
        cJSON_AddBoolToObject(out, "dst", rtc->isDaylightSaving());
    }

    // USB keep-unlocked time limit in minutes (SettingsHandlers owns NVS
    // "usb_unlock"/"limit_min").
    cJSON_AddNumberToObject(out, "usb_unlock_limit", cdc::ui::settings::usbUnlockLimitMin());

    // Badge display text (SettingsHandlers owns NVS "display"/name|info|info2).
    char buf[cdc::ui::LockScreenView::MAX_TEXT_LEN];
    if (cdc::ui::settings::loadDisplayField("name", buf, sizeof(buf)))  addStr(out, "badge_name", buf);
    if (cdc::ui::settings::loadDisplayField("info", buf, sizeof(buf)))  addStr(out, "badge_info", buf);
    if (cdc::ui::settings::loadDisplayField("info2", buf, sizeof(buf))) addStr(out, "badge_info2", buf);

    // WiFi configuration (WifiHandlers owns NVS "wifi"/*). The container is
    // passphrase-encrypted, so the credentials may be included.
    auto& wifi = cdc::ui::WifiHandlers::instance();
    const cdc::ui::WifiConfig& cfg = wifi.config();
    if (cfg.valid) {
        cJSON* w = cJSON_AddObjectToObject(out, "wifi");
        if (w) {
            addStr(w, "ssid", cfg.ssid);
            addStr(w, "pass", cfg.password);
            cJSON_AddNumberToObject(w, "sec", cfg.security);
            cJSON_AddBoolToObject(w, "dhcp", cfg.useDhcp);
            if (!cfg.useDhcp) {
                cJSON_AddNumberToObject(w, "ip", cfg.staticIp);
                cJSON_AddNumberToObject(w, "gw", cfg.gateway);
                cJSON_AddNumberToObject(w, "nm", cfg.netmask);
            }
        }
    }
    cJSON_AddNumberToObject(out, "wifi_timeout", wifi.getConnectTimeoutMs());
    cJSON_AddBoolToObject(out, "wifi_enabled", wifi.isUserEnabled());

    // Per-module enable state (ModuleRegistry owns NVS "modules"/"disabled").
    cJSON* mods = cJSON_AddObjectToObject(out, "modules_enabled");
    if (mods) {
        auto& reg = cdc::core::ModuleRegistry::instance();
        uint8_t count = reg.getModuleCount();
        for (uint8_t i = 0; i < count; i++) {
            cdc::core::IModule* m = reg.getModuleAt(i);
            if (m && m->getName()) {
                cJSON_AddBoolToObject(mods, m->getName(), reg.isModuleEnabled(i));
            }
        }
    }

    // Favorite slots of the unlocked screen (FavoritesStore owns NVS
    // "ui_favorites"/"slots").
    cJSON* favs = cJSON_AddArrayToObject(out, "favorites");
    if (favs && !cdc::ui::favoritesToJson(cdc::ui::FavoritesStore::instance().slots(), favs)) {
        cJSON_DeleteItemFromObjectCaseSensitive(out, "favorites");
    }

    return true;
}

cdc::core::IModule::BackupResult SystemSettingsBackup::importSystemSettings(const cJSON* in) {
    cdc::core::IModule::BackupResult r;
    if (!in) return r;

    double sv = 0;
    if (!getNum(in, "schema_ver", &sv) || static_cast<int>(sv) != kSchemaVer) {
        LOG_W(TAG, "system schema_ver missing or not %d, skipping section", kSchemaVer);
        return r;
    }

    // Language (applies live; persists via I18n).
    if (const char* lang = getStr(in, "language")) {
        // The translation table changes only under the stack mutex.
        cdc::ui::ViewStack::Guard guard(cdc::ui::ViewStack::Guard::WAIT_FOREVER);
        if (cdc::ui::I18n::instance().setLanguageCode(lang)) r.imported++; else r.failed++;
    }

    // List navigation (applies live; persists via ListNav).
    if (const char* nav = getStr(in, "list_nav")) {
        cdc::ui::ListNav mode;
        if (cdc::ui::parseListNav(nav, &mode) && cdc::ui::setListNav(mode)) {
            r.imported++;
        } else {
            r.failed++;
        }
    }

    // Keyboard layout choices (apply live; persist via LayoutSetting). A
    // choice of a map the badge lacks counts as failed.
    importLayout(in, KEY_HOST_LAYOUT, cdc::ui::LayoutSetting::host(), r);
    importLayout(in, KEY_EXTERNAL_LAYOUT, cdc::ui::LayoutSetting::external(), r);

    // Backlight (applies live; persists to NVS).
    double num = 0;
    if (getNum(in, "backlight", &num)) {
        if (auto* display = hal::getDisplayInstance()) {
            display->setBacklight(static_cast<uint16_t>(num));
            display->saveBacklight();
            r.imported++;
        } else {
            r.failed++;
        }
    }

    // Light-sleep interval.
    if (getNum(in, "sleep_interval", &num)) {
        auto* sleep = hal::getSleepControllerInstance();
        const bool inRange = num >= 0 && num <= hal::ISleepController::LIGHT_SLEEP_INTERVAL_MAX_S;
        if (sleep && inRange && sleep->setLightSleepInterval(static_cast<uint32_t>(num))) {
            r.imported++;
        } else {
            r.failed++;
        }
    }

    // Timezone offset.
    if (getNum(in, "tz_offset", &num)) {
        if (auto* rtc = hal::getRtcInstance()) {
            rtc->setTimezoneOffset(static_cast<int8_t>(num));
            r.imported++;
        } else {
            r.failed++;
        }
    }
    bool dst = false;
    if (getBool(in, "dst", &dst)) {
        if (auto* rtc = hal::getRtcInstance()) {
            rtc->setDaylightSaving(dst);
            r.imported++;
        } else {
            r.failed++;
        }
    }

    // USB keep-unlocked time limit (applies from the next start of the mode).
    if (getNum(in, "usb_unlock_limit", &num)) {
        const bool inRange = num >= 0 && num <= cdc::core::UsbKeepUnlocked::LIMIT_MAX_MIN;
        if (inRange && cdc::ui::settings::saveUsbUnlockLimit(static_cast<uint16_t>(num))) {
            r.imported++;
        } else {
            r.failed++;
        }
    }

    // Badge display text (persisted; reflected on the lock screen at next boot).
    static constexpr struct { const char* json; const char* nvs; } kBadgeText[] = {
        {"badge_name", "name"}, {"badge_info", "info"}, {"badge_info2", "info2"}};
    for (const auto& field : kBadgeText) {
        if (const char* v = getStr(in, field.json)) {
            if (cdc::ui::settings::saveDisplayField(field.nvs, v)) r.imported++; else r.failed++;
        }
    }

    // WiFi configuration. Drive the wizard + saveConfig path so SSID, password,
    // security and static-IP fields are all persisted; the connect intent is
    // stored only, never applied via a blocking connect here.
    auto& wifi = cdc::ui::WifiHandlers::instance();
    const cJSON* w = cJSON_GetObjectItemCaseSensitive(in, "wifi");
    if (cJSON_IsObject(w)) {
        const char* ssid = getStr(w, "ssid");
        if (ssid) {
            cdc::ui::WifiWizard& wz = wifi.wizard();
            wz.reset();
            std::strncpy(wz.ssid, ssid, sizeof(wz.ssid) - 1);
            if (const char* pass = getStr(w, "pass")) {
                std::strncpy(wz.password, pass, sizeof(wz.password) - 1);
            }
            double secNum = static_cast<uint8_t>(hal::WifiSecurity::WPA2_PSK);
            getNum(w, "sec", &secNum);
            wz.security = static_cast<hal::WifiSecurity>(static_cast<uint8_t>(secNum));

            bool dhcp = true;
            getBool(w, "dhcp", &dhcp);
            wz.useDhcp = dhcp;
            if (!dhcp) {
                // saveConfig() re-parses dotted-quad strings; reconstruct them
                // from the packed values produced at export.
                auto packToStr = [](const cJSON* obj, const char* key, char* dst, size_t dstSize) {
                    double v = 0;
                    getNum(obj, key, &v);
                    uint32_t ip = static_cast<uint32_t>(v);
                    std::snprintf(dst, dstSize, "%u.%u.%u.%u",
                                  static_cast<unsigned>((ip >> 24) & 0xFF),
                                  static_cast<unsigned>((ip >> 16) & 0xFF),
                                  static_cast<unsigned>((ip >> 8) & 0xFF),
                                  static_cast<unsigned>(ip & 0xFF));
                };
                packToStr(w, "ip", wz.staticIp, sizeof(wz.staticIp));
                packToStr(w, "gw", wz.gateway, sizeof(wz.gateway));
                packToStr(w, "nm", wz.netmask, sizeof(wz.netmask));
            }
            wifi.saveConfig();
            r.imported++;
        } else {
            r.failed++;
        }
    }

    if (getNum(in, "wifi_timeout", &num)) {
        if (wifi.setConnectTimeoutMs(static_cast<uint32_t>(num))) r.imported++; else r.failed++;
    }

    bool wifiEnabled = false;
    if (getBool(in, "wifi_enabled", &wifiEnabled)) {
        wifi.persistUserIntent(wifiEnabled);
        r.imported++;
    }

    // Per-module enable state.
    const cJSON* mods = cJSON_GetObjectItemCaseSensitive(in, "modules_enabled");
    if (cJSON_IsObject(mods)) {
        auto& reg = cdc::core::ModuleRegistry::instance();
        uint8_t count = reg.getModuleCount();
        for (const cJSON* item = mods->child; item; item = item->next) {
            if (!item->string || !cJSON_IsBool(item)) {
                r.failed++;
                continue;
            }
            bool found = false;
            for (uint8_t i = 0; i < count; i++) {
                cdc::core::IModule* m = reg.getModuleAt(i);
                if (m && m->getName() && std::strcmp(m->getName(), item->string) == 0) {
                    reg.setModuleEnabled(i, cJSON_IsTrue(item));
                    r.imported++;
                    found = true;
                    break;
                }
            }
            if (!found) r.failed++;
        }
    }

    // Favorite slots: all four or none.
    if (const cJSON* favs = cJSON_GetObjectItemCaseSensitive(in, "favorites")) {
        auto& store = cdc::ui::FavoritesStore::instance();
        if (cdc::ui::favoritesFromJson(favs, store.edit()) && store.save()) r.imported++; else r.failed++;
    }

    LOG_I(TAG, "System settings import: %u applied, %u skipped", r.imported, r.failed);
    return r;
}

} // namespace cdc::os_ui
