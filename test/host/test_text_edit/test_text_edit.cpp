// Host unit tests for the keyboard editor's text logic (cdc_views/TextEdit):
//   - insert, backspace and delete work at the cursor, also mid-text and on
//     UTF-8 characters of two to four bytes, and wipe the freed bytes
//   - an insert beyond the byte limit or one the fits check refuses changes
//     nothing, also mid-text
//   - lines wrap after the last space, inside a word longer than a line, and
//     at a newline; an empty line follows a text that ends with a newline or
//     fills its last line
//   - locate() and offsetAt() move between offsets and line/column, the
//     column clamped to its line, as Up, Down, Home and End use them
// Run with: pio test -e native

#include <unity.h>

#include <cstring>

#include "../../../components/cdc_views/src/TextEdit.cpp"

using namespace cdc::ui::textedit;

namespace {

constexpr uint16_t kMax = 32;
char g_text[kMax + 1];
uint16_t g_len;

Buffer buffer(const char* initial, uint16_t maxLen = kMax, bool (*fits)(const char*) = nullptr) {
    std::memset(g_text, 0, sizeof(g_text));
    std::strcpy(g_text, initial);
    g_len = static_cast<uint16_t>(std::strlen(initial));
    return Buffer{g_text, &g_len, maxLen, fits};
}

bool noDigitNine(const char* text) {
    return std::strchr(text, '9') == nullptr;
}

/// \brief Whether every byte after the text up to the buffer end is zero.
bool tailWiped() {
    for (size_t i = g_len; i < sizeof(g_text); ++i) {
        if (g_text[i] != '\0') return false;
    }
    return true;
}

}  // namespace

void setUp() {}
void tearDown() {}

void test_insert_mid_text_with_multibyte() {
    const Buffer b = buffer("ac");
    uint16_t cursor = 1;
    TEST_ASSERT_TRUE(insert(b, &cursor, "\xC3\xB6"));  // ö
    TEST_ASSERT_EQUAL_STRING("a\xC3\xB6" "c", g_text);
    TEST_ASSERT_EQUAL_UINT16(3, cursor);
    TEST_ASSERT_TRUE(insert(b, &cursor, "\xE2\x82\xAC"));  // €
    TEST_ASSERT_TRUE(insert(b, &cursor, "\xF0\x9F\x98\x80"));  // 4-byte emoji
    TEST_ASSERT_EQUAL_STRING("a\xC3\xB6\xE2\x82\xAC\xF0\x9F\x98\x80" "c", g_text);
    TEST_ASSERT_EQUAL_UINT16(10, cursor);
    TEST_ASSERT_EQUAL_UINT16(11, g_len);
}

void test_cursor_steps_over_whole_characters() {
    buffer("a\xC3\xB6\xF0\x9F\x98\x80" "b");
    TEST_ASSERT_EQUAL_UINT16(1, nextChar(g_text, g_len, 0));
    TEST_ASSERT_EQUAL_UINT16(3, nextChar(g_text, g_len, 1));
    TEST_ASSERT_EQUAL_UINT16(7, nextChar(g_text, g_len, 3));
    TEST_ASSERT_EQUAL_UINT16(8, nextChar(g_text, g_len, 7));
    TEST_ASSERT_EQUAL_UINT16(8, nextChar(g_text, g_len, 8));
    TEST_ASSERT_EQUAL_UINT16(3, prevChar(g_text, 7));
    TEST_ASSERT_EQUAL_UINT16(1, prevChar(g_text, 3));
    TEST_ASSERT_EQUAL_UINT16(0, prevChar(g_text, 0));
}

void test_backspace_and_delete_at_cursor() {
    const Buffer b = buffer("a\xC3\xB6\xE2\x82\xAC" "c");
    uint16_t cursor = 6;  // after €
    TEST_ASSERT_TRUE(backspace(b, &cursor));
    TEST_ASSERT_EQUAL_STRING("a\xC3\xB6" "c", g_text);
    TEST_ASSERT_EQUAL_UINT16(3, cursor);
    TEST_ASSERT_TRUE(tailWiped());
    TEST_ASSERT_TRUE(deleteForward(b, 1));  // ö
    TEST_ASSERT_EQUAL_STRING("ac", g_text);
    TEST_ASSERT_TRUE(tailWiped());
    TEST_ASSERT_FALSE(deleteForward(b, 2));
    cursor = 0;
    TEST_ASSERT_FALSE(backspace(b, &cursor));
}

void test_limit_and_fits_refusal_mid_text() {
    Buffer b = buffer("abcd", 5);
    uint16_t cursor = 2;
    TEST_ASSERT_FALSE(insert(b, &cursor, "\xC3\xB6"));  // 6 bytes > 5
    TEST_ASSERT_EQUAL_STRING("abcd", g_text);
    TEST_ASSERT_EQUAL_UINT16(2, cursor);
    TEST_ASSERT_TRUE(insert(b, &cursor, "x"));
    TEST_ASSERT_EQUAL_STRING("abxcd", g_text);

    b = buffer("1234", kMax, noDigitNine);
    cursor = 2;
    TEST_ASSERT_FALSE(insert(b, &cursor, "9"));
    TEST_ASSERT_EQUAL_STRING("1234", g_text);
    TEST_ASSERT_EQUAL_UINT16(4, g_len);
    TEST_ASSERT_EQUAL_UINT16(2, cursor);
    TEST_ASSERT_TRUE(tailWiped());
    TEST_ASSERT_TRUE(insert(b, &cursor, "8"));
    TEST_ASSERT_EQUAL_STRING("12834", g_text);
}

void test_word_wrap_and_lines() {
    // cols 8: "hello " | "world"
    buffer("hello world");
    uint16_t s = 0;
    uint16_t e = 0;
    TEST_ASSERT_EQUAL_UINT16(2, lineCount(g_text, g_len, 8));
    TEST_ASSERT_TRUE(lineSpan(g_text, g_len, 8, 0, &s, &e));
    TEST_ASSERT_EQUAL_UINT16(0, s);
    TEST_ASSERT_EQUAL_UINT16(6, e);
    TEST_ASSERT_TRUE(lineSpan(g_text, g_len, 8, 1, &s, &e));
    TEST_ASSERT_EQUAL_UINT16(6, s);
    TEST_ASSERT_EQUAL_UINT16(11, e);
    TEST_ASSERT_FALSE(lineSpan(g_text, g_len, 8, 2, &s, &e));

    // A word longer than a line breaks inside; a full last line gets an empty one.
    buffer("abcdefgh");
    TEST_ASSERT_EQUAL_UINT16(3, lineCount(g_text, g_len, 4));
    TEST_ASSERT_TRUE(lineSpan(g_text, g_len, 4, 2, &s, &e));
    TEST_ASSERT_EQUAL_UINT16(8, s);
    TEST_ASSERT_EQUAL_UINT16(8, e);

    // Newlines end lines; a trailing newline opens an empty line.
    buffer("ab\n\ncd\n");
    TEST_ASSERT_EQUAL_UINT16(4, lineCount(g_text, g_len, 10));
    TEST_ASSERT_TRUE(lineSpan(g_text, g_len, 10, 1, &s, &e));
    TEST_ASSERT_EQUAL_UINT16(3, s);
    TEST_ASSERT_EQUAL_UINT16(4, e);

    buffer("");
    TEST_ASSERT_EQUAL_UINT16(1, lineCount(g_text, g_len, 10));

    // Multibyte characters count as one column each.
    buffer("\xC3\xA4\xC3\xB6\xC3\xBC\xC3\x9F");  // äöüß, 8 bytes, 4 characters
    TEST_ASSERT_EQUAL_UINT16(2, lineCount(g_text, g_len, 4));
    TEST_ASSERT_TRUE(lineSpan(g_text, g_len, 4, 0, &s, &e));
    TEST_ASSERT_EQUAL_UINT16(8, e);
}

void test_locate_and_offset_for_cursor_moves() {
    buffer("hello world");
    LineCol at = locate(g_text, g_len, 8, 8);  // "wo|rld"
    TEST_ASSERT_EQUAL_UINT16(1, at.line);
    TEST_ASSERT_EQUAL_UINT16(2, at.col);
    // Up keeps the column.
    TEST_ASSERT_EQUAL_UINT16(2, offsetAt(g_text, g_len, 8, 0, at.col));
    // Up from column 5 or more clamps before the hanging space.
    TEST_ASSERT_EQUAL_UINT16(5, offsetAt(g_text, g_len, 8, 0, 7));
    // Home and End of the last line.
    TEST_ASSERT_EQUAL_UINT16(6, offsetAt(g_text, g_len, 8, 1, 0));
    TEST_ASSERT_EQUAL_UINT16(11, offsetAt(g_text, g_len, 8, 1, 0xFFFF));
    // The end of the text sits on the last line.
    at = locate(g_text, g_len, 8, g_len);
    TEST_ASSERT_EQUAL_UINT16(1, at.line);
    TEST_ASSERT_EQUAL_UINT16(5, at.col);

    // After a trailing newline the cursor is on the empty last line.
    buffer("ab\n");
    at = locate(g_text, g_len, 10, 3);
    TEST_ASSERT_EQUAL_UINT16(1, at.line);
    TEST_ASSERT_EQUAL_UINT16(0, at.col);
    at = locate(g_text, g_len, 10, 2);
    TEST_ASSERT_EQUAL_UINT16(0, at.line);
    TEST_ASSERT_EQUAL_UINT16(2, at.col);
    // End of the first line stops before its newline.
    TEST_ASSERT_EQUAL_UINT16(2, offsetAt(g_text, g_len, 10, 0, 0xFFFF));

    // Columns count characters, offsets bytes.
    buffer("\xC3\xA4" "b\xC3\xB6");
    at = locate(g_text, g_len, 10, 3);
    TEST_ASSERT_EQUAL_UINT16(2, at.col);
    TEST_ASSERT_EQUAL_UINT16(3, offsetAt(g_text, g_len, 10, 0, 2));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_insert_mid_text_with_multibyte);
    RUN_TEST(test_cursor_steps_over_whole_characters);
    RUN_TEST(test_backspace_and_delete_at_cursor);
    RUN_TEST(test_limit_and_fits_refusal_mid_text);
    RUN_TEST(test_word_wrap_and_lines);
    RUN_TEST(test_locate_and_offset_for_cursor_moves);
    return UNITY_END();
}
