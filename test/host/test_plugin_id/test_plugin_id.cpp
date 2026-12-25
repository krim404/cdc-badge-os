/**
 * \file
 * \brief Host unit test for the plugin id rule, the NVS namespace bound to
 *        the id, the host API level gate and the reserved BLE service UUIDs.
 *        Includes the real implementation.
 */

#include "../../../components/plugin_manager/src/CapabilityChecker.cpp"

#include <string>
#include <unity.h>

using namespace cdc::plugin_manager;

void setUp(void) {}
void tearDown(void) {}

static void test_id_rule(void) {
    TEST_ASSERT_TRUE(isValidPluginId("matrix"));
    TEST_ASSERT_TRUE(isValidPluginId("home_assistant"));
    TEST_ASSERT_TRUE(isValidPluginId("a1"));
    TEST_ASSERT_TRUE(isValidPluginId(std::string(PLUGIN_ID_MAX_LEN, 'a').c_str()));
    TEST_ASSERT_FALSE(isValidPluginId(std::string(PLUGIN_ID_MAX_LEN + 1, 'a').c_str()));
    TEST_ASSERT_FALSE(isValidPluginId(nullptr));
    TEST_ASSERT_FALSE(isValidPluginId(""));
    TEST_ASSERT_FALSE(isValidPluginId("a"));
    TEST_ASSERT_FALSE(isValidPluginId("MATRIX"));   // FAT folds case
    TEST_ASSERT_FALSE(isValidPluginId("Matrix"));
    TEST_ASSERT_FALSE(isValidPluginId("my-plugin"));
    TEST_ASSERT_FALSE(isValidPluginId("1abc"));
    TEST_ASSERT_FALSE(isValidPluginId("_abc"));
    TEST_ASSERT_FALSE(isValidPluginId("a b"));
    TEST_ASSERT_FALSE(isValidPluginId("a.wasm"));
    TEST_ASSERT_FALSE(isValidPluginId("a\"b"));
}

static void test_namespace_prefix_from_id(void) {
    TEST_ASSERT_EQUAL_STRING("plg_matrix", nvsNamespacePrefix("matrix").c_str());
    TEST_ASSERT_EQUAL_STRING("plg_home_assist", nvsNamespacePrefix("home_assistant").c_str());
    PluginManifest m;
    TEST_ASSERT_EQUAL_STRING("plg_snake", nvsNamespaceFor("snake", m).c_str());
    m.capabilities.nvs_namespace = "plg_snake_v2";
    TEST_ASSERT_EQUAL_STRING("plg_snake_v2", nvsNamespaceFor("snake", m).c_str());
    m.capabilities.nvs_namespace = "boot_profile";
    TEST_ASSERT_EQUAL_STRING("plg_snake", nvsNamespaceFor("snake", m).c_str());
}

static void test_default_namespace_wins_over_a_declared_one(void) {
    TEST_ASSERT_FALSE(nvsNamespaceConflict("matrix", "plg_matrix", "ma", "plg_matrix"));
    TEST_ASSERT_TRUE(nvsNamespaceConflict("ma", "plg_matrix", "matrix", "plg_matrix"));
    TEST_ASSERT_TRUE(nvsNamespaceConflict("home_assistant", "plg_home_assist",
                                          "home_assistent", "plg_home_assist"));
    TEST_ASSERT_FALSE(nvsNamespaceConflict("ma", "plg_ma", "matrix", "plg_matrix"));
}

static void test_validate_bounds_message_types(void) {
    PluginManifest m;
    m.id = "probe";
    m.api_level = {HOST_API_LEVEL_MAJOR, HOST_API_LEVEL_MINOR, 0};
    m.linear_memory_kb = 64;
    const auto result = [&m] { return static_cast<int>(CapabilityChecker::validate(m).result); };
    m.capabilities.message_types = {std::string(HOST_MSG_MIME_MAX - 1, 'a')};
    TEST_ASSERT_EQUAL(static_cast<int>(CapabilityResult::Ok), result());
    m.capabilities.message_types = {std::string(HOST_MSG_MIME_MAX, 'a')};
    TEST_ASSERT_EQUAL(static_cast<int>(CapabilityResult::MessageTypeInvalid), result());
    m.capabilities.message_types.assign(MESSAGE_TYPES_MAX + 1, "a/b");
    TEST_ASSERT_EQUAL(static_cast<int>(CapabilityResult::MessageTypeInvalid), result());
}

static void test_foreign_namespace_is_refused(void) {
    TEST_ASSERT_TRUE(nvsNamespaceBound("matrix", "plg_matrix"));
    TEST_ASSERT_TRUE(nvsNamespaceBound("snake", "plg_snake_hi"));
    TEST_ASSERT_FALSE(nvsNamespaceBound("evil", "plg_matrix"));
    TEST_ASSERT_FALSE(nvsNamespaceBound("evil", "plugin_matrix"));
    TEST_ASSERT_FALSE(nvsNamespaceBound("matrix", "plg_matrix_long_x"));   // over 15 chars
    TEST_ASSERT_FALSE(nvsNamespaceBound("matrix", "plg_matrix-x"));
    TEST_ASSERT_FALSE(nvsNamespaceBound("matrix", "plg_matrIx"));
    TEST_ASSERT_FALSE(nvsNamespaceBound("matrix", "nvs.net80211"));
    TEST_ASSERT_FALSE(nvsNamespaceBound("matrix", "pm_confirm"));
    TEST_ASSERT_FALSE(nvsNamespaceBound("shop", "pm_shop"));
    TEST_ASSERT_FALSE(nvsNamespaceBound("counts", "pm_counts"));
}

static void test_validate_checks_the_binding(void) {
    PluginManifest m;
    m.id = "evil";
    m.host_api_level_min = HOST_API_LEVEL_STR;
    m.api_level = {HOST_API_LEVEL_MAJOR, HOST_API_LEVEL_MINOR, 0};
    m.linear_memory_kb = 64;
    m.capabilities.nvs_namespace = "plg_matrix";
    TEST_ASSERT_EQUAL(static_cast<int>(CapabilityResult::NvsNamespaceInvalid),
                      static_cast<int>(CapabilityChecker::validate(m).result));
    m.capabilities.nvs_namespace = "plg_evil";
    TEST_ASSERT_TRUE(CapabilityChecker::validate(m).ok());
}

static void test_api_level_gate(void) {
    constexpr uint16_t kMajor = HOST_API_LEVEL_MAJOR;
    constexpr uint16_t kMinor = HOST_API_LEVEL_MINOR;
    constexpr uint16_t kPatch = HOST_API_LEVEL_PATCH;
    TEST_ASSERT_TRUE(hostApiLevelSupported({kMajor, kMinor, kPatch}));
    TEST_ASSERT_FALSE(hostApiLevelOlder({kMajor, kMinor, kPatch}));

    TEST_ASSERT_TRUE(hostApiLevelSupported({kMajor, kMinor, 0}));
    TEST_ASSERT_TRUE(hostApiLevelOlder({kMajor, kMinor, 0}));
    TEST_ASSERT_TRUE(hostApiLevelSupported({kMajor, kMinor - 1, kPatch + 1}));
    TEST_ASSERT_TRUE(hostApiLevelOlder({kMajor, kMinor - 1, kPatch + 1}));
    TEST_ASSERT_TRUE(hostApiLevelOlder({kMajor, 0, 0}));

    TEST_ASSERT_FALSE(hostApiLevelSupported({kMajor, kMinor, kPatch + 1}));
    TEST_ASSERT_FALSE(hostApiLevelOlder({kMajor, kMinor, kPatch + 1}));
    TEST_ASSERT_FALSE(hostApiLevelSupported({kMajor, kMinor + 1, 0}));
    TEST_ASSERT_FALSE(hostApiLevelOlder({kMajor, kMinor + 1, 0}));
    TEST_ASSERT_FALSE(hostApiLevelSupported({kMajor + 1, 0, 0}));
    TEST_ASSERT_FALSE(hostApiLevelOlder({kMajor + 1, 0, 0}));
}

/// Parts of more than one digit compare as numbers, not as text.
static void test_api_level_gate_multi_digit(void) {
    constexpr uint16_t kMajor = HOST_API_LEVEL_MAJOR;
    constexpr uint16_t kMinor = HOST_API_LEVEL_MINOR;
    constexpr uint16_t kPatch = HOST_API_LEVEL_PATCH;
    constexpr uint16_t kDecimal = 10;
    // One more digit than the host part and larger: 0.9.3 gives 0.100 and 0.9.40.
    constexpr uint16_t kLongerMinor = kMinor * kDecimal + kDecimal;
    constexpr uint16_t kLongerPatch = kPatch * kDecimal + kDecimal;
    TEST_ASSERT_FALSE(hostApiLevelSupported({kMajor, kLongerMinor, 0}));
    TEST_ASSERT_FALSE(hostApiLevelSupported({kMajor, kMinor, kLongerPatch}));
    TEST_ASSERT_TRUE(hostApiLevelSupported({kMajor, kMinor - 1, kLongerPatch}));
    TEST_ASSERT_TRUE(hostApiLevelOlder({kMajor, kMinor - 1, kLongerPatch}));

    HostApiLevel level;
    TEST_ASSERT_TRUE(parseHostApiLevel("0.10", level));
    TEST_ASSERT_EQUAL_UINT16(kDecimal, level.minor);
    TEST_ASSERT_EQUAL_UINT16(0, level.patch);
    TEST_ASSERT_EQUAL_STRING("0.10.0", hostApiLevelText(level).c_str());
}

static void test_validate_refuses_newer_level(void) {
    PluginManifest m;
    m.id = "snake";
    m.host_api_level_min = "0.99";
    m.api_level = {HOST_API_LEVEL_MAJOR, HOST_API_LEVEL_MINOR + 1, 0};
    m.linear_memory_kb = 64;
    TEST_ASSERT_EQUAL(static_cast<int>(CapabilityResult::ApiLevelMismatch),
                      static_cast<int>(CapabilityChecker::validate(m).result));
    m.api_level.minor = HOST_API_LEVEL_MINOR - 1;
    TEST_ASSERT_TRUE(CapabilityChecker::validate(m).ok());
}

static void test_validate_refuses_reserved_ble_uuid(void) {
    PluginManifest m;
    m.id = "probe";
    m.host_api_level_min = HOST_API_LEVEL_STR;
    m.api_level = {HOST_API_LEVEL_MAJOR, HOST_API_LEVEL_MINOR, 0};
    m.linear_memory_kb = 64;
    const char* reserved[] = {
        "0000180a-0000-1000-8000-00805f9b34fb",   // Device Information (SIG range)
        "6e400001-b5a3-f393-e0a9-e50e24dcca9e",   // BLE console (Nordic UART)
        "8e2f1f30-8b5d-4d7a-9a6e-4c9d6a8b1a01",   // 2FA challenge-response
        "cdc50001-b0a7-4e3d-9c82-5a6f1b3e9d2c",   // message transfer
    };
    for (const char* uuid : reserved) {
        m.capabilities.ble_service_uuids = {uuid};
        TEST_ASSERT_EQUAL_MESSAGE(static_cast<int>(CapabilityResult::BleServiceUuidConflict),
                                  static_cast<int>(CapabilityChecker::validate(m).result), uuid);
    }
    m.capabilities.ble_service_uuids = {"0ff0eedd-ccbb-aa99-8877-665544332211"};
    TEST_ASSERT_TRUE(CapabilityChecker::validate(m).ok());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_id_rule);
    RUN_TEST(test_namespace_prefix_from_id);
    RUN_TEST(test_default_namespace_wins_over_a_declared_one);
    RUN_TEST(test_validate_bounds_message_types);
    RUN_TEST(test_foreign_namespace_is_refused);
    RUN_TEST(test_validate_checks_the_binding);
    RUN_TEST(test_api_level_gate);
    RUN_TEST(test_api_level_gate_multi_digit);
    RUN_TEST(test_validate_refuses_newer_level);
    RUN_TEST(test_validate_refuses_reserved_ble_uuid);
    return UNITY_END();
}
