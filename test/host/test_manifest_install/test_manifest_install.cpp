/**
 * \file
 * \brief Host unit test for the install-time manifest check of
 *        `PLUGIN UPLOAD_META`: PluginManifest::parse() followed by
 *        CapabilityChecker::validate(), and the language choice of the
 *        manifest metadata. Includes the real implementation.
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
    RUN_TEST(test_reserved_ble_service_is_refused);
    RUN_TEST(test_own_ble_service_is_accepted);
    RUN_TEST(test_unparsable_manifest_fails_before_the_checks);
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
