/**
 * \file
 * \brief Host tests of the CommandRegistry input modes and help output:
 *        the registry owns the binary streaming mode, ends it after its idle
 *        limit or with the owning transport's session and tells the owner, the
 *        rest of an ended multiline paste never reaches the shell,
 *        and HELP without a session lists only the commands that run without
 *        one. Also the shared number parsers of shell arguments, the signed
 *        one with the range of `TZ <offset>`.
 *
 * Runs the real CommandRegistry with the host build's feature flags
 * (FEATURE_SECURE_SERIAL off, per-command requiresAuth applies).
 */

#include <unity.h>

#include <cstdarg>
#include <cstdio>
#include <initializer_list>
#include <string>

#include "../../../components/serial_cmd/src/CommandRegistry.cpp"
#include "cdc_hal/IRtc.h"
#include "serial_cmd/SubCommand.h"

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

using cdc::serial::Command;
using cdc::serial::getCommandRegistry;
using cdc::serial::ICommandRegistry;

namespace {

constexpr const char* kGroup = "regtest";
constexpr uint8_t kUsb = 0x01;
constexpr uint8_t kBle = 0x02;
constexpr int64_t kIdleUs = ICommandRegistry::BYTE_MODE_IDLE_LIMIT_MS * 1000LL;

uint8_t g_transport = kUsb;
bool g_authenticated = false;
std::string g_bytes;
int g_ended = 0;

uint8_t currentTransport() { return g_transport; }
bool authenticated() { return g_authenticated; }
void collectByte(uint8_t b) { g_bytes += static_cast<char>(b); }
void onByteModeEnded() { g_ended++; }
void noop(const char*) {}
bool endsItself(const char*) {
    getCommandRegistry().setLineInterceptor(nullptr);
    return true;
}

}  // namespace

void setUp(void) {
    auto& reg = getCommandRegistry();
    reg.setTransportProvider(currentTransport);
    reg.setAuthProvider(authenticated);
    g_transport = kUsb;
    reg.setByteInterceptor(nullptr);
    s_fakeTimeUs += ICommandRegistry::PASTE_TAIL_QUIET_MS * 1000LL;
    bool dropped = false;
    reg.endPasteTail(dropped);
    reg.unregisterModule(kGroup);
    s_fakeTimeUs = 0;
    g_authenticated = false;
    g_bytes.clear();
    g_ended = 0;
    cdc::serial::g_console.clear();
}

void tearDown(void) {}

static void test_bytes_reach_only_the_owning_transport(void) {
    auto& reg = getCommandRegistry();
    reg.setByteInterceptor(collectByte, onByteModeEnded);
    TEST_ASSERT_TRUE(reg.feedByte('a'));
    g_transport = kBle;
    TEST_ASSERT_FALSE(reg.feedByte('b'));
    TEST_ASSERT_EQUAL_STRING("a", g_bytes.c_str());
}

static void test_idle_byte_mode_ends_and_tells_owner(void) {
    auto& reg = getCommandRegistry();
    reg.setByteInterceptor(collectByte, onByteModeEnded);

    s_fakeTimeUs = kIdleUs - 1;
    TEST_ASSERT_EQUAL_UINT8(0, reg.endExpiredByteMode());
    TEST_ASSERT_TRUE(reg.feedByte('x'));

    s_fakeTimeUs += kIdleUs - 1;
    TEST_ASSERT_EQUAL_UINT8(0, reg.endExpiredByteMode());
    s_fakeTimeUs += 1;
    TEST_ASSERT_EQUAL_UINT8(kUsb, reg.endExpiredByteMode());
    TEST_ASSERT_EQUAL_INT(1, g_ended);
    TEST_ASSERT_TRUE(reg.dropPasteTail('y'));  // the late rest of the payload is no command
    TEST_ASSERT_FALSE(reg.feedByte('y'));
    TEST_ASSERT_EQUAL_UINT8(0, reg.endExpiredByteMode());
    TEST_ASSERT_EQUAL_INT(1, g_ended);
}

static void test_session_end_ends_byte_mode_of_that_transport(void) {
    auto& reg = getCommandRegistry();
    reg.setByteInterceptor(collectByte, onByteModeEnded);
    reg.endInputModes(kBle);
    TEST_ASSERT_EQUAL_INT(0, g_ended);
    reg.endInputModes(kUsb);
    TEST_ASSERT_EQUAL_INT(1, g_ended);
    TEST_ASSERT_FALSE(reg.feedByte('z'));
}

static void test_interceptor_clearing_itself_is_not_an_end(void) {
    auto& reg = getCommandRegistry();
    reg.setByteInterceptor(collectByte, onByteModeEnded);
    reg.setByteInterceptor(nullptr);
    s_fakeTimeUs = 2 * kIdleUs;
    TEST_ASSERT_EQUAL_UINT8(0, reg.endExpiredByteMode());
    reg.endInputModes(kUsb);
    TEST_ASSERT_EQUAL_INT(0, g_ended);
}

static void test_byte_progress_counts_fed_bytes_past_the_end(void) {
    auto& reg = getCommandRegistry();
    reg.setByteInterceptor(collectByte, onByteModeEnded, 5);
    TEST_ASSERT_TRUE(reg.feedByte('a'));
    TEST_ASSERT_TRUE(reg.feedByte('b'));
    g_transport = kBle;
    TEST_ASSERT_FALSE(reg.feedByte('c'));
    g_transport = kUsb;
    s_fakeTimeUs = kIdleUs;
    TEST_ASSERT_EQUAL_UINT8(kUsb, reg.endExpiredByteMode());
    ICommandRegistry::ByteModeProgress progress = reg.byteModeProgress();
    TEST_ASSERT_EQUAL_UINT32(2, progress.received);
    TEST_ASSERT_EQUAL_UINT32(5, progress.expected);

    reg.setByteInterceptor(collectByte, onByteModeEnded, 7);
    progress = reg.byteModeProgress();
    TEST_ASSERT_EQUAL_UINT32(0, progress.received);
    TEST_ASSERT_EQUAL_UINT32(7, progress.expected);
}

/// A paste that ended early leaves its transport deaf until it is quiet.
static void test_rest_of_an_ended_paste_is_dropped(void) {
    constexpr int64_t kQuietUs = ICommandRegistry::PASTE_TAIL_QUIET_MS * 1000LL;
    auto& reg = getCommandRegistry();
    bool dropped = false;
    TEST_ASSERT_FALSE(reg.dropPasteTail('x'));

    g_authenticated = true;
    reg.setLineInterceptor(endsItself);
    TEST_ASSERT_TRUE(reg.processCommand("---"));
    TEST_ASSERT_TRUE(reg.dropPasteTail('T'));
    s_fakeTimeUs += kQuietUs - 1;
    TEST_ASSERT_EQUAL_UINT8(0, reg.endPasteTail(dropped));
    TEST_ASSERT_TRUE(reg.dropPasteTail('R'));  // renews the quiet time

    g_transport = kBle;
    TEST_ASSERT_FALSE(reg.dropPasteTail('x'));
    g_transport = kUsb;

    s_fakeTimeUs += kQuietUs;
    TEST_ASSERT_EQUAL_UINT8(kUsb, reg.endPasteTail(dropped));
    TEST_ASSERT_TRUE(dropped);
    TEST_ASSERT_FALSE(reg.dropPasteTail('x'));

    // An overlong line ends the mode through endInputModes(); line ends are no text.
    dropped = false;
    reg.setLineInterceptor(endsItself);
    TEST_ASSERT_TRUE(reg.endInputModes(kUsb));
    TEST_ASSERT_TRUE(reg.dropPasteTail('\n'));
    s_fakeTimeUs += kQuietUs;
    TEST_ASSERT_EQUAL_UINT8(kUsb, reg.endPasteTail(dropped));
    TEST_ASSERT_FALSE(dropped);
}

static void test_help_without_session_lists_only_open_commands(void) {
    auto& reg = getCommandRegistry();
    reg.registerCommand(Command{"OPENCMD", "open", noop, kGroup, false});
    reg.registerCommand(Command{"GATEDCMD", "gated", noop, kGroup, true});

    reg.showHelp();
    TEST_ASSERT_TRUE(cdc::serial::g_console.find("OPENCMD") != std::string::npos);
    TEST_ASSERT_TRUE(cdc::serial::g_console.find("GATEDCMD") == std::string::npos);

    cdc::serial::g_console.clear();
    g_authenticated = true;
    reg.showHelp();
    TEST_ASSERT_TRUE(cdc::serial::g_console.find("OPENCMD") != std::string::npos);
    TEST_ASSERT_TRUE(cdc::serial::g_console.find("GATEDCMD") != std::string::npos);
}

static void test_help_omits_group_without_visible_command(void) {
    auto& reg = getCommandRegistry();
    reg.registerCommand(Command{"GATEDCMD", "gated", noop, kGroup, true});
    reg.showHelp();
    TEST_ASSERT_TRUE(cdc::serial::g_console.find("[regtest]") == std::string::npos);
}

static void test_number_arg_rejects_typos_and_range(void) {
    using cdc::serial::parseNumberArg;
    unsigned long v = 7;
    TEST_ASSERT_FALSE(parseNumberArg("x", 10, v));
    TEST_ASSERT_FALSE(parseNumberArg("", 10, v));
    TEST_ASSERT_FALSE(parseNumberArg("5x", 10, v));
    TEST_ASSERT_FALSE(parseNumberArg("-1", 10, v));
    TEST_ASSERT_FALSE(parseNumberArg("+1", 10, v));
    TEST_ASSERT_FALSE(parseNumberArg("10", 10, v));
    TEST_ASSERT_FALSE(parseNumberArg("99999999999999999999999", 10, v));
    TEST_ASSERT_FALSE(parseNumberArg("3 4", 10, v));
    TEST_ASSERT_EQUAL_UINT32(7, v);

    TEST_ASSERT_TRUE(parseNumberArg(" 9 ", 10, v));
    TEST_ASSERT_EQUAL_UINT32(9, v);
    TEST_ASSERT_TRUE(parseNumberArg("0", 10, v));
    TEST_ASSERT_EQUAL_UINT32(0, v);
}

static void test_number_arg_returns_rest(void) {
    using cdc::serial::parseNumberArg;
    unsigned long v = 0;
    const char* rest = nullptr;
    TEST_ASSERT_TRUE(parseNumberArg("12  out pull_up", 40, v, &rest));
    TEST_ASSERT_EQUAL_UINT32(12, v);
    TEST_ASSERT_EQUAL_STRING("out pull_up", rest);
    TEST_ASSERT_TRUE(parseNumberArg("12", 40, v, &rest));
    TEST_ASSERT_EQUAL_STRING("", rest);
    TEST_ASSERT_FALSE(parseNumberArg("12,1", 40, v, &rest));
}

/// The argument of `TZ <offset>`: signed hours within the RTC's range.
static void test_signed_arg_timezone_offset(void) {
    using cdc::serial::parseSignedArg;
    constexpr long MIN = cdc::hal::TZ_OFFSET_MIN_HOURS;
    constexpr long MAX = cdc::hal::TZ_OFFSET_MAX_HOURS;
    long v = 99;
    for (const char* bad : {"", " ", "+", "-", "x", "2h", "+-2", "1.5", "2 3", "-13", "+15", "15",
                            "99999999999999999999999", "-99999999999999999999999"}) {
        TEST_ASSERT_FALSE_MESSAGE(parseSignedArg(bad, MIN, MAX, v), bad);
    }
    TEST_ASSERT_EQUAL_INT32(99, v);

    TEST_ASSERT_TRUE(parseSignedArg("+2", MIN, MAX, v));
    TEST_ASSERT_EQUAL_INT32(2, v);
    TEST_ASSERT_TRUE(parseSignedArg(" -5 ", MIN, MAX, v));
    TEST_ASSERT_EQUAL_INT32(-5, v);
    TEST_ASSERT_TRUE(parseSignedArg("0", MIN, MAX, v));
    TEST_ASSERT_EQUAL_INT32(0, v);
    TEST_ASSERT_TRUE(parseSignedArg("-12", MIN, MAX, v));
    TEST_ASSERT_EQUAL_INT32(MIN, v);
    TEST_ASSERT_TRUE(parseSignedArg("+14", MIN, MAX, v));
    TEST_ASSERT_EQUAL_INT32(MAX, v);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_bytes_reach_only_the_owning_transport);
    RUN_TEST(test_idle_byte_mode_ends_and_tells_owner);
    RUN_TEST(test_session_end_ends_byte_mode_of_that_transport);
    RUN_TEST(test_interceptor_clearing_itself_is_not_an_end);
    RUN_TEST(test_byte_progress_counts_fed_bytes_past_the_end);
    RUN_TEST(test_rest_of_an_ended_paste_is_dropped);
    RUN_TEST(test_help_without_session_lists_only_open_commands);
    RUN_TEST(test_help_omits_group_without_visible_command);
    RUN_TEST(test_number_arg_rejects_typos_and_range);
    RUN_TEST(test_number_arg_returns_rest);
    RUN_TEST(test_signed_arg_timezone_offset);
    return UNITY_END();
}
