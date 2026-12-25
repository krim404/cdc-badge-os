/**
 * \file
 * \brief Parser and checks of keyboard map files.
 */

#include "cdc_keyboard/KeyMap.h"
#include "cdc_core/JsonScan.h"
#include "cdc_core/StringUtils.h"
#include "cdc_log.h"

#include "cJSON.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <memory>
#include <vector>

namespace cdc::keyboard {

namespace {

constexpr const char* TAG = "KBD_MAP";

/// Hex digits of the usage at the end of a value.
constexpr size_t USAGE_DIGITS = 2;
constexpr int HEX_BASE = 16;

struct CjsonDeleter {
    void operator()(cJSON* root) const { cJSON_Delete(root); }
};

/// The single character of a key name, 0 if it is not exactly one character isMappedChar() accepts.
uint32_t keyChar(const char* name) {
    uint32_t cp = 0;
    const size_t n = core::decodeUtf8(name, &cp);
    return n != 0 && name[n] == '\0' && isMappedChar(cp) ? cp : 0;
}

/// \return Value of a lowercase hex digit, -1 for any other character.
int lowerHexDigit(char c) {
    return c >= 'A' && c <= 'F' ? -1 : core::hexDigitValue(c);
}

/// Whether \p usage is one of kMapUsages.
bool isMapUsage(int usage) {
    return std::any_of(std::begin(kMapUsages), std::end(kMapUsages),
                       [usage](const UsageRange& r) { return usage >= r.first && usage <= r.last; });
}

/// Key and modifiers of a mapping as one comparable value.
uint16_t keyOf(const KeyMapping& m) {
    return static_cast<uint16_t>(m.keycode << 8 | m.modifier);
}

/// Reads a value "[s][a][d]<2 hex digits>"; false if it is not one.
bool keyValue(const char* text, KeyMapping& out) {
    out = {KeyCode::KEY_NONE, Modifier::NONE};
    if (*text == 's') { out.modifier |= Modifier::LEFT_SHIFT; ++text; }
    if (*text == 'a') { out.modifier |= Modifier::RIGHT_ALT; ++text; }
    if (*text == 'd') { out.dead = true; ++text; }
    int usage = 0;
    for (size_t i = 0; i < USAGE_DIGITS; ++i) {
        const int digit = lowerHexDigit(text[i]);
        if (digit < 0) return false;
        usage = usage * HEX_BASE + digit;
    }
    if (text[USAGE_DIGITS] != '\0' || !isMapUsage(usage)) return false;
    out.keycode = static_cast<uint8_t>(usage);
    return true;
}

bool refuse(const char* code, const char* why) {
    LOG_W(TAG, "keyboard map %s refused: %s", code, why);
    return false;
}

}  // namespace

bool parseKeyMap(const char* json, size_t len, const char* code, KeyMap& out) {
    if (!json || len == 0 || len > kMaxKeyMapBytes) return refuse(code, "size");
    if (!core::jsonDepthWithinLimit(json, len)) return refuse(code, "nested too deep");
    std::unique_ptr<cJSON, CjsonDeleter> root(cJSON_ParseWithLength(json, len));
    if (!cJSON_IsObject(root.get())) return refuse(code, "not a JSON object");
    const cJSON* name = cJSON_GetObjectItemCaseSensitive(root.get(), "name");
    if (!cJSON_IsString(name) || !name->valuestring || !*name->valuestring ||
        std::strlen(name->valuestring) > kMaxKeyMapNameBytes) {
        return refuse(code, "name");
    }
    const cJSON* keys = cJSON_GetObjectItemCaseSensitive(root.get(), "keys");
    if (!cJSON_IsObject(keys)) return refuse(code, "keys");

    KeyMap map;
    map.code = code;
    map.name = name->valuestring;
    if (const cJSON* decimal = cJSON_GetObjectItemCaseSensitive(root.get(), "decimal")) {
        map.decimal = cJSON_IsString(decimal) && decimal->valuestring ? keyChar(decimal->valuestring) : 0;
        if (map.decimal == 0) return refuse(code, "decimal");
    }
    for (const cJSON* item = keys->child; item; item = item->next) {
        if (map.keys.size() == kMaxKeyMapKeys) return refuse(code, "too many keys");
        LayoutKey key{};
        key.codepoint = item->string ? keyChar(item->string) : 0;
        if (key.codepoint == 0) return refuse(code, "key is not one character");
        if (!cJSON_IsString(item) || !item->valuestring || !keyValue(item->valuestring, key.mapping)) {
            return refuse(code, "key value");
        }
        map.keys.push_back(key);
    }
    std::sort(map.keys.begin(), map.keys.end(),
              [](const LayoutKey& a, const LayoutKey& b) { return a.codepoint < b.codepoint; });
    const auto twice = std::adjacent_find(map.keys.begin(), map.keys.end(),
                                          [](const LayoutKey& a, const LayoutKey& b) { return a.codepoint == b.codepoint; });
    if (twice != map.keys.end()) return refuse(code, "character listed twice");
    std::vector<uint16_t> used;
    used.reserve(map.keys.size());
    for (const LayoutKey& key : map.keys) used.push_back(keyOf(key.mapping));
    std::sort(used.begin(), used.end());
    if (std::adjacent_find(used.begin(), used.end()) != used.end()) return refuse(code, "key listed twice");
    out = std::move(map);
    return true;
}

}  // namespace cdc::keyboard
