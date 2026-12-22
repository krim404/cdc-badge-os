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
    TEST_ASSERT_EQUAL_STRING("0.9.3", HOST_API_LEVEL_STR);
    for (const char* ok : {"0.9", "0.9.0", "0.9.3", "0.8.7"}) {
        TEST_ASSERT_EQUAL_INT_MESSAGE(static_cast<int>(CapabilityResult::Ok), static_cast<int>(levelCheck(ok)), ok);
    }
    for (const char* refused :
         {"0.9.4", "0.10", "1.0", "0.9.", "0.9.3.1", ".9", "0..9", "0.9.x", "0", "0.9.65536", ""}) {
        TEST_ASSERT_EQUAL_INT_MESSAGE(static_cast<int>(CapabilityResult::ApiLevelMismatch),
                                      static_cast<int>(levelCheck(refused)), refused);
    }
    PluginManifest manifest;
    const std::string json = "{\"id\":\"probe\",\"version\":\"1.0.0\",\"host_api_level_min\":\"0.9.3\"}";
    TEST_ASSERT_TRUE(PluginManifest::parse(json.data(), json.size(), manifest));
    TEST_ASSERT_EQUAL_UINT16(9, manifest.api_level.minor);
    TEST_ASSERT_EQUAL_UINT16(3, manifest.api_level.patch);
    const std::string newer = "{\"id\":\"probe\",\"version\":\"1.0.0\",\"host_api_level_min\":\"0.9.4\"}";
    TEST_ASSERT_TRUE(PluginManifest::parse(newer.data(), newer.size(), manifest));
    TEST_ASSERT_EQUAL_STRING("plugin needs host API 0.9.4, firmware provides 0.9.3",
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

int main(int, char**) {
    UNITY_BEGIN();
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
    TEST_IGNORE_MESSAGE("cJSON.h not found: install the framework-espidf package (pio run)");
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_needs_cjson_from_framework_espidf);
    return UNITY_END();
}

#endif
