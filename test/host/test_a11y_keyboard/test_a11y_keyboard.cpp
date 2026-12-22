// Host unit tests for the speech output transport KBD
// (components/serial_cmd/src/A11yKeyboard.h):
//   - typedText() never hands a control character to the keyboard: line
//     breaks become ". ", tabs, escapes, carriage returns, DEL and C1
//     controls become spaces, invalid UTF-8 is left out, other characters
//     stay; a full buffer cuts at a character boundary and stays terminated
//   - KeyboardPause: after the user's auto-type the transport stays paused
//     until the screen is repeated on request, then types again
// Run with: pio test -e native

#include "../../../components/serial_cmd/src/A11yKeyboard.h"

#include <unity.h>

using cdc::serial::a11y::KeyboardPause;
using cdc::serial::a11y::typedText;

void setUp() {}
void tearDown() {}

/** \brief Whether \p s holds a byte below 0x20 or DEL. */
static bool hasControlByte(const char* s) {
    for (; *s; ++s) {
        const unsigned char c = static_cast<unsigned char>(*s);
        if (c < 0x20 || c == 0x7F) return true;
    }
    return false;
}

static void test_lines_join_without_a_control_key() {
    char out[64];
    typedText("Settings\nList, 3 entries\n", out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("Settings. List, 3 entries. ", out);
}

static void test_control_characters_become_spaces() {
    char out[64];
    typedText("a\tb\x1B" "c\rd\x7F" "e\xC2\x85" "f\n", out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("a b c d e f. ", out);
    TEST_ASSERT_FALSE(hasControlByte(out));
}

static void test_invalid_utf8_is_left_out_and_text_stays() {
    char out[64];
    typedText("gr\xC3\xBC\xFF\xC3n", out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("gr\xC3\xBCn", out);
}

static void test_full_buffer_cuts_at_a_character() {
    char out[5];
    TEST_ASSERT_EQUAL_UINT(3, typedText("abc\xC3\xBC", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("abc", out);
    char tiny[4];
    typedText("ab\ncd", tiny, sizeof(tiny));
    TEST_ASSERT_EQUAL_STRING("ab", tiny);
}

static void test_pause_lasts_until_the_screen_is_repeated() {
    KeyboardPause pause;
    TEST_ASSERT_FALSE(pause.check(7));
    pause.start(7);
    TEST_ASSERT_TRUE(pause.check(7));
    TEST_ASSERT_TRUE(pause.check(7));
    TEST_ASSERT_FALSE(pause.check(8));
    TEST_ASSERT_FALSE(pause.check(8));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_lines_join_without_a_control_key);
    RUN_TEST(test_control_characters_become_spaces);
    RUN_TEST(test_invalid_utf8_is_left_out_and_text_stays);
    RUN_TEST(test_full_buffer_cuts_at_a_character);
    RUN_TEST(test_pause_lasts_until_the_screen_is_repeated);
    return UNITY_END();
}
