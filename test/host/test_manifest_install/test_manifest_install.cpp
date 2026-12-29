/**
 * \file
 * \brief Host unit test for the install-time manifest check of
 *        `PLUGIN UPLOAD_META`: PluginManifest::parse() followed by
 *        CapabilityChecker::validate(), and the language choice of the
 *        manifest metadata, a plugin translation file first. Includes the
 *        real implementation.
 */

#include <unity.h>

#if __has_include("cJSON.h")

#include "../../../components/plugin_manager/src/CapabilityChecker.cpp"
#include "../../../components/plugin_manager/src/PluginManifest.cpp"
#include "../../../components/cdc_views/src/Icons.cpp"

#include <string>

using namespace cdc::plugin_manager;

void setUp(void) {}
void tearDown(void) {}

/// Manifest of plugin "probe" that declares the BLE service `uuid`.
static std::string manifestWithBleService(const char* uuid) {
    return std::string("{\"id\":\"probe\",\"version\":\"1.0.0\",\"host_api_level_min\":\"") +
           HOST_API_LEVEL_STR +
           "\",\"linear_memory_kb\":64,\"capabilities\":{\"ble\":true,\"ble_service_uuids\":[\"" +
           uuid + "\"]}}";
}

static CapabilityResult installCheck(const std::string& json) {
    PluginManifest manifest;
    TEST_ASSERT_TRUE(PluginManifest::parse(json.data(), json.size(), manifest));
    return CapabilityChecker::validate(manifest).result;
}

static void test_reserved_ble_service_is_refused(void) {
    // BLE console service (Nordic UART)
    const std::string json = manifestWithBleService("6e400001-b5a3-f393-e0a9-e50e24dcca9e");
    TEST_ASSERT_EQUAL_INT(static_cast<int>(CapabilityResult::BleServiceUuidConflict),
                          static_cast<int>(installCheck(json)));
}

static void test_own_ble_service_is_accepted(void) {
    const std::string json = manifestWithBleService("0ff0eedd-ccbb-aa99-8877-665544332211");
    TEST_ASSERT_EQUAL_INT(static_cast<int>(CapabilityResult::Ok),
                          static_cast<int>(installCheck(json)));
}

static void test_unparsable_manifest_fails_before_the_checks(void) {
    PluginManifest manifest;
    const std::string json = "{\"id\":\"probe\",\"version\":";
    TEST_ASSERT_FALSE(PluginManifest::parse(json.data(), json.size(), manifest));
}

/// Install check of plugin "probe" whose manifest asks for host API `level`;
/// a manifest that does not parse reports ApiLevelMismatch as well.
static CapabilityResult levelCheck(const char* level) {
    const std::string json = std::string("{\"id\":\"probe\",\"version\":\"1.0.0\",\"host_api_level_min\":\"") +
                             level + "\",\"linear_memory_kb\":64}";
    PluginManifest manifest;
    if (!PluginManifest::parse(json.data(), json.size(), manifest)) return CapabilityResult::ApiLevelMismatch;
    return CapabilityChecker::validate(manifest).result;
}

static void test_api_level_parse_and_compare(void) {
    TEST_ASSERT_EQUAL_STRING("0.9.4", HOST_API_LEVEL_STR);
    for (const char* ok : {"0.9", "0.9.0", "0.9.3", "0.9.4", "0.8.7"}) {
        TEST_ASSERT_EQUAL_INT_MESSAGE(static_cast<int>(CapabilityResult::Ok), static_cast<int>(levelCheck(ok)), ok);
    }
    for (const char* refused :
         {"0.9.5", "0.10", "1.0", "0.9.", "0.9.3.1", ".9", "0..9", "0.9.x", "0", "0.9.65536", ""}) {
        TEST_ASSERT_EQUAL_INT_MESSAGE(static_cast<int>(CapabilityResult::ApiLevelMismatch),
                                      static_cast<int>(levelCheck(refused)), refused);
    }
    PluginManifest manifest;
    const std::string json = "{\"id\":\"probe\",\"version\":\"1.0.0\",\"host_api_level_min\":\"0.9.3\"}";
    TEST_ASSERT_TRUE(PluginManifest::parse(json.data(), json.size(), manifest));
    TEST_ASSERT_EQUAL_UINT16(9, manifest.api_level.minor);
    TEST_ASSERT_EQUAL_UINT16(3, manifest.api_level.patch);
    const std::string newer = "{\"id\":\"probe\",\"version\":\"1.0.0\",\"host_api_level_min\":\"0.9.5\"}";
    TEST_ASSERT_TRUE(PluginManifest::parse(newer.data(), newer.size(), manifest));
    TEST_ASSERT_EQUAL_STRING("plugin needs host API 0.9.5, firmware provides 0.9.4",
                             CapabilityChecker::validate(manifest).detail.c_str());
}

static void test_meta_text_follows_ui_language(void) {
    const std::string json = std::string("{\"id\":\"probe\",\"version\":\"1.0.0\",\"host_api_level_min\":\"") +
                             HOST_API_LEVEL_STR +
                             "\",\"i18n\":{\"default_language\":\"en\",\"meta\":{"
                             "\"description\":{\"en\":\"Messages\",\"de\":\"Nachrichten\"},"
                             "\"name\":{\"fr\":\"Sonde\"}}}}";
    PluginManifest manifest;
    TEST_ASSERT_TRUE(PluginManifest::parse(json.data(), json.size(), manifest));
    TEST_ASSERT_EQUAL_STRING("Nachrichten", manifest.metaText("description", "de")->c_str());
    TEST_ASSERT_EQUAL_STRING("Messages", manifest.metaText("description", "it")->c_str());
    TEST_ASSERT_EQUAL_STRING("Sonde", manifest.metaText("name", "de")->c_str());
    TEST_ASSERT_NULL(manifest.metaText("author", "de"));
}

static void test_meta_text_falls_back_to_english_before_the_default(void) {
    const std::string json = std::string("{\"id\":\"probe\",\"version\":\"1.0.0\",\"host_api_level_min\":\"") +
                             HOST_API_LEVEL_STR +
                             "\",\"i18n\":{\"default_language\":\"de\",\"meta\":{"
                             "\"description\":{\"de\":\"Nachrichten\",\"en\":\"Messages\"}}}}";
    PluginManifest manifest;
    TEST_ASSERT_TRUE(PluginManifest::parse(json.data(), json.size(), manifest));
    TEST_ASSERT_EQUAL_STRING("Messages", manifest.metaText("description", "it")->c_str());
    TEST_ASSERT_EQUAL_STRING("Nachrichten", manifest.metaText("description", "de")->c_str());
}

static void test_display_name_follows_ui_language(void) {
    const std::string json = std::string("{\"id\":\"probe\",\"version\":\"1.0.0\",\"host_api_level_min\":\"") +
                             HOST_API_LEVEL_STR +
                             "\",\"i18n\":{\"default_language\":\"de\",\"meta\":{"
                             "\"name\":{\"de\":\"Sonde\",\"en\":\"Probe\"}}}}";
    PluginManifest manifest;
    TEST_ASSERT_TRUE(PluginManifest::parse(json.data(), json.size(), manifest));
    TEST_ASSERT_EQUAL_STRING("Sonde", manifest.displayName("de", {}).c_str());
    TEST_ASSERT_EQUAL_STRING("Probe", manifest.displayName("it", {}).c_str());
    manifest.i18n_meta.clear();
    TEST_ASSERT_EQUAL_STRING("probe", manifest.displayName("de", {}).c_str());
}

static void test_lang_file_overrides_manifest_meta(void) {
    const std::string json = std::string("{\"id\":\"probe\",\"version\":\"1.0.0\",\"host_api_level_min\":\"") +
                             HOST_API_LEVEL_STR +
                             "\",\"i18n\":{\"default_language\":\"en\",\"meta\":{"
                             "\"name\":{\"en\":\"Probe Chat\",\"de\":\"Probe Chat\"},"
                             "\"description\":{\"en\":\"Chat\"}}}}";
    PluginManifest manifest;
    TEST_ASSERT_TRUE(PluginManifest::parse(json.data(), json.size(), manifest));

    const std::string lang = "{\"version\":1,\"translations\":{\"de\":{"
                             "\"zeta\":\"Z\",\"meta.name\":\"Probe-Chat\",\"count\":3}}}";
    LangTable de;
    TEST_ASSERT_TRUE(parseLangTable(lang.data(), lang.size(), "de", de));
    TEST_ASSERT_EQUAL_size_t(2, de.size());
    TEST_ASSERT_EQUAL_STRING("Z", findLangEntry(de, "zeta")->c_str());
    TEST_ASSERT_NULL(findLangEntry(de, "count"));
    TEST_ASSERT_EQUAL_STRING("Probe-Chat", manifest.displayName("de", de).c_str());
    TEST_ASSERT_EQUAL_STRING("Chat", manifest.localizedMeta("description", "de", de)->c_str());

    LangTable fr;
    TEST_ASSERT_TRUE(parseLangTable(lang.data(), lang.size(), "fr", fr));
    TEST_ASSERT_TRUE(fr.empty());
    TEST_ASSERT_EQUAL_STRING("Probe Chat", manifest.displayName("fr", fr).c_str());

    const std::string broken = "{\"strings\":{}}";
    TEST_ASSERT_FALSE(parseLangTable(broken.data(), broken.size(), "de", de));
    TEST_ASSERT_TRUE(de.empty());
}

/// Manifest of plugin "probe" with the icon fields \p iconFields ("" for none).
static std::string manifestWithIcon(const std::string& iconFields) {
    return std::string("{\"id\":\"probe\",\"version\":\"1.0.0\",\"host_api_level_min\":\"") +
           HOST_API_LEVEL_STR + "\"" + iconFields + "}";
}

static bool parses(const std::string& json, PluginManifest& out) {
    return PluginManifest::parse(json.data(), json.size(), out);
}

static void test_icon_name_and_glyph_are_read(void) {
    PluginManifest m;
    TEST_ASSERT_TRUE(parses(manifestWithIcon(",\"icon\":\"sun\""), m));
    TEST_ASSERT_EQUAL_UINT16(static_cast<uint16_t>(cdc::ui::IconId::SUN), static_cast<uint16_t>(m.icon));
    TEST_ASSERT_FALSE(m.has_icon_bitmap);
    TEST_ASSERT_TRUE(parses(manifestWithIcon(",\"icon\":\"glyph:03\""), m));
    TEST_ASSERT_EQUAL_UINT16(0x03, static_cast<uint16_t>(m.icon));
    TEST_ASSERT_TRUE(parses(manifestWithIcon(""), m));
    TEST_ASSERT_EQUAL_UINT16(0, static_cast<uint16_t>(m.icon));
}

static void test_icon_bitmap_is_read(void) {
    std::string hex(cdc::ui::ICON_HEX_LEN, '0');
    hex[0] = 'F';
    hex[1] = 'f';
    hex[cdc::ui::ICON_HEX_LEN - 1] = '1';
    PluginManifest m;
    TEST_ASSERT_TRUE(parses(manifestWithIcon(",\"icon_bitmap\":\"" + hex + "\""), m));
    TEST_ASSERT_TRUE(m.has_icon_bitmap);
    TEST_ASSERT_EQUAL_HEX8(0xFF, m.icon_bitmap[0]);
    TEST_ASSERT_EQUAL_HEX8(0x01, m.icon_bitmap[cdc::ui::ICON_BYTES - 1]);
}

static void test_bad_icons_are_refused(void) {
    const std::string hex(cdc::ui::ICON_HEX_LEN, 'a');
    PluginManifest m;
    TEST_ASSERT_FALSE(parses(manifestWithIcon(",\"icon\":\"ha\""), m));
    TEST_ASSERT_FALSE(parses(manifestWithIcon(",\"icon\":\"glyph:20\""), m));
    TEST_ASSERT_FALSE(parses(manifestWithIcon(",\"icon\":\"glyph:0\""), m));
    TEST_ASSERT_FALSE(parses(manifestWithIcon(",\"icon_bitmap\":\"" + hex.substr(1) + "\""), m));
    TEST_ASSERT_FALSE(parses(manifestWithIcon(",\"icon_bitmap\":\"" + hex.substr(1) + "g\""), m));
    TEST_ASSERT_FALSE(parses(manifestWithIcon(",\"icon\":\"sun\",\"icon_bitmap\":\"" + hex + "\""), m));
}

/// Manifest of plugin "probe" with the capabilities \p caps.
static std::string manifestWithCaps(const std::string& caps) {
    return manifestWithIcon(",\"capabilities\":{" + caps + "}");
}

static void test_uart_trigger_is_read(void) {
    PluginManifest m;
    TEST_ASSERT_TRUE(parses(manifestWithCaps("\"grove\":true,\"uart\":true,"
                                             "\"uart_trigger\":{\"rx\":3,\"baud\":9600,\"heads\":[3,4]}"), m));
    TEST_ASSERT_TRUE(m.capabilities.uart_trigger.has_value());
    TEST_ASSERT_TRUE((*m.capabilities.uart_trigger == UartTriggerSpec{3, 9600, {3, 4}}));
    TEST_ASSERT_TRUE(CapabilityChecker::validate(m).ok());

    PluginManifest none;
    TEST_ASSERT_TRUE(parses(manifestWithCaps("\"uart\":true"), none));
    TEST_ASSERT_FALSE(none.capabilities.uart_trigger.has_value());
}

static void test_bad_uart_triggers_are_refused(void) {
    for (const char* bad : {"true", "{}", "{\"rx\":3,\"baud\":9600}", "{\"rx\":3,\"baud\":9600,\"heads\":[]}",
                            "{\"rx\":3,\"baud\":9600,\"heads\":[256]}", "{\"rx\":3,\"baud\":4800,\"heads\":[3]}",
                            "{\"rx\":3,\"baud\":9600,\"heads\":[1,2,3,4,5]}", "{\"baud\":9600,\"heads\":[3]}"}) {
        PluginManifest m;
        TEST_ASSERT_FALSE_MESSAGE(parses(manifestWithCaps(std::string("\"uart_trigger\":") + bad), m), bad);
    }
    for (const char* caps : {"\"grove\":true", "\"uart\":true", "\"uart\":true,\"gpio_pins\":[4]"}) {
        PluginManifest m;
        TEST_ASSERT_TRUE(parses(manifestWithCaps(std::string(caps) +
                                                 ",\"uart_trigger\":{\"rx\":3,\"baud\":9600,\"heads\":[3]}"), m));
        TEST_ASSERT_EQUAL(static_cast<int>(CapabilityResult::UartTriggerInvalid),
                          static_cast<int>(CapabilityChecker::validate(m).result));
    }
}

static const char* kPinTrigger = "\"gpio_trigger\":{\"pin\":%d,\"edge\":\"%s\",\"pull\":\"%s\"%s}";

static std::string pinTrigger(int pin, const char* edge, const char* pull, const char* more = "") {
    char text[128];
    std::snprintf(text, sizeof(text), kPinTrigger, pin, edge, pull, more);
    return text;
}

static void test_gpio_trigger_is_read(void) {
    PluginManifest m;
    TEST_ASSERT_TRUE(parses(manifestWithCaps("\"grove\":true," + pinTrigger(3, "falling", "up")), m));
    TEST_ASSERT_TRUE((*m.capabilities.gpio_trigger ==
                      GpioTriggerSpec{3, false, GpioTriggerSpec::Pull::Up, GpioTriggerSpec::DEBOUNCE_DEFAULT_MS}));
    TEST_ASSERT_TRUE(CapabilityChecker::validate(m).ok());
    PluginManifest pir;
    TEST_ASSERT_TRUE(parses(manifestWithCaps("\"gpio_pins\":[7]," + pinTrigger(7, "rising", "none", ",\"debounce_ms\":0")), pir));
    TEST_ASSERT_TRUE((*pir.capabilities.gpio_trigger == GpioTriggerSpec{7, true, GpioTriggerSpec::Pull::None, 0}));
    TEST_ASSERT_TRUE(CapabilityChecker::validate(pir).ok());
}

static void test_bad_gpio_triggers_are_refused(void) {
    for (const std::string& bad : {pinTrigger(3, "both", "up"), pinTrigger(3, "falling", "strong"), pinTrigger(300, "falling", "up"),
                                   pinTrigger(3, "falling", "up", ",\"debounce_ms\":1001"), std::string("\"gpio_trigger\":{}")}) {
        PluginManifest m;
        TEST_ASSERT_FALSE_MESSAGE(parses(manifestWithCaps(bad), m), bad.c_str());
    }
    const auto detail = [](const std::string& caps) {
        PluginManifest m;
        TEST_ASSERT_TRUE(parses(manifestWithCaps(caps), m));
        const auto check = CapabilityChecker::validate(m);
        TEST_ASSERT_EQUAL(static_cast<int>(CapabilityResult::GpioTriggerInvalid), static_cast<int>(check.result));
        return check.detail;
    };
    TEST_ASSERT_EQUAL_STRING("gpio_trigger pin 0 is reserved by firmware hardware", detail(pinTrigger(0, "falling", "up")).c_str());
    TEST_ASSERT_EQUAL_STRING("gpio_trigger pin 22 not on plugin whitelist", detail(pinTrigger(22, "falling", "up")).c_str());
    TEST_ASSERT_EQUAL_STRING("gpio_trigger pin 3 not granted: needs 'grove', 'sao' or an entry in gpio_pins",
                             detail(pinTrigger(3, "falling", "up")).c_str());
    TEST_ASSERT_EQUAL_STRING("gpio_trigger pin 3 is the rx pin of uart_trigger",
                             detail("\"grove\":true,\"uart\":true,\"uart_trigger\":{\"rx\":3,\"baud\":9600,\"heads\":[3]}," +
                                    pinTrigger(3, "falling", "up")).c_str());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_gpio_trigger_is_read);
    RUN_TEST(test_bad_gpio_triggers_are_refused);
    RUN_TEST(test_uart_trigger_is_read);
    RUN_TEST(test_bad_uart_triggers_are_refused);
    RUN_TEST(test_icon_name_and_glyph_are_read);
    RUN_TEST(test_icon_bitmap_is_read);
    RUN_TEST(test_bad_icons_are_refused);
    RUN_TEST(test_meta_text_follows_ui_language);
    RUN_TEST(test_meta_text_falls_back_to_english_before_the_default);
    RUN_TEST(test_display_name_follows_ui_language);
    RUN_TEST(test_lang_file_overrides_manifest_meta);
    RUN_TEST(test_reserved_ble_service_is_refused);
    RUN_TEST(test_own_ble_service_is_accepted);
    RUN_TEST(test_unparsable_manifest_fails_before_the_checks);
    RUN_TEST(test_api_level_parse_and_compare);
    return UNITY_END();
}

#else

void setUp(void) {}
void tearDown(void) {}

static void test_needs_cjson_from_framework_espidf(void) {
    TEST_IGNORE_MESSAGE("cJSON.h not found: run pio pkg install -e native");
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_needs_cjson_from_framework_espidf);
    return UNITY_END();
}

#endif
