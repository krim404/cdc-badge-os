/**
 * \file
 * \brief Host unit test for the plugin message-type policy.
 *
 * Direct unit test: includes the real header-only policy from
 * components/plugin_manager that host_msg_register_handler,
 * host_msg_send_interactive and host_msg_send apply.
 */

#include "../../../components/plugin_manager/include/plugin_manager/MsgTypePolicy.h"

#include <string>
#include <vector>
#include <unity.h>

using namespace cdc::plugin_manager;

void setUp(void) {}
void tearDown(void) {}

static void test_declared_type_is_allowed(void) {
    const std::vector<std::string> declared = {"text/plain", "image/jpeg"};
    TEST_ASSERT_TRUE(pluginMsgTypeAllowed(declared, "text/plain"));
    TEST_ASSERT_TRUE(pluginMsgTypeAllowed(declared, "image/jpeg"));
}

static void test_undeclared_type_is_rejected(void) {
    const std::vector<std::string> declared = {"text/plain"};
    TEST_ASSERT_FALSE(pluginMsgTypeAllowed(declared, "image/jpeg"));
    TEST_ASSERT_FALSE(pluginMsgTypeAllowed(declared, "text/plain2"));
    TEST_ASSERT_FALSE(pluginMsgTypeAllowed(declared, "text/"));
    TEST_ASSERT_FALSE(pluginMsgTypeAllowed(declared, ""));
    TEST_ASSERT_FALSE(pluginMsgTypeAllowed(declared, nullptr));
    TEST_ASSERT_FALSE(pluginMsgTypeAllowed({}, "text/plain"));
}

static void test_system_types_are_reserved(void) {
    const std::vector<std::string> declared = {
        "text/vcard", "application/pgp-keys", "application/pgp-signature", "TEXT/VCARD"};
    for (const char* t : SYSTEM_MSG_TYPES) {
        TEST_ASSERT_TRUE(isSystemMsgType(t));
        TEST_ASSERT_FALSE(pluginMsgTypeAllowed(declared, t));
    }
    TEST_ASSERT_TRUE(isSystemMsgType("Text/VCard"));
    TEST_ASSERT_FALSE(pluginMsgTypeAllowed(declared, "TEXT/VCARD"));
    TEST_ASSERT_FALSE(isSystemMsgType("text/plain"));
    TEST_ASSERT_FALSE(isSystemMsgType(nullptr));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_declared_type_is_allowed);
    RUN_TEST(test_undeclared_type_is_rejected);
    RUN_TEST(test_system_types_are_reserved);
    return UNITY_END();
}
