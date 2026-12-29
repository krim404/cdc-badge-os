#include "plugin_manager/PluginManifest.h"
#include "cdc_core/JsonScan.h"
#include "cdc_log.h"

#include "cJSON.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cdc::plugin_manager {

static const char* TAG = "PLG_MAN";

/// Most entries of one language in a plugin translation file.
static constexpr int kMaxLangEntries = 2048;

// Every reader below sets `ok` to false when a present key has the wrong type
// or value, so a manifest is either read completely or rejected.

static std::string str_or(const cJSON* node, const char* key, bool& ok, const char* dflt = "")
{
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(node, key);
    if (!item) return dflt;
    if (!cJSON_IsString(item) || !item->valuestring) {
        ok = false;
        return dflt;
    }
    return item->valuestring;
}

// True if `n` is an integral JSON number in [lo, hi].
static bool int_in_range(const cJSON* n, double lo, double hi)
{
    return cJSON_IsNumber(n) && n->valuedouble >= lo && n->valuedouble <= hi &&
           n->valuedouble == static_cast<double>(static_cast<int64_t>(n->valuedouble));
}

// True if no object in the tree names the same key twice.
static bool keys_unique(const cJSON* node)
{
    for (const cJSON* a = node->child; a != nullptr; a = a->next) {
        if (cJSON_IsObject(node)) {
            for (const cJSON* b = a->next; b != nullptr; b = b->next) {
                if (std::strcmp(a->string, b->string) == 0) return false;
            }
        }
        if (!keys_unique(a)) return false;
    }
    return true;
}

static void parse_localized(const cJSON* root, std::map<std::string, LocalizedString>& out, bool& ok)
{
    if (!root) return;
    if (!cJSON_IsObject(root)) { ok = false; return; }
    for (cJSON* it = root->child; it != nullptr; it = it->next) {
        if (!cJSON_IsObject(it)) { ok = false; return; }
        LocalizedString ls;
        for (cJSON* lang_it = it->child; lang_it != nullptr; lang_it = lang_it->next) {
            if (!cJSON_IsString(lang_it) || !lang_it->valuestring) { ok = false; return; }
            ls.by_lang[lang_it->string] = lang_it->valuestring;
        }
        out[it->string] = std::move(ls);
    }
}

// Reads `uart_trigger`, an object with `rx`, `baud` and `heads`, all required.
static void parse_uart_trigger(const cJSON* node, std::optional<UartTriggerSpec>& out, bool& ok)
{
    if (!node) return;
    const cJSON* rx    = cJSON_GetObjectItemCaseSensitive(node, "rx");
    const cJSON* baud  = cJSON_GetObjectItemCaseSensitive(node, "baud");
    const cJSON* heads = cJSON_GetObjectItemCaseSensitive(node, "heads");
    const int count = cJSON_IsArray(heads) ? cJSON_GetArraySize(heads) : 0;
    if (!cJSON_IsObject(node) || !int_in_range(rx, 0, UINT8_MAX) ||
        !int_in_range(baud, UartTriggerSpec::BAUD_MIN, UartTriggerSpec::BAUD_MAX) ||
        count < 1 || count > static_cast<int>(UartTriggerSpec::HEADS_MAX)) {
        ok = false;
        return;
    }
    UartTriggerSpec spec;
    spec.rx_pin = static_cast<uint8_t>(rx->valuedouble);
    spec.baud   = static_cast<uint32_t>(baud->valuedouble);
    for (const cJSON* it = heads->child; it != nullptr; it = it->next) {
        if (!int_in_range(it, 0, UINT8_MAX)) { ok = false; return; }
        spec.heads.push_back(static_cast<uint8_t>(it->valuedouble));
    }
    out = std::move(spec);
}

// Reads `gpio_trigger`, an object with `pin`, `edge`, `pull` and an optional `debounce_ms`.
static void parse_gpio_trigger(const cJSON* node, std::optional<GpioTriggerSpec>& out, bool& ok)
{
    if (!node) return;
    const cJSON* pin      = cJSON_GetObjectItemCaseSensitive(node, "pin");
    const cJSON* debounce = cJSON_GetObjectItemCaseSensitive(node, "debounce_ms");
    const std::string edge = str_or(node, "edge", ok);
    const std::string pull = str_or(node, "pull", ok);
    if (!cJSON_IsObject(node) || !int_in_range(pin, 0, UINT8_MAX) || (edge != "rising" && edge != "falling") ||
        (pull != "up" && pull != "down" && pull != "none") ||
        (debounce && !int_in_range(debounce, 0, GpioTriggerSpec::DEBOUNCE_MAX_MS))) {
        ok = false;
        return;
    }
    GpioTriggerSpec spec;
    spec.pin    = static_cast<uint8_t>(pin->valuedouble);
    spec.rising = edge == "rising";
    spec.pull   = pull == "up" ? GpioTriggerSpec::Pull::Up
                : pull == "down" ? GpioTriggerSpec::Pull::Down : GpioTriggerSpec::Pull::None;
    if (debounce) spec.debounce_ms = static_cast<uint16_t>(debounce->valuedouble);
    out = spec;
}

static void parse_capabilities(const cJSON* root, PluginCapabilities& cap, bool& ok)
{
    if (!root) return;
    if (!cJSON_IsObject(root)) { ok = false; return; }

    auto get_bool = [&](const char* key) {
        const cJSON* n = cJSON_GetObjectItemCaseSensitive(root, key);
        if (n && !cJSON_IsBool(n)) ok = false;
        return cJSON_IsTrue(n);
    };

    cap.wifi             = get_bool("wifi");
    cap.ble              = get_bool("ble");
    cap.http             = get_bool("http");
    cap.socket           = get_bool("socket");
    cap.ui_exclusive     = get_bool("ui_exclusive");
    cap.display_lowlevel = get_bool("display_lowlevel");
    cap.sao              = get_bool("sao");
    cap.grove            = get_bool("grove");
    cap.pixel_strip      = get_bool("pixel_strip");
    cap.uart             = get_bool("uart");
    cap.spi              = get_bool("spi");
    cap.background       = get_bool("background");
    cap.usb_cdc          = get_bool("usb_cdc");
    cap.prevent_sleep    = get_bool("prevent_sleep");
    cap.autoload         = get_bool("autoload");
    cap.vfat             = get_bool("vfat");
    cap.vcard            = get_bool("vcard");
    cap.net_listen       = get_bool("net_listen");
    cap.alarm            = get_bool("alarm");
    cap.key_access       = get_bool("key_access");

    cap.nvs_namespace = str_or(root, "nvs_namespace", ok);
    parse_uart_trigger(cJSON_GetObjectItemCaseSensitive(root, "uart_trigger"), cap.uart_trigger, ok);
    parse_gpio_trigger(cJSON_GetObjectItemCaseSensitive(root, "gpio_trigger"), cap.gpio_trigger, ok);

    // Visits each element of array `key`; a non-array or a rejected element clears ok.
    auto for_each = [&](const char* key, auto&& take) {
        const cJSON* n = cJSON_GetObjectItemCaseSensitive(root, key);
        if (!n) return;
        if (!cJSON_IsArray(n)) { ok = false; return; }
        for (cJSON* it = n->child; it != nullptr; it = it->next) {
            if (!take(it)) { ok = false; return; }
        }
    };
    auto get_int_array_u8 = [&](const char* key, std::vector<uint8_t>& out) {
        for_each(key, [&out](const cJSON* it) {
            if (!int_in_range(it, 0, UINT8_MAX)) return false;
            out.push_back(static_cast<uint8_t>(it->valuedouble));
            return true;
        });
    };
    auto get_str_array = [&](const char* key, std::vector<std::string>& out) {
        for_each(key, [&out](const cJSON* it) {
            if (!cJSON_IsString(it) || !it->valuestring) return false;
            out.push_back(it->valuestring);
            return true;
        });
    };

    get_str_array    ("rmem",              cap.rmem);
    get_str_array    ("ecc",               cap.ecc);
    get_str_array    ("ble_service_uuids", cap.ble_service_uuids);
    get_str_array    ("message_types",     cap.message_types);
    get_str_array    ("provides",          cap.provides);
    get_int_array_u8 ("gpio_pins",         cap.gpio_pins);
    get_int_array_u8 ("pwm_pins",          cap.pwm_pins);
    get_int_array_u8 ("adc_pins",          cap.adc_pins);
    get_int_array_u8 ("i2c_bus",           cap.i2c_bus);
}

static void parse_prereqs(const cJSON* root, std::vector<PrerequisiteSpec>& out, bool& ok)
{
    if (!root) return;
    if (!cJSON_IsObject(root)) { ok = false; return; }
    for (cJSON* it = root->child; it != nullptr; it = it->next) {
        if (!cJSON_IsObject(it)) { ok = false; return; }
        PrerequisiteSpec spec;
        spec.name = it->string;
        spec.on_fail = "abort";
        for (cJSON* p = it->child; p != nullptr; p = p->next) {
            if (cJSON_IsString(p) && p->valuestring) {
                if (std::strcmp(p->string, "on_fail") == 0) {
                    spec.on_fail = p->valuestring;
                } else {
                    spec.params[p->string] = p->valuestring;
                }
            } else if (int_in_range(p, INT32_MIN, INT32_MAX)) {
                spec.params[p->string] = std::to_string(static_cast<int32_t>(p->valuedouble));
            } else if (cJSON_IsBool(p)) {
                spec.params[p->string] = cJSON_IsTrue(p) ? "true" : "false";
            } else {
                ok = false;
                return;
            }
        }
        out.push_back(std::move(spec));
    }
}

// Reads `icon` and `icon_bitmap`: at most one of them, a built-in name or
// cdc::ui::ICON_HEX_LEN hex digits.
static void parse_icon(const cJSON* root, PluginManifest& out, bool& ok)
{
    out.icon = cdc::ui::IconId::NONE;
    out.has_icon_bitmap = false;
    const std::string name = str_or(root, "icon", ok);
    if (!name.empty()) {
        out.icon = cdc::ui::iconByName(name.c_str());
        if (out.icon == cdc::ui::IconId::NONE) ok = false;
    }
    const std::string hex = str_or(root, "icon_bitmap", ok);
    if (hex.empty()) return;
    if (!name.empty()) ok = false;
    out.has_icon_bitmap = cdc::ui::parseIconBitmap(hex.data(), hex.size(), out.icon_bitmap.data());
    if (!out.has_icon_bitmap) ok = false;
}

bool PluginManifest::parse(const char* json, size_t len, PluginManifest& out)
{
    if (len > MAX_BYTES || !cdc::core::jsonDepthWithinLimit(json, len)) {
        LOG_E(TAG, "manifest too large or nested too deep");
        return false;
    }
    cJSON* root = cJSON_ParseWithLength(json, len);
    if (!root) {
        LOG_E(TAG, "JSON parse failed");
        return false;
    }

    if (!cJSON_IsObject(root) || !keys_unique(root)) {
        LOG_E(TAG, "manifest is not an object or repeats a key");
        cJSON_Delete(root);
        return false;
    }

    bool ok = true;
    out.id                  = str_or(root, "id", ok);
    out.version             = str_or(root, "version", ok);
    out.author              = str_or(root, "author", ok);
    out.host_api_level_min  = str_or(root, "host_api_level_min", ok);

    if (out.id.empty() || out.version.empty() || out.host_api_level_min.empty()) {
        LOG_E(TAG, "manifest missing required fields");
        cJSON_Delete(root);
        return false;
    }

    if (!parseHostApiLevel(out.host_api_level_min.c_str(), out.api_level)) {
        LOG_E(TAG, "invalid host_api_level_min '%s'", out.host_api_level_min.c_str());
        cJSON_Delete(root);
        return false;
    }

    if (const cJSON* lm = cJSON_GetObjectItemCaseSensitive(root, "linear_memory_kb")) {
        if (int_in_range(lm, 0, UINT32_MAX)) {
            out.linear_memory_kb = static_cast<uint32_t>(lm->valuedouble);
        } else {
            ok = false;
        }
    }

    if (const cJSON* i18n = cJSON_GetObjectItemCaseSensitive(root, "i18n")) {
        if (!cJSON_IsObject(i18n)) ok = false;
        out.default_language = str_or(i18n, "default_language", ok, "en");
        parse_localized(cJSON_GetObjectItemCaseSensitive(i18n, "meta"),    out.i18n_meta, ok);
        parse_localized(cJSON_GetObjectItemCaseSensitive(i18n, "strings"), out.i18n_strings, ok);
    }

    parse_icon(root, out, ok);
    parse_capabilities(cJSON_GetObjectItemCaseSensitive(root, "capabilities"), out.capabilities, ok);
    parse_prereqs    (cJSON_GetObjectItemCaseSensitive(root, "prerequisites"), out.prerequisites, ok);

    if (!ok) {
        LOG_E(TAG, "manifest field has the wrong type or value");
        cJSON_Delete(root);
        return false;
    }

    cJSON_Delete(root);
    return true;
}

std::string PluginManifest::displayName(const std::string& lang, const LangTable& overlay) const
{
    const std::string* name = localizedMeta("name", lang, overlay);
    return name ? *name : id;
}

const std::string* PluginManifest::localizedMeta(const std::string& field, const std::string& lang,
                                                 const LangTable& overlay) const
{
    const std::string* own = findLangEntry(overlay, ("meta." + field).c_str());
    return own ? own : metaText(field, lang);
}

const std::string* PluginManifest::metaText(const std::string& field, const std::string& lang) const
{
    const auto it = i18n_meta.find(field);
    if (it == i18n_meta.end() || it->second.by_lang.empty()) return nullptr;
    const auto& by_lang = it->second.by_lang;
    const std::string english = "en";
    for (const std::string* code : {&lang, &english, &default_language}) {
        const auto hit = by_lang.find(*code);
        if (hit != by_lang.end()) return &hit->second;
    }
    return &by_lang.begin()->second;
}

bool parseLangTable(const char* json, size_t len, const std::string& lang, LangTable& out)
{
    out.clear();
    if (!cdc::core::jsonDepthWithinLimit(json, len)) return false;
    cJSON* root = cJSON_ParseWithLength(json, len);
    if (!root) return false;
    const cJSON* translations = cJSON_GetObjectItemCaseSensitive(root, "translations");
    if (!cJSON_IsObject(translations)) {
        cJSON_Delete(root);
        return false;
    }
    const cJSON* lang_obj = cJSON_GetObjectItemCaseSensitive(translations, lang.c_str());
    if (cJSON_IsObject(lang_obj)) {
        const int entries = cJSON_GetArraySize(lang_obj);
        if (entries > kMaxLangEntries) {
            LOG_E(TAG, "too many translation entries");
            cJSON_Delete(root);
            return false;
        }
        out.reserve(static_cast<size_t>(entries));
        const cJSON* entry = nullptr;
        cJSON_ArrayForEach(entry, lang_obj) {
            if (!cJSON_IsString(entry) || !entry->string || !entry->valuestring) continue;
            out.push_back({entry->string, entry->valuestring});
        }
        std::sort(out.begin(), out.end(),
                  [](const LangEntry& a, const LangEntry& b) { return a.key < b.key; });
    }
    cJSON_Delete(root);
    return true;
}

const std::string* findLangEntry(const LangTable& table, const char* key) noexcept
{
    if (!key) return nullptr;
    const auto it = std::lower_bound(table.begin(), table.end(), key,
                                     [](const LangEntry& e, const char* k) { return e.key < k; });
    return it != table.end() && it->key == key ? &it->value : nullptr;
}

std::string requestedCapabilityNames(const PluginCapabilities& c)
{
    std::string caps;
    auto addCap = [&caps](bool on, const char* name) {
        if (on) { if (!caps.empty()) caps += ' '; caps += name; }
    };
    addCap(c.wifi, "wifi");
    addCap(c.ble, "ble");
    addCap(c.http, "http");
    addCap(c.socket, "socket");
    addCap(c.net_listen, "net_listen");
    addCap(c.ui_exclusive, "ui_exclusive");
    addCap(c.display_lowlevel, "display_lowlevel");
    addCap(c.sao, "sao");
    addCap(c.grove, "grove");
    addCap(c.pixel_strip, "pixel_strip");
    addCap(c.uart, "uart");
    addCap(c.spi, "spi");
    addCap(c.background, "background");
    addCap(c.autoload, "autoload");
    addCap(c.usb_cdc, "usb_cdc");
    addCap(c.prevent_sleep, "prevent_sleep");
    addCap(c.vfat, "vfat");
    addCap(c.vcard, "vcard");
    addCap(c.alarm, "alarm");
    addCap(c.key_access, "key_access");
    return caps;
}

std::string riskyCapabilityNames(const PluginCapabilities& c)
{
    return c.key_access ? "key_access" : "";
}

}  // namespace cdc::plugin_manager
