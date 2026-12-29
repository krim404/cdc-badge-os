/**
 * \file
 * \brief Host unit test for the log auth gate of cdc_log.
 *
 * Compiles components/cdc_log/src/cdc_log.cpp on the host and records what the
 * console output hook (the BLE transport) receives. INFO and DEBUG lines reach
 * a transport only while the auth-gate hook reports a session on it; WARN and
 * ERROR always do. The host sdkconfig.h leaves CONFIG_ESP_CONSOLE_UART unset,
 * as the shipped build does: no console function writes to stdout or reads
 * stdin, and echo follows the output route. A byte from the input hook is
 * reported as CONSOLE_ROUTE_HOOK input. USB CDC output goes to a fake
 * usb_cdc_write() over the TinyUSB stub tusb.h. Output held with
 * console_lock() reaches the transports without output of other threads
 * inside it, and the TinyUSB device task never waits for the lock.
 */

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <unistd.h>

#include "../../../components/cdc_log/src/cdc_log.cpp"

#include <unity.h>

static std::string s_usbOutput;
static int s_usbTimeouts = 0;  ///< Writes that would have waited for the host on the device.

/**
 * \brief Fake of usb_cdc_write(): takes what fits into the TX buffer and
 *        counts a timeout when the rest does not fit.
 */
size_t usb_cdc_write(const uint8_t* data, size_t len) {
    if (!tud_cdc_connected()) return 0;
    const size_t taken = len < s_fakeCdcWriteAvailable ? len : s_fakeCdcWriteAvailable;
    s_usbOutput.append(reinterpret_cast<const char*>(data), taken);
    s_fakeCdcWriteAvailable -= static_cast<uint32_t>(taken);
    if (taken < len) s_usbTimeouts++;
    return taken;
}

static thread_local bool s_inDeviceTask = false;

/** \brief Fake of usb_cdc_in_device_task(): set per test thread. */
bool usb_cdc_in_device_task(void) {
    return s_inDeviceTask;
}

/** \brief Time a holder keeps the console lock between two writes. */
static constexpr std::chrono::milliseconds kHoldMs{50};
/** \brief Longest time a holder keeps the console lock in a test. */
static constexpr std::chrono::milliseconds kHoldLimitMs{2000};

static std::string s_hookOutput;
static uint8_t s_openRoutes = 0;

static void captureOutput(const char* data, size_t len) {
    s_hookOutput.append(data, len);
}

static uint8_t openRoutes() {
    return s_openRoutes;
}

static bool hookReceived(const char* text) {
    return s_hookOutput.find(text) != std::string::npos;
}

/**
 * \brief Runs body with stdout redirected into a pipe.
 * \param body Code under test.
 * \return Bytes written to stdout while body ran.
 */
static std::string captureStdout(void (*body)()) {
    int pipeFds[2];
    TEST_ASSERT_EQUAL_INT(0, pipe(pipeFds));
    fflush(stdout);
    const int savedStdout = dup(STDOUT_FILENO);
    TEST_ASSERT_TRUE(savedStdout >= 0);
    dup2(pipeFds[1], STDOUT_FILENO);
    close(pipeFds[1]);
    body();
    fflush(stdout);
    dup2(savedStdout, STDOUT_FILENO);
    close(savedStdout);

    std::string captured;
    char chunk[256];
    ssize_t n;
    while ((n = read(pipeFds[0], chunk, sizeof(chunk))) > 0) captured.append(chunk, static_cast<size_t>(n));
    close(pipeFds[0]);
    return captured;
}

void setUp() {
    s_hookOutput.clear();
    s_openRoutes = 0;
    console_set_output_route(CONSOLE_ROUTE_ALL);
    console_register_output_hook(captureOutput);
    log_register_authgate_hook(openRoutes);
}

void tearDown() {}

static void test_no_session_drops_info_and_debug_at_hook() {
    LOG_I("T", "info line");
    LOG_D("T", "debug line");
    LOG_V("T", "verbose line");
    TEST_ASSERT_TRUE(s_hookOutput.empty());
}

static void test_no_gate_hook_drops_info_and_debug_at_hook() {
    log_register_authgate_hook(nullptr);
    LOG_I("T", "info line");
    LOG_D("T", "debug line");
    TEST_ASSERT_TRUE(s_hookOutput.empty());
}

static void test_warn_and_error_pass_without_session() {
    LOG_W("T", "warn line");
    LOG_E("T", "error line");
    TEST_ASSERT_TRUE(hookReceived("[W][T] warn line\r\n"));
    TEST_ASSERT_TRUE(hookReceived("[E][T] error line\r\n"));
}

static void test_session_on_usb_does_not_open_hook() {
    s_openRoutes = CONSOLE_ROUTE_USB;
    LOG_I("T", "info line");
    LOG_D("T", "debug line");
    TEST_ASSERT_TRUE(s_hookOutput.empty());
}

static void test_session_on_hook_passes_info_and_debug() {
    s_openRoutes = CONSOLE_ROUTE_HOOK;
    LOG_I("T", "info line");
    LOG_D("T", "debug line");
    TEST_ASSERT_TRUE(hookReceived("[I][T] info line\r\n"));
    TEST_ASSERT_TRUE(hookReceived("[D][T] debug line\r\n"));
}

static void test_session_does_not_widen_output_route() {
    s_openRoutes = CONSOLE_ROUTE_HOOK;
    console_set_output_route(CONSOLE_ROUTE_USB);
    LOG_I("T", "info line");
    TEST_ASSERT_TRUE(s_hookOutput.empty());
}

static void test_hex_dump_is_gated() {
    const uint8_t data[] = {0xDE, 0xAD, 0xBE, 0xEF, 0x01};
    log_hex("T", "blob", data, sizeof(data));
    TEST_ASSERT_TRUE(s_hookOutput.empty());

    s_openRoutes = CONSOLE_ROUTE_HOOK;
    log_hex("T", "blob", data, sizeof(data));
    TEST_ASSERT_TRUE(hookReceived("[D][T] blob (5 bytes):\r\n"));
    TEST_ASSERT_TRUE(hookReceived("[D][T]   DEADBEEF 01\r\n"));
}

static void test_control_characters_are_replaced() {
    LOG_W("T", "ssid %s", "a\x1b[2J\r\nb\x7f");
    TEST_ASSERT_TRUE(hookReceived("[W][T] ssid a?[2J??b?\r\n"));
    LOG_W("T", "name %s", "\xC2\x9B" "2J\x9B\xC3\xA4");  // C1 CSI, a stray byte, U+00E4
    TEST_ASSERT_TRUE(hookReceived("[W][T] name ?2J?\xC3\xA4\r\n"));
}

static void test_console_output_never_reaches_stdout() {
    const std::string written = captureStdout([] {
        log_register_authgate_hook([]() -> uint8_t { return CONSOLE_ROUTE_ALL; });
        LOG_E("T", "error line");
        LOG_I("T", "info line");
        console_print("reply\r\n");
        console_printf("%s\r\n", "formatted");
        console_putchar('x');
        console_flush();
    });
    TEST_ASSERT_EQUAL_STRING("", written.c_str());
    TEST_ASSERT_TRUE(hookReceived("[I][T] info line\r\n"));
    TEST_ASSERT_TRUE(hookReceived("reply\r\n"));
}

static void test_console_input_ignores_stdin() {
    int pipeFds[2];
    TEST_ASSERT_EQUAL_INT(0, pipe(pipeFds));
    TEST_ASSERT_EQUAL_INT(2, write(pipeFds[1], "X\n", 2));
    close(pipeFds[1]);
    const int savedStdin = dup(STDIN_FILENO);
    dup2(pipeFds[0], STDIN_FILENO);
    close(pipeFds[0]);
    clearerr(stdin);

    console_init();
    const bool available = console_available();
    const int c = console_getchar();

    dup2(savedStdin, STDIN_FILENO);
    close(savedStdin);
    clearerr(stdin);
    TEST_ASSERT_FALSE(available);
    TEST_ASSERT_EQUAL_INT(-1, c);
}

static std::string s_hookInput;

static bool hookInputAvailable() {
    return !s_hookInput.empty();
}

static int hookInputGetchar() {
    if (s_hookInput.empty()) return -1;
    const int c = static_cast<unsigned char>(s_hookInput[0]);
    s_hookInput.erase(0, 1);
    return c;
}

static void test_console_input_reports_hook_route() {
    console_init();
    s_hookInput = "P";
    console_register_input_hook(hookInputAvailable, hookInputGetchar);
    const int c = console_getchar();
    const uint8_t route = console_input_route();
    const int none = console_getchar();
    console_register_input_hook(nullptr, nullptr);
    TEST_ASSERT_EQUAL_INT('P', c);
    TEST_ASSERT_EQUAL_UINT8(CONSOLE_ROUTE_HOOK, route);
    TEST_ASSERT_EQUAL_INT(-1, none);
}

static void test_echo_follows_output_route() {
    console_set_output_route(CONSOLE_ROUTE_USB | CONSOLE_ROUTE_UART);
    console_putchar('a');
    TEST_ASSERT_TRUE(s_hookOutput.empty());

    console_set_output_route(CONSOLE_ROUTE_HOOK);
    console_putchar('\0');
    TEST_ASSERT_EQUAL_UINT(1, s_hookOutput.size());
    TEST_ASSERT_EQUAL_INT(0, s_hookOutput[0]);
}

static void test_stalled_usb_host_never_waits_again() {
    console_init();
    console_set_output_route(CONSOLE_ROUTE_USB);
    s_fakeCdcConnected = true;
    s_fakeCdcWriteAvailable = 8;
    s_usbOutput.clear();
    s_usbTimeouts = 0;

    LOG_W("T", "first line fills the buffer");
    TEST_ASSERT_EQUAL_INT(1, s_usbTimeouts);
    for (int i = 0; i < 100; i++) LOG_W("T", "dropped line");
    console_print("dropped reply\r\n");
    TEST_ASSERT_EQUAL_INT(1, s_usbTimeouts);
    TEST_ASSERT_EQUAL_UINT(8, s_usbOutput.size());

    s_fakeCdcWriteAvailable = 256;
    LOG_W("T", "host reads again");
    TEST_ASSERT_EQUAL_INT(1, s_usbTimeouts);
    TEST_ASSERT_TRUE(s_usbOutput.find("[W][T] host reads again\r\n") != std::string::npos);

    s_fakeCdcConnected = false;
}

static void test_held_console_keeps_other_output_out() {
    std::atomic<bool> held{false};
    std::thread holder([&] {
        const bool locked = console_lock();
        console_print("reply part one, ");
        held = true;
        std::this_thread::sleep_for(kHoldMs);
        console_print("part two\r\n");
        if (locked) console_unlock();
    });
    while (!held) std::this_thread::yield();
    LOG_W("T", "other task");
    holder.join();
    TEST_ASSERT_EQUAL_STRING("reply part one, part two\r\n[W][T] other task\r\n", s_hookOutput.c_str());
}

static void test_usb_device_task_never_waits_for_the_console() {
    std::atomic<bool> held{false};
    std::atomic<bool> done{false};
    std::atomic<bool> released{false};
    std::thread holder([&] {
        const bool locked = console_lock();
        held = true;
        const auto start = std::chrono::steady_clock::now();
        while (!done && std::chrono::steady_clock::now() - start < kHoldLimitMs) std::this_thread::yield();
        released = true;
        if (locked) console_unlock();
    });
    while (!held) std::this_thread::yield();
    s_inDeviceTask = true;
    LOG_W("T", "device task");
    s_inDeviceTask = false;
    const bool waited = released;
    done = true;
    holder.join();
    TEST_ASSERT_FALSE(waited);
    TEST_ASSERT_TRUE(hookReceived("[W][T] device task\r\n"));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_no_session_drops_info_and_debug_at_hook);
    RUN_TEST(test_no_gate_hook_drops_info_and_debug_at_hook);
    RUN_TEST(test_warn_and_error_pass_without_session);
    RUN_TEST(test_session_on_usb_does_not_open_hook);
    RUN_TEST(test_session_on_hook_passes_info_and_debug);
    RUN_TEST(test_session_does_not_widen_output_route);
    RUN_TEST(test_hex_dump_is_gated);
    RUN_TEST(test_control_characters_are_replaced);
    RUN_TEST(test_console_output_never_reaches_stdout);
    RUN_TEST(test_console_input_ignores_stdin);
    RUN_TEST(test_console_input_reports_hook_route);
    RUN_TEST(test_echo_follows_output_route);
    RUN_TEST(test_stalled_usb_host_never_waits_again);
    RUN_TEST(test_held_console_keeps_other_output_out);
    RUN_TEST(test_usb_device_task_never_waits_for_the_console);
    return UNITY_END();
}
