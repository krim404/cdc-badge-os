/**
 * \file
 * \brief Host tests for agentAuthWaived(): in the agent build only `DBG` and
 *        `BOOTLOADER` run without `AUTH`, and only while the badge has no PIN.
 */

#include <unity.h>

#include "serial_cmd/AgentAuthWaiver.h"

using cdc::serial::agentAuthWaived;

void setUp(void) {}
void tearDown(void) {}

static void test_waived_without_pin(void) {
    TEST_ASSERT_TRUE(agentAuthWaived("DBG", false));
    TEST_ASSERT_TRUE(agentAuthWaived("dbg", false));
    TEST_ASSERT_TRUE(agentAuthWaived("BOOTLOADER", false));
}

static void test_required_once_a_pin_is_set(void) {
    TEST_ASSERT_FALSE(agentAuthWaived("DBG", true));
    TEST_ASSERT_FALSE(agentAuthWaived("BOOTLOADER", true));
}

static void test_other_commands_never_waived(void) {
    static const char* const kOthers[] = {"NVS", "REBOOT", "FACTORYRESET", "DBGX", "DB", "", "LOGOUT"};
    for (const char* cmd : kOthers) {
        TEST_ASSERT_FALSE_MESSAGE(agentAuthWaived(cmd, false), cmd);
        TEST_ASSERT_FALSE_MESSAGE(agentAuthWaived(cmd, true), cmd);
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_waived_without_pin);
    RUN_TEST(test_required_once_a_pin_is_set);
    RUN_TEST(test_other_commands_never_waived);
    return UNITY_END();
}
