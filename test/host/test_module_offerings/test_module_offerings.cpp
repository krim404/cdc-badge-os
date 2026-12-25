/**
 * \file
 * \brief Host tests for the registries a module offers itself through: what a
 *        module withdraws in stop() (or never offers, because a disabled
 *        module is never started) is no longer reachable, and start() after
 *        stop() offers it again; the user's auto-type (typeString()) stops
 *        the background typing first, the background typing itself
 *        (typeStringUntil()) does not; auto-type types nothing while the user
 *        has to choose between several hosts.
 *
 * Runs the real ServiceRegistry, getKeyboard() and CommandRegistry.
 */

#include <unity.h>

#include <cstdarg>
#include <cstdio>
#include <string>

#include "cdc_core/IChallengeResponder.h"
#include "../../../components/cdc_core/src/ServiceRegistry.cpp"
#include "../../../components/cdc_core/src/IKeyboardProvider.cpp"
// Both sources define a file-static TAG.
#define TAG kCommandRegistryTag
#include "../../../components/serial_cmd/src/CommandRegistry.cpp"
#undef TAG

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

namespace cdc::serial {

static std::string g_console;

void Console::printf(const char* format, ...) {
    char buf[256];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);
    g_console += buf;
}

void Console::flush() {}

}  // namespace cdc::serial

using cdc::core::IChallengeResponder;
using cdc::core::IKeyboardProvider;
using cdc::core::ServiceRegistry;
using cdc::core::ServiceType;
using cdc::serial::getCommandRegistry;

namespace {

class FakeKeyboard : public IKeyboardProvider {
public:
    bool isConnected() const override { return true; }
    bool typeStringUntil(const char*, uint16_t, TypingStop stop, void*) override {
        ++typed;
        lastStop = stop;
        return true;
    }
    bool canTypeCodepoint(uint32_t) const override { return true; }
    bool typeChar(char) override { return true; }
    bool isBusy() const override { return false; }
    void cancel() override {}
    uint8_t typingHosts(TypingHost*, uint8_t) const override { return hosts; }

    uint8_t hosts = 0;
    int typed = 0;
    TypingStop lastStop = nullptr;
};

class FakeResponder : public IChallengeResponder {
public:
    int challengeResponse(const char*, const uint8_t*, size_t, uint8_t*) override { return -1; }
    int challengeResponseUsbSlot(const uint8_t*, size_t, uint8_t*, bool*) override { return -1; }
    bool usbSlotConfig(bool*) override { return false; }
};

FakeKeyboard g_bleKeyboard;
FakeKeyboard g_usbKeyboard;
FakeResponder g_responder;

int g_backgroundStops = 0;
int g_handlerCalls = 0;
void countingHandler(const char*) { g_handlerCalls++; }

constexpr const char* kGroup = "testmod";
constexpr const char* kOtherGroup = "othermod";

ServiceRegistry& services() { return ServiceRegistry::instance(); }

}  // namespace

void setUp(void) {
    services().withdraw<IKeyboardProvider>(ServiceType::KEYBOARD, &g_bleKeyboard);
    services().withdraw<IKeyboardProvider>(ServiceType::WIRED_KEYBOARD, &g_usbKeyboard);
    services().withdraw<IChallengeResponder>(ServiceType::CHALLENGE_RESPONDER, &g_responder);
    getCommandRegistry().unregisterModule(kGroup);
    getCommandRegistry().unregisterModule(kOtherGroup);
    cdc::serial::g_console.clear();
    g_handlerCalls = 0;
}

void tearDown(void) {}

static void test_withdrawn_service_is_gone_and_comes_back(void) {
    TEST_ASSERT_NULL(services().request<IChallengeResponder>(ServiceType::CHALLENGE_RESPONDER));

    services().provide<IChallengeResponder>(ServiceType::CHALLENGE_RESPONDER, &g_responder);
    TEST_ASSERT_EQUAL_PTR(&g_responder,
                          services().request<IChallengeResponder>(ServiceType::CHALLENGE_RESPONDER));

    services().withdraw<IChallengeResponder>(ServiceType::CHALLENGE_RESPONDER, &g_responder);
    TEST_ASSERT_NULL(services().request<IChallengeResponder>(ServiceType::CHALLENGE_RESPONDER));
    TEST_ASSERT_FALSE(services().isAvailable(ServiceType::CHALLENGE_RESPONDER));

    services().provide<IChallengeResponder>(ServiceType::CHALLENGE_RESPONDER, &g_responder);
    TEST_ASSERT_TRUE(services().isAvailable(ServiceType::CHALLENGE_RESPONDER));
}

static void test_withdraw_leaves_another_provider_in_place(void) {
    services().provide<IKeyboardProvider>(ServiceType::KEYBOARD, &g_bleKeyboard);
    services().withdraw<IKeyboardProvider>(ServiceType::KEYBOARD, &g_usbKeyboard);
    TEST_ASSERT_EQUAL_PTR(&g_bleKeyboard,
                          services().request<IKeyboardProvider>(ServiceType::KEYBOARD));
}

static void test_wired_keyboard_takes_precedence(void) {
    TEST_ASSERT_NULL(cdc::core::getKeyboard());

    services().provide<IKeyboardProvider>(ServiceType::KEYBOARD, &g_bleKeyboard);
    TEST_ASSERT_EQUAL_PTR(&g_bleKeyboard, cdc::core::getKeyboard());

    services().provide<IKeyboardProvider>(ServiceType::WIRED_KEYBOARD, &g_usbKeyboard);
    TEST_ASSERT_EQUAL_PTR(&g_usbKeyboard, cdc::core::getKeyboard());

    // The BLE module stops while USB runs: it never comes back on its own.
    services().withdraw<IKeyboardProvider>(ServiceType::KEYBOARD, &g_bleKeyboard);
    TEST_ASSERT_EQUAL_PTR(&g_usbKeyboard, cdc::core::getKeyboard());
    services().withdraw<IKeyboardProvider>(ServiceType::WIRED_KEYBOARD, &g_usbKeyboard);
    TEST_ASSERT_NULL(cdc::core::getKeyboard());
}

static void test_usb_stop_returns_to_running_ble_keyboard(void) {
    services().provide<IKeyboardProvider>(ServiceType::WIRED_KEYBOARD, &g_usbKeyboard);
    services().provide<IKeyboardProvider>(ServiceType::KEYBOARD, &g_bleKeyboard);
    TEST_ASSERT_EQUAL_PTR(&g_usbKeyboard, cdc::core::getKeyboard());

    services().withdraw<IKeyboardProvider>(ServiceType::WIRED_KEYBOARD, &g_usbKeyboard);
    TEST_ASSERT_EQUAL_PTR(&g_bleKeyboard, cdc::core::getKeyboard());
}

static void test_auto_type_stops_the_background_typing_first(void) {
    cdc::core::setBackgroundTypingStop([] { ++g_backgroundStops; });
    FakeKeyboard kb;
    TEST_ASSERT_TRUE(kb.typeStringUntil("a", 0, [](void*) { return false; }, nullptr));
    TEST_ASSERT_EQUAL_INT(0, g_backgroundStops);
    TEST_ASSERT_TRUE(kb.typeString("secret"));
    TEST_ASSERT_EQUAL_INT(1, g_backgroundStops);
    TEST_ASSERT_EQUAL_INT(2, kb.typed);
    TEST_ASSERT_TRUE(kb.lastStop == nullptr);
    cdc::core::setBackgroundTypingStop(nullptr);
}

static void test_auto_type_waits_for_the_choice_of_the_host(void) {
    FakeKeyboard kb;
    kb.hosts = 2;
    TEST_ASSERT_FALSE(kb.typeString("secret"));
    TEST_ASSERT_EQUAL_INT(0, kb.typed);
    kb.hosts = 1;
    TEST_ASSERT_TRUE(kb.typeString("secret"));
    TEST_ASSERT_EQUAL_INT(1, kb.typed);
}

static void test_unregistered_commands_are_unknown(void) {
    auto& reg = getCommandRegistry();
    const size_t base = reg.getCommandCount();
    TEST_ASSERT_TRUE(reg.registerCommand({"TESTA", "a", countingHandler, kGroup, false}));
    TEST_ASSERT_TRUE(reg.registerCommand({"TESTB", "b", countingHandler, kGroup, false}));
    TEST_ASSERT_TRUE(reg.registerCommand({"OTHER", "o", countingHandler, kOtherGroup, false}));
    TEST_ASSERT_TRUE(reg.processCommand("TESTA x"));
    TEST_ASSERT_EQUAL_INT(1, g_handlerCalls);

    reg.unregisterModule(kGroup);
    TEST_ASSERT_EQUAL_UINT(base + 1, reg.getCommandCount());
    TEST_ASSERT_FALSE(reg.processCommand("TESTA x"));
    TEST_ASSERT_FALSE(reg.processCommand("testb"));
    TEST_ASSERT_EQUAL_INT(1, g_handlerCalls);
    TEST_ASSERT_NOT_EQUAL(std::string::npos,
                          cdc::serial::g_console.find("Unknown command 'TESTA'"));

    TEST_ASSERT_TRUE(reg.processCommand("OTHER"));
    TEST_ASSERT_EQUAL_INT(2, g_handlerCalls);

    cdc::serial::g_console.clear();
    reg.showHelp();
    TEST_ASSERT_EQUAL(std::string::npos, cdc::serial::g_console.find("TESTA"));
    TEST_ASSERT_NOT_EQUAL(std::string::npos, cdc::serial::g_console.find("OTHER"));
}

static void test_commands_register_again_after_unregister(void) {
    auto& reg = getCommandRegistry();
    TEST_ASSERT_TRUE(reg.registerCommand({"TESTA", "a", countingHandler, kGroup, false}));
    reg.unregisterModule(kGroup);
    TEST_ASSERT_TRUE(reg.registerCommand({"TESTA", "a", countingHandler, kGroup, false}));
    TEST_ASSERT_TRUE(reg.processCommand("TESTA"));
    TEST_ASSERT_EQUAL_INT(1, g_handlerCalls);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_withdrawn_service_is_gone_and_comes_back);
    RUN_TEST(test_withdraw_leaves_another_provider_in_place);
    RUN_TEST(test_wired_keyboard_takes_precedence);
    RUN_TEST(test_usb_stop_returns_to_running_ble_keyboard);
    RUN_TEST(test_auto_type_stops_the_background_typing_first);
    RUN_TEST(test_auto_type_waits_for_the_choice_of_the_host);
    RUN_TEST(test_unregistered_commands_are_unknown);
    RUN_TEST(test_commands_register_again_after_unregister);
    return UNITY_END();
}
