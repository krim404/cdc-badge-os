/**
 * \file
 * \brief Keyboard layout settings: stored choice, map loading, the map in use
 *        and the list of maps the badge has.
 */

#include "cdc_ui/LayoutSetting.h"
#include "BuiltinLanguages.h"
#include "cdc_core/Raii.h"
#include "cdc_core/StringUtils.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/LanguageCode.h"
#include "cdc_log.h"

#include "nvs.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace cdc::ui {

namespace {

constexpr const char* TAG = "KBD_LAYOUT";
constexpr const char* HOST_NVS_NAMESPACE = "kbd_layout";
constexpr const char* EXTERNAL_NVS_NAMESPACE = "mod_blekbd";
constexpr const char* NVS_KEY_CHOICE = "choice";
/// Bytes of a formatted label.
constexpr size_t LABEL_BYTES = 64;

/// Every setting, in the order of construction.
std::vector<LayoutSetting*>& settings() {
    static std::vector<LayoutSetting*> all;
    return all;
}

/// The maps available() lists, guarded by s_listMutex.
std::mutex s_listMutex;
std::vector<LayoutSetting::MapInfo> s_list;

keyboard::SharedKeyMap s_externalMap;
LayoutSetting s_host(HOST_NVS_NAMESPACE, keyboard::hostKeyMap());
LayoutSetting s_external(EXTERNAL_NVS_NAMESPACE, s_externalMap);

}  // namespace

LayoutSetting::LayoutSetting(const char* nvsNamespace, keyboard::SharedKeyMap& target)
    : nvsNamespace_(nvsNamespace), target_(target) {
    settings().push_back(this);
}

LayoutSetting& LayoutSetting::host() {
    return s_host;
}

LayoutSetting& LayoutSetting::external() {
    return s_external;
}

void LayoutSetting::applyAll() {
    rescan();
    LoadedMaps loaded;
    for (LayoutSetting* setting : settings()) setting->apply(loaded);
}

std::string LayoutSetting::mapPath(const std::string& code) {
    return I18n::overlayPath(MAP_FILE_PREFIX, code);
}

bool LayoutSetting::isBuiltin(const std::string& code) {
    const BuiltinLanguage* builtin = findBuiltinLanguage(code);
    return builtin && builtin->keyboardJson;
}

std::shared_ptr<const keyboard::KeyMap> LayoutSetting::loadMap(const std::string& code) {
    if (!isValidLanguageCode(code.c_str())) return nullptr;
    auto map = std::make_shared<keyboard::KeyMap>();
    std::string text;
    if (core::readFile(mapPath(code).c_str(), keyboard::kMaxKeyMapBytes, text) &&
        keyboard::parseKeyMap(text.data(), text.size(), code.c_str(), *map)) {
        return map;
    }
    const BuiltinLanguage* builtin = findBuiltinLanguage(code);
    if (builtin && builtin->keyboardJson &&
        keyboard::parseKeyMap(builtin->keyboardJson, std::strlen(builtin->keyboardJson), code.c_str(), *map)) {
        return map;
    }
    return nullptr;
}

std::shared_ptr<const keyboard::KeyMap> LayoutSetting::mapFor(LoadedMaps& loaded, const std::string& code) {
    const auto it = std::find_if(loaded.begin(), loaded.end(), [&](const auto& m) { return m->code == code; });
    if (it != loaded.end()) return *it;
    auto map = loadMap(code);
    if (map) loaded.push_back(map);
    return map;
}

void LayoutSetting::loadChoice() {
    if (loaded_) return;
    loaded_ = true;
    core::NvsScope nvs(nvsNamespace_, NVS_READONLY);
    char stored[kMaxLanguageCodeLen + 1] = {};
    size_t len = sizeof(stored);
    if (!nvs || nvs_get_str(nvs, NVS_KEY_CHOICE, stored, &len) != ESP_OK) return;
    const std::string value = stored;
    if (value == AUTO || value == US || isValidLanguageCode(stored)) choice_ = value;
}

std::string LayoutSetting::choice() {
    std::lock_guard<std::mutex> lock(mutex_);
    loadChoice();
    return choice_;
}

LayoutSetting::State LayoutSetting::state() {
    std::lock_guard<std::mutex> lock(mutex_);
    loadChoice();
    return {choice_, effective_, missing_};
}

void LayoutSetting::apply(LoadedMaps& loaded) {
    const std::string chosen = choice();
    const bool automatic = chosen == AUTO;
    const std::string code = automatic ? I18n::instance().getLanguageCode() : chosen;
    std::shared_ptr<const keyboard::KeyMap> map = code != US ? mapFor(loaded, code) : nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        effective_ = map ? code : US;
        missing_ = !automatic && chosen != US && !map;
    }
    target_.set(map);
    LOG_I(TAG, "%s layout %s (%s)", nvsNamespace_, map ? code.c_str() : US, chosen.c_str());
}

bool LayoutSetting::select(const char* requested) {
    const std::string wanted = core::toLowerAscii(requested ? requested : "");
    LoadedMaps loaded;
    if (wanted != AUTO && wanted != US && !mapFor(loaded, wanted)) return false;
    for (const LayoutSetting* setting : settings()) {
        if (auto map = setting->map(); map && map->code != wanted) loaded.push_back(std::move(map));
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        loadChoice();
        if (wanted != choice_) {
            core::NvsScope nvs(nvsNamespace_, NVS_READWRITE);
            esp_err_t err = nvs.status();
            if (err == ESP_OK) err = nvs_set_str(nvs, NVS_KEY_CHOICE, wanted.c_str());
            if (err == ESP_OK) err = nvs.commit();
            if (err != ESP_OK) {
                LOG_W(TAG, "%s layout not stored: %s", nvsNamespace_, esp_err_to_name(err));
                return false;
            }
            choice_ = wanted;
        }
    }
    apply(loaded);
    return true;
}

std::string LayoutSetting::automaticLabel(const std::string& code) {
    char buf[LABEL_BYTES];
    std::snprintf(buf, sizeof(buf), tr("core.kbd_layout_auto"), core::toUpperAscii(code).c_str());
    return buf;
}

std::string LayoutSetting::label() {
    const State now = state();
    if (now.choice == AUTO) return automaticLabel(now.effective);
    if (!now.missing) return core::toUpperAscii(now.choice);
    char buf[LABEL_BYTES];
    std::snprintf(buf, sizeof(buf), tr("core.kbd_layout_missing"), core::toUpperAscii(now.choice).c_str());
    return buf;
}

void LayoutSetting::rescan() {
    std::vector<MapInfo> maps;
    auto add = [&maps](const std::string& code) {
        const bool listed = std::any_of(maps.begin(), maps.end(), [&](const MapInfo& m) { return m.code == code; });
        if (listed) return;
        if (const auto map = loadMap(code)) maps.push_back({code, map->name});
    };
    for (const std::string& code : I18n::overlayCodes(MAP_FILE_PREFIX)) add(code);
    for (const auto& builtin : BUILTIN_LANGUAGES) {
        if (builtin.keyboardJson) add(builtin.code);
    }
    std::sort(maps.begin(), maps.end(), [](const MapInfo& a, const MapInfo& b) { return a.code < b.code; });
    std::lock_guard<std::mutex> lock(s_listMutex);
    s_list = std::move(maps);
}

std::vector<LayoutSetting::MapInfo> LayoutSetting::available() {
    std::lock_guard<std::mutex> lock(s_listMutex);
    return s_list;
}

std::string typedMessage() {
    char buf[LABEL_BYTES];
    const std::string layout = core::toUpperAscii(LayoutSetting::host().state().effective);
    std::snprintf(buf, sizeof(buf), tr("core.typed_layout"), layout.c_str());
    return buf;
}

}  // namespace cdc::ui
