/**
 * \file
 * \brief Host tests of the keyboard maps (cdc_keyboard/KeyMap.h), of typing
 *        with them and of reading external keyboards with them (mod_blekbd):
 *   - every map of assets/i18n loads
 *   - the German map gives the German QWERTZ key of every printable ASCII
 *     character and of ä ö ü Ä Ö Ü ß € §: y and z swapped, the Shift digits,
 *     the AltGr symbols, and ^ ` ´ as dead keys
 *   - without a map every printable ASCII character keeps its US QWERTY key
 *   - typing follows the active map: a dead key gets a Space, AltGr is the
 *     right Alt key, and a character the map has no key for falls back to the
 *     Unicode method or is refused
 *   - a map that breaks a rule of the format is refused as a whole: also a
 *     key outside the character keys of the main block, a key and modifiers
 *     listed twice, the no-break space and the soft hyphen
 *   - every character of every map, and every printable ASCII character
 *     without one, reads back from its key: getKeyChar() and the text an
 *     external keyboard types
 *   - an external German keyboard types what the German QWERTZ layout gives:
 *     umlauts, ß, the Y/Z swap, the AltGr characters (also with Shift), the
 *     ISO hash key as #, Caps Lock on letters only, and a comma on the keypad
 *     decimal key; the keypad decimal key follows the map
 * The maps' agreement with the xkb data is checked by tools/tests/test_kbd_maps.py.
 * Includes the real implementation. Run with: pio test -e native
 */

#include <unity.h>

#if __has_include("cJSON.h")

#include "../../../components/cdc_keyboard/src/KeyMap.cpp"
#include "../../../components/cdc_keyboard/src/KeyboardLayout.cpp"
#include "../../../components/cdc_keyboard/src/KeyboardEngine.cpp"
#include "../../../components/mod_blekbd/src/KeyTranslator.cpp"
#include "../fakes/ExternalKeyText.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace cdc::keyboard;

namespace {

constexpr uint8_t SHIFT = Modifier::LEFT_SHIFT;
constexpr uint8_t ALTGR = Modifier::RIGHT_ALT;
constexpr uint32_t FIRST_PRINTABLE = 0x21;
constexpr uint32_t LAST_PRINTABLE = 0x7E;

/// Directory of the language files and keyboard maps of the repo.
std::filesystem::path assetDir() {
    return std::filesystem::path(__FILE__).parent_path() / "../../../assets/i18n";
}

/// Codes of the maps `kbd_<code>.json` in assetDir(), sorted.
std::vector<std::string> mapCodes() {
    constexpr const char* PREFIX = "kbd_";
    std::vector<std::string> codes;
    for (const auto& entry : std::filesystem::directory_iterator(assetDir())) {
        const std::string name = entry.path().filename().string();
        if (name.rfind(PREFIX, 0) == 0 && entry.path().extension() == ".json") {
            codes.push_back(entry.path().stem().string().substr(std::strlen(PREFIX)));
        }
    }
    std::sort(codes.begin(), codes.end());
    return codes;
}

bool loadAsset(const char* code, KeyMap& out) {
    std::ifstream in(assetDir() / (std::string("kbd_") + code + ".json"), std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    const std::string json = text.str();
    return !json.empty() && parseKeyMap(json.data(), json.size(), code, out);
}

bool parse(const std::string& json) {
    KeyMap map;
    return parseKeyMap(json.data(), json.size(), "xx", map);
}

/// Expected key of each character: rows of characters over the HID usages of their keys.
struct Expected {
    std::map<uint32_t, KeyMapping> keys;

    void row(const std::u32string& chars, const std::vector<uint8_t>& usages, uint8_t modifier) {
        TEST_ASSERT_EQUAL_size_t(usages.size(), chars.size());
        for (size_t i = 0; i < chars.size(); ++i) keys[chars[i]] = {usages[i], modifier};
    }
    void dead(char32_t c) { keys[c].dead = true; }

    void check(const KeyMap* map) const {
        for (const auto& [cp, want] : keys) {
            const KeyMapping got = getKeyMapping(map, cp);
            char msg[32];
            std::snprintf(msg, sizeof(msg), "U+%04X", static_cast<unsigned>(cp));
            TEST_ASSERT_EQUAL_HEX8_MESSAGE(want.keycode, got.keycode, msg);
            TEST_ASSERT_EQUAL_HEX8_MESSAGE(want.modifier, got.modifier, msg);
            TEST_ASSERT_EQUAL_MESSAGE(want.dead, got.dead, msg);
        }
    }
    void coversPrintableAscii() const {
        for (uint32_t cp = FIRST_PRINTABLE; cp <= LAST_PRINTABLE; ++cp) {
            TEST_ASSERT_TRUE_MESSAGE(keys.count(cp) == 1, "printable ASCII character without expectation");
        }
    }
};

// HID usages of the key rows, left to right.
const std::vector<uint8_t> NUMBER_ROW = {0x35, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2D, 0x2E};
const std::vector<uint8_t> TOP_ROW = {0x14, 0x1A, 0x08, 0x15, 0x17, 0x1C, 0x18, 0x0C, 0x12, 0x13, 0x2F, 0x30};
const std::vector<uint8_t> HOME_ROW = {0x04, 0x16, 0x07, 0x09, 0x0A, 0x0B, 0x0D, 0x0E, 0x0F, 0x33, 0x34, 0x31};
const std::vector<uint8_t> BOTTOM_ROW = {0x1D, 0x1B, 0x06, 0x19, 0x05, 0x11, 0x10, 0x36, 0x37, 0x38};
constexpr uint8_t ISO_KEY = KeyCode::KEY_NONUS_BACKSLASH;

Expected germanLayout() {
    Expected e;
    e.row(U"^1234567890ß´", NUMBER_ROW, Modifier::NONE);
    e.row(U"°!\"§$%&/()=?`", NUMBER_ROW, SHIFT);
    e.row(U"qwertzuiopü+", TOP_ROW, Modifier::NONE);
    e.row(U"QWERTZUIOPÜ*", TOP_ROW, SHIFT);
    e.row(U"asdfghjklöä#", HOME_ROW, Modifier::NONE);
    e.row(U"ASDFGHJKLÖÄ'", HOME_ROW, SHIFT);
    e.row(U"<yxcvbnm,.-", {ISO_KEY, 0x1D, 0x1B, 0x06, 0x19, 0x05, 0x11, 0x10, 0x36, 0x37, 0x38}, Modifier::NONE);
    e.row(U">YXCVBNM;:_", {ISO_KEY, 0x1D, 0x1B, 0x06, 0x19, 0x05, 0x11, 0x10, 0x36, 0x37, 0x38}, SHIFT);
    e.row(U"@€{[]}\\~|", {0x14, 0x08, 0x24, 0x25, 0x26, 0x27, 0x2D, 0x30, ISO_KEY}, ALTGR);
    e.dead(U'^');
    e.dead(U'`');
    e.dead(U'´');
    return e;
}

Expected usLayout() {
    Expected e;
    e.row(U"`1234567890-=", NUMBER_ROW, Modifier::NONE);
    e.row(U"~!@#$%^&*()_+", NUMBER_ROW, SHIFT);
    e.row(U"qwertyuiop[]", TOP_ROW, Modifier::NONE);
    e.row(U"QWERTYUIOP{}", TOP_ROW, SHIFT);
    e.row(U"asdfghjkl;'\\", HOME_ROW, Modifier::NONE);
    e.row(U"ASDFGHJKL:\"|", HOME_ROW, SHIFT);
    e.row(U"zxcvbnm,./", BOTTOM_ROW, Modifier::NONE);
    e.row(U"ZXCVBNM<>?", BOTTOM_ROW, SHIFT);
    return e;
}

/// Records the key-down reports.
class FakeSink : public IKeyReportSink {
public:
    bool sendKeyReport(uint8_t modifier, const uint8_t* keycodes, uint8_t numKeys) override {
        if (numKeys) downs.push_back({keycodes[0], modifier});
        return true;
    }
    bool isConnected() const override { return true; }
    std::vector<KeyMapping> downs;
};

std::shared_ptr<const KeyMap> asset(const char* code) {
    auto map = std::make_shared<KeyMap>();
    TEST_ASSERT_TRUE(loadAsset(code, *map));
    return map;
}

/// \brief UTF-8 of \p cp.
std::string utf8(uint32_t cp) {
    char bytes[cdc::core::UTF8_MAX_BYTES];
    return std::string(bytes, cdc::core::encodeUtf8(cp, bytes));
}

/// \brief Every character of \p map (printable ASCII for US) reads back from its own key.
void checkRoundTrip(const KeyMap* map) {
    std::vector<uint32_t> chars;
    if (map) {
        for (const LayoutKey& key : map->keys) chars.push_back(key.codepoint);
    } else {
        for (uint32_t cp = FIRST_PRINTABLE; cp <= LAST_PRINTABLE; ++cp) chars.push_back(cp);
    }
    for (uint32_t cp : chars) {
        const KeyMapping key = getKeyMapping(map, cp);
        char msg[32];
        std::snprintf(msg, sizeof(msg), "%s U+%04X", map ? map->code.c_str() : "us", static_cast<unsigned>(cp));
        TEST_ASSERT_EQUAL_HEX32_MESSAGE(cp, getKeyChar(map, key.keycode, key.modifier), msg);
        TEST_ASSERT_EQUAL_STRING_MESSAGE(utf8(cp).c_str(), externalKeyText(map, key.keycode, key.modifier).c_str(), msg);
    }
}

}  // namespace

void setUp(void) {}
void tearDown(void) { hostKeyMap().set(nullptr); }

static void test_every_asset_map_loads(void) {
    const auto codes = mapCodes();
    TEST_ASSERT_TRUE(std::find(codes.begin(), codes.end(), "de") != codes.end());
    for (const std::string& code : codes) {
        KeyMap map;
        TEST_ASSERT_TRUE_MESSAGE(loadAsset(code.c_str(), map), code.c_str());
        TEST_ASSERT_EQUAL_STRING(code.c_str(), map.code.c_str());
        TEST_ASSERT_FALSE(map.name.empty());
        TEST_ASSERT_FALSE(map.keys.empty());
    }
}

static void test_german_map_matches_qwertz(void) {
    const auto de = asset("de");
    const Expected expected = germanLayout();
    expected.coversPrintableAscii();
    expected.check(de.get());
}

static void test_us_keys_without_a_map(void) {
    const Expected expected = usLayout();
    expected.coversPrintableAscii();
    expected.check(nullptr);
    TEST_ASSERT_EQUAL_HEX8(KeyCode::KEY_NONE, getKeyMapping(nullptr, 0x00E4).keycode);
}

static void test_controls_and_space_keep_their_key_under_a_map(void) {
    const auto de = asset("de");
    for (uint32_t cp : {0x08u, 0x09u, 0x0Au, 0x0Du, 0x1Bu, 0x20u}) {
        TEST_ASSERT_EQUAL_HEX8(getKeyMapping(nullptr, cp).keycode, getKeyMapping(de.get(), cp).keycode);
    }
}

static void test_typing_follows_the_active_map(void) {
    hostKeyMap().set(asset("de"));
    FakeSink sink;
    KeyboardEngine engine(sink);
    TEST_ASSERT_TRUE(engine.typeString("z^\xE2\x82\xAC", 0));  // z ^ €
    TEST_ASSERT_EQUAL_INT(4, static_cast<int>(sink.downs.size()));
    TEST_ASSERT_EQUAL_HEX8(KeyCode::KEY_Y, sink.downs[0].keycode);
    TEST_ASSERT_EQUAL_HEX8(KeyCode::KEY_GRAVE, sink.downs[1].keycode);
    TEST_ASSERT_EQUAL_HEX8(KeyCode::KEY_SPACE, sink.downs[2].keycode);  // after the dead key
    TEST_ASSERT_EQUAL_HEX8(KeyCode::KEY_E, sink.downs[3].keycode);
    TEST_ASSERT_EQUAL_HEX8(ALTGR, sink.downs[3].modifier);
}

static void test_map_decides_what_the_ascii_method_can_type(void) {
    FakeSink sink;
    KeyboardEngine engine(sink);
    TEST_ASSERT_TRUE(engine.canTypeCodepoint(0x00E4));    // ä: "ae" on US
    TEST_ASSERT_FALSE(engine.canTypeCodepoint(0x0142));   // ł: no fallback on US
    hostKeyMap().set(asset("pl"));
    TEST_ASSERT_TRUE(engine.canTypeCodepoint(0x0142));    // ł: AltGr+L
    hostKeyMap().set(asset("de"));
    TEST_ASSERT_TRUE(engine.canTypeCodepoint(0x00E4));
    TEST_ASSERT_FALSE(engine.canTypeCodepoint(0x00BD));   // ½: no key, no fallback
    engine.setUnicodeMethod(UnicodeMethod::WINDOWS);
    TEST_ASSERT_TRUE(engine.canTypeCodepoint(0x00BD));
    hostKeyMap().set(asset("fr"));
    engine.setUnicodeMethod(UnicodeMethod::ASCII_ONLY);
    TEST_ASSERT_FALSE(engine.canTypeCodepoint('~'));      // not on the French map
    TEST_ASSERT_FALSE(engine.typeString("a~", 0));
    TEST_ASSERT_TRUE(sink.downs.empty());
}

static void test_every_character_round_trips_through_both_directions(void) {
    checkRoundTrip(nullptr);
    for (const std::string& code : mapCodes()) checkRoundTrip(asset(code.c_str()).get());
}

static void test_external_german_keyboard(void) {
    const auto de = asset("de");
    const KeyMap* map = de.get();
    TEST_ASSERT_EQUAL_STRING("z", externalKeyText(map, 0x1C, 0).c_str());
    TEST_ASSERT_EQUAL_STRING("Y", externalKeyText(map, 0x1D, SHIFT).c_str());
    TEST_ASSERT_EQUAL_STRING("\xC3\xB6", externalKeyText(map, 0x33, 0).c_str());               // ö
    TEST_ASSERT_EQUAL_STRING("\xC3\x84", externalKeyText(map, 0x34, SHIFT).c_str());           // Ä
    TEST_ASSERT_EQUAL_STRING("\xC3\x9C", externalKeyText(map, 0x2F, 0, true).c_str());         // Ü
    TEST_ASSERT_EQUAL_STRING("\xC3\xBC", externalKeyText(map, 0x2F, SHIFT, true).c_str());     // ü
    TEST_ASSERT_EQUAL_STRING("\xC3\x9F", externalKeyText(map, 0x2D, 0, true).c_str());         // ß
    TEST_ASSERT_EQUAL_STRING("1", externalKeyText(map, 0x1E, 0, true).c_str());
    TEST_ASSERT_EQUAL_STRING("\"", externalKeyText(map, 0x1F, SHIFT).c_str());
    TEST_ASSERT_EQUAL_STRING("&", externalKeyText(map, 0x23, SHIFT).c_str());
    TEST_ASSERT_EQUAL_STRING("@", externalKeyText(map, 0x14, ALTGR).c_str());
    TEST_ASSERT_EQUAL_STRING("@", externalKeyText(map, 0x14, ALTGR | SHIFT).c_str());
    TEST_ASSERT_EQUAL_STRING("@", externalKeyText(map, 0x14, Modifier::LEFT_CTRL | Modifier::LEFT_ALT).c_str());
    TEST_ASSERT_EQUAL_STRING("\xE2\x82\xAC", externalKeyText(map, 0x08, ALTGR).c_str());      // €
    TEST_ASSERT_EQUAL_STRING("\xC2\xB2", externalKeyText(map, 0x1F, ALTGR).c_str());           // ²
    TEST_ASSERT_EQUAL_STRING("\xC2\xB3", externalKeyText(map, 0x20, ALTGR).c_str());           // ³
    TEST_ASSERT_EQUAL_STRING("\xC2\xB5", externalKeyText(map, 0x10, ALTGR).c_str());           // µ
    TEST_ASSERT_EQUAL_STRING("{", externalKeyText(map, 0x24, ALTGR).c_str());
    TEST_ASSERT_EQUAL_STRING("\\", externalKeyText(map, 0x2D, ALTGR).c_str());
    TEST_ASSERT_EQUAL_STRING("~", externalKeyText(map, 0x30, ALTGR).c_str());
    TEST_ASSERT_EQUAL_STRING("|", externalKeyText(map, 0x64, ALTGR).c_str());
    TEST_ASSERT_EQUAL_STRING("<", externalKeyText(map, 0x64, 0).c_str());
    TEST_ASSERT_EQUAL_STRING("#", externalKeyText(map, 0x32, 0).c_str());
    TEST_ASSERT_EQUAL_STRING("'", externalKeyText(map, 0x32, SHIFT).c_str());
    TEST_ASSERT_EQUAL_STRING("^", externalKeyText(map, 0x35, 0).c_str());                       // dead key: its sign
    TEST_ASSERT_EQUAL_STRING("-", externalKeyText(map, 0x38, 0).c_str());
    TEST_ASSERT_EQUAL_STRING("", externalKeyText(map, 0x1C, ALTGR).c_str());
    TEST_ASSERT_EQUAL_STRING("", externalKeyText(map, 0x06, Modifier::LEFT_ALT).c_str());
}

static void test_external_keypad_decimal_follows_the_map(void) {
    TEST_ASSERT_EQUAL_STRING(",", externalKeyText(asset("de").get(), KeyCode::KEY_KP_PERIOD, 0).c_str());
    TEST_ASSERT_EQUAL_STRING(".", externalKeyText(asset("fr").get(), KeyCode::KEY_KP_PERIOD, 0).c_str());
    TEST_ASSERT_EQUAL_STRING(".", externalKeyText(nullptr, KeyCode::KEY_KP_PERIOD, 0).c_str());
    TEST_ASSERT_EQUAL_STRING("7", externalKeyText(asset("de").get(), KeyCode::KEY_KP_7, 0).c_str());
    TEST_ASSERT_TRUE(parse(R"({"name":"X","decimal":",","keys":{}})"));
}

static void test_broken_maps_are_refused(void) {
    TEST_ASSERT_TRUE(parse(R"({"name":"X","keys":{"a":"04","A":"s04","@":"a14","^":"sad35"}})"));
    TEST_ASSERT_FALSE(parse("[]"));
    TEST_ASSERT_FALSE(parse(R"({"keys":{"a":"04"}})"));                // no name
    TEST_ASSERT_FALSE(parse("{\"name\":\"" + std::string(kMaxKeyMapNameBytes + 1, 'x') + "\",\"keys\":{}}"));
    TEST_ASSERT_FALSE(parse(R"({"name":"X"})"));                       // no keys
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"ab":"04"}})"));    // two characters
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{" ":"2c"}})"));     // the space
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"\u0007":"04"}})"));
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"\u0085":"04"}})"));
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"a":"4"}})"));
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"a":"0A"}})"));     // upper case hex
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"a":"03"}})"));     // below KEY_A
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"a":"66"}})"));     // past the report descriptor
    for (const char* usage : {"28", "29", "2a", "2b", "2c", "32", "39", "3a", "4f", "58", "63", "65"}) {
        TEST_ASSERT_FALSE_MESSAGE(parse(std::string(R"({"name":"X","keys":{"a":")") + usage + "\"}}"), usage);
    }
    for (const char* usage : {"04", "27", "2d", "31", "33", "38", "64"}) {
        TEST_ASSERT_TRUE_MESSAGE(parse(std::string(R"({"name":"X","keys":{"a":")") + usage + "\"}}"), usage);
    }
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"a":"04","b":"04"}})"));        // one key twice
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"a":"d04","b":"04"}})"));       // dead or not, one key
    TEST_ASSERT_TRUE(parse(R"({"name":"X","keys":{"a":"04","b":"s04","c":"a04"}})"));
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"\u00a0":"04"}})"));         // no-break space
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"\u00ad":"04"}})"));         // soft hyphen
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"a":"as04"}})"));   // flags out of order
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"a":"040"}})"));
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"a":4}})"));
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"a":"04","a":"05"}})"));  // listed twice
    TEST_ASSERT_FALSE(parse(R"({"name":"X","decimal":",.","keys":{}})"));
    TEST_ASSERT_FALSE(parse(R"({"name":"X","decimal":4,"keys":{}})"));
    TEST_ASSERT_FALSE(parse(std::string(kMaxKeyMapBytes + 1, ' ')));
    TEST_ASSERT_FALSE(parse(R"({"name":"X","keys":{"a":"04")"));
    TEST_ASSERT_FALSE(parse(std::string(64, '[') + std::string(64, ']')));

    std::string many = R"({"name":"X","keys":{)";
    for (size_t i = 0; i <= kMaxKeyMapKeys; ++i) {
        char entry[24];
        std::snprintf(entry, sizeof(entry), "%s\"\\u%04x\":\"04\"", i ? "," : "", static_cast<unsigned>(0x100 + i));
        many += entry;
    }
    TEST_ASSERT_FALSE(parse(many + "}}"));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_every_asset_map_loads);
    RUN_TEST(test_german_map_matches_qwertz);
    RUN_TEST(test_us_keys_without_a_map);
    RUN_TEST(test_controls_and_space_keep_their_key_under_a_map);
    RUN_TEST(test_typing_follows_the_active_map);
    RUN_TEST(test_map_decides_what_the_ascii_method_can_type);
    RUN_TEST(test_every_character_round_trips_through_both_directions);
    RUN_TEST(test_external_german_keyboard);
    RUN_TEST(test_external_keypad_decimal_follows_the_map);
    RUN_TEST(test_broken_maps_are_refused);
    return UNITY_END();
}

#else

int main(int, char**) {
    UNITY_BEGIN();
    return UNITY_END();
}

#endif
