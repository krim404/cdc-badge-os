/**
 * \file
 * \brief Host unit test for the shell line editor (cdc::serial::LineEditor).
 *
 * Compiles components/serial_cmd/src/LineEditor.cpp and the CP437 codec on the
 * host. Each console transport (USB CDC, BLE, UART0) owns one LineEditor:
 * bytes fed to one editor, interleaved with bytes of the others, never change
 * another transport's line, escape parser or UTF-8 decoder. The line holds
 * CP437 and echoes UTF-8. The echo of an `AUTH` argument is masked however
 * the line starts.
 */

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "../../../components/serial_cmd/src/LineEditor.cpp"

#include <string>
#include <unity.h>

namespace cdc::serial {

static std::string g_echo;

void Console::print(const char* str) {
    g_echo += str;
}

void Console::putchar(char c) {
    g_echo += c;
}

}  // namespace cdc::serial

using cdc::serial::LineEditor;
using cdc::serial::g_echo;
using Event = LineEditor::Event;

/**
 * \brief Feeds bytes to an editor and returns the event of the last byte.
 * \param editor Editor under test.
 * \param bytes Input bytes.
 * \return Event the last byte completed.
 */
static Event feedAll(LineEditor& editor, const std::string& bytes) {
    Event last = Event::NONE;
    for (unsigned char c : bytes) last = editor.feed(c);
    return last;
}

void setUp(void) {
    g_echo.clear();
}

void tearDown(void) {}

static void test_interleaved_transports_keep_their_lines(void) {
    LineEditor usb;
    LineEditor ble;
    LineEditor uart;
    const std::string usbLine = "SET_NAME usb";
    const std::string bleLine = "PING";
    const std::string uartLine = "VERSION";
    for (size_t i = 0; i < usbLine.size(); i++) {
        TEST_ASSERT_TRUE(usb.feed(usbLine[i]) == Event::NONE);
        if (i < bleLine.size()) TEST_ASSERT_TRUE(ble.feed(bleLine[i]) == Event::NONE);
        if (i < uartLine.size()) TEST_ASSERT_TRUE(uart.feed(uartLine[i]) == Event::NONE);
    }
    TEST_ASSERT_TRUE(ble.feed('\r') == Event::SUBMIT);
    TEST_ASSERT_EQUAL_STRING("PING", ble.buffer());
    TEST_ASSERT_TRUE(usb.feed('\n') == Event::SUBMIT);
    TEST_ASSERT_EQUAL_STRING("SET_NAME usb", usb.buffer());
    TEST_ASSERT_TRUE(uart.feed('\r') == Event::SUBMIT);
    TEST_ASSERT_EQUAL_STRING("VERSION", uart.buffer());
}

static void test_escape_state_stays_per_transport(void) {
    LineEditor usb;
    LineEditor ble;
    TEST_ASSERT_TRUE(feedAll(ble, "\x1b[") == Event::NONE);
    TEST_ASSERT_TRUE(feedAll(usb, "A\r") == Event::SUBMIT);
    TEST_ASSERT_EQUAL_STRING("A", usb.buffer());
    TEST_ASSERT_TRUE(ble.feed('A') == Event::HISTORY_OLDER);

    TEST_ASSERT_TRUE(feedAll(ble, "\x1b[B") == Event::HISTORY_NEWER);
    TEST_ASSERT_TRUE(feedAll(ble, "\x1bxY\r") == Event::SUBMIT);
    TEST_ASSERT_EQUAL_STRING("Y", ble.buffer());
}

static void test_utf8_state_stays_per_transport(void) {
    LineEditor usb;
    LineEditor ble;
    ble.feed(0xC3);
    TEST_ASSERT_TRUE(feedAll(usb, "AUTH 1\r") == Event::SUBMIT);
    TEST_ASSERT_EQUAL_STRING("AUTH 1", usb.buffer());
    TEST_ASSERT_TRUE(feedAll(ble, "\xA4\r") == Event::SUBMIT);
    TEST_ASSERT_EQUAL_STRING("\x84", ble.buffer());
}

static void test_utf8_line_returns_as_utf8(void) {
    static const char kTyped[] = "FN:J\xC3\xBCrgen M\xC3\xBC\xC3\x9Fig \xC3\x84\xC3\x96\xC3\x9C";
    LineEditor editor;
    TEST_ASSERT_TRUE(feedAll(editor, std::string(kTyped) + "\r") == Event::SUBMIT);
    TEST_ASSERT_EQUAL_STRING(kTyped, cdc::core::cp437::toUtf8(editor.buffer()).c_str());
}

static void test_echo_is_utf8(void) {
    static const char kTyped[] = "N\xC3\xA4he \xC3\x9F";
    LineEditor editor;
    feedAll(editor, kTyped);
    TEST_ASSERT_EQUAL_STRING(kTyped, g_echo.c_str());
    g_echo.clear();
    editor.replace("\x84");
    TEST_ASSERT_EQUAL_STRING("\b \b\b \b\b \b\b \b\b \b\b \b\xC3\xA4", g_echo.c_str());
}

static void test_auth_argument_is_masked(void) {
    static const char* const kLines[] = {"AUTH 1234", "  auth 1234", "Auth  1234"};
    for (const char* line : kLines) {
        LineEditor editor;
        g_echo.clear();
        feedAll(editor, line);
        TEST_ASSERT_EQUAL_MESSAGE(std::string::npos, g_echo.find('1'), line);
        TEST_ASSERT_NOT_EQUAL_MESSAGE(std::string::npos, g_echo.find("****"), line);
    }

    LineEditor other;
    g_echo.clear();
    feedAll(other, "AUTHX 12");
    TEST_ASSERT_EQUAL_STRING("AUTHX 12", g_echo.c_str());
}

static void test_auth_line_detection(void) {
    TEST_ASSERT_TRUE(LineEditor::isAuthLine("AUTH 1234"));
    TEST_ASSERT_TRUE(LineEditor::isAuthLine(" auth"));
    TEST_ASSERT_TRUE(LineEditor::isAuthLine("\tAUTH\t1"));
    TEST_ASSERT_FALSE(LineEditor::isAuthLine("AUTHX"));
    TEST_ASSERT_FALSE(LineEditor::isAuthLine("UTH 1234"));
    TEST_ASSERT_FALSE(LineEditor::isAuthLine(""));
}

static void test_overlong_line_is_marked_and_wiped(void) {
    LineEditor editor;
    TEST_ASSERT_TRUE(feedAll(editor, std::string(LineEditor::CAPACITY + 10, 'Z') + "\r") == Event::SUBMIT);
    TEST_ASSERT_TRUE(editor.overflowed());
    editor.clear();
    TEST_ASSERT_FALSE(editor.overflowed());
    TEST_ASSERT_TRUE(feedAll(editor, "PING\r") == Event::SUBMIT);
    TEST_ASSERT_EQUAL_STRING("PING", editor.buffer());
}

static void test_ctrl_c_cancels_and_wipes(void) {
    LineEditor editor;
    TEST_ASSERT_TRUE(feedAll(editor, "AUTH 12\x03") == Event::CANCEL);
    TEST_ASSERT_TRUE(feedAll(editor, "\r") == Event::SUBMIT);
    TEST_ASSERT_EQUAL_STRING("", editor.buffer());
}

static void test_replace_shows_new_line(void) {
    LineEditor editor;
    feedAll(editor, "ab");
    g_echo.clear();
    editor.replace("STATUS");
    TEST_ASSERT_EQUAL_STRING("\b \b\b \bSTATUS", g_echo.c_str());
    TEST_ASSERT_TRUE(editor.feed('\r') == Event::SUBMIT);
    TEST_ASSERT_EQUAL_STRING("STATUS", editor.buffer());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_interleaved_transports_keep_their_lines);
    RUN_TEST(test_escape_state_stays_per_transport);
    RUN_TEST(test_utf8_state_stays_per_transport);
    RUN_TEST(test_echo_is_utf8);
    RUN_TEST(test_utf8_line_returns_as_utf8);
    RUN_TEST(test_auth_argument_is_masked);
    RUN_TEST(test_auth_line_detection);
    RUN_TEST(test_overlong_line_is_marked_and_wiped);
    RUN_TEST(test_ctrl_c_cancels_and_wipes);
    RUN_TEST(test_replace_shows_new_line);
    return UNITY_END();
}
