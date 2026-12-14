/**
 * \file
 * \brief Host unit test for the install-time manifest check of
 *        `PLUGIN UPLOAD_META`: PluginManifest::parse() followed by
 *        CapabilityChecker::validate(). Includes the real implementation.
 */

#include <unity.h>

#if __has_include("cJSON.h")

#include "../../../components/plugin_manager/src/CapabilityChecker.cpp"
#include "../../../components/plugin_manager/src/PluginManifest.cpp"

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

int main(int, char**) {
    UNITY_BEGIN();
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
