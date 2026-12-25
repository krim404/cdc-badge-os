/**
 * \file
 * \brief Host unit test for the string helpers in cdc_core/StringUtils.h.
 *
 * nextToken: a token that does not fit the output buffer yields `nullptr` and
 * an empty buffer, never a shortened token; `nullptr` propagates through a
 * chain of calls; a missing token yields an empty buffer and a non-null cursor.
 *
 * decodeUtf8: accepts exactly the sequences RFC 3629 allows and rejects
 * malformed, truncated, overlong, surrogate and out-of-range ones.
 * utf8PrefixLen: never cuts a multi-byte character.
 * forEachLine: splits at '\n', keeps empty lines between two breaks, starts no
 * line after a final break, and stops when the visitor returns false.
 * encodeUtf8: writes the RFC 3629 form of every code point and nothing for a
 * surrogate or one past U+10FFFF. utf8CharCount: counts characters, not bytes.
 * sameConversions: two printf formats match when their conversions (flags,
 * width, precision, length, type, "%%") are the same in the same order
 * and neither has a '%' outside of them; "%n" is no conversion.
 */

#include "cdc_core/StringUtils.h"

#include <cstring>
#include <string>
#include <unity.h>

using cdc::core::decodeUtf8;
using cdc::core::forEachLine;
using cdc::core::nextToken;
using cdc::core::utf8PrefixLen;

void setUp(void) {}
void tearDown(void) {}

static void test_tokens_and_end_of_input(void) {
    char a[8];
    char b[8];
    char c[8];
    const char* p = nextToken("  one two ", a, sizeof(a));
    p = nextToken(p, b, sizeof(b));
    p = nextToken(p, c, sizeof(c));
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_STRING("one", a);
    TEST_ASSERT_EQUAL_STRING("two", b);
    TEST_ASSERT_EQUAL_STRING("", c);
}

static void test_exact_fit_is_accepted(void) {
    char out[5];
    const char* p = nextToken("ABCD next", out, sizeof(out));
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_STRING("ABCD", out);
    TEST_ASSERT_EQUAL_STRING(" next", p);
}

static void test_overlong_token_is_rejected(void) {
    char out[5];
    const char* p = nextToken("ABCDE next", out, sizeof(out));
    TEST_ASSERT_NULL(p);
    TEST_ASSERT_EQUAL_STRING("", out);
}

static void test_failure_propagates_through_chain(void) {
    char a[4];
    char b[8];
    const char* p = nextToken("toolong b", a, sizeof(a));
    p = nextToken(p, b, sizeof(b));
    TEST_ASSERT_NULL(p);
    TEST_ASSERT_EQUAL_STRING("", b);
}

static void test_escaped_space_counts_as_one_char(void) {
    char out[4];
    TEST_ASSERT_NOT_NULL(nextToken("a\\ b", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("a b", out);
    TEST_ASSERT_NULL(nextToken("a\\ bc", out, sizeof(out)));
}

static void test_trailing_backslash_is_kept(void) {
    char out[8];
    TEST_ASSERT_NOT_NULL(nextToken("a\\", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("a\\", out);
}

static void test_decode_valid_sequences(void) {
    struct Case {
        const char* text;
        size_t len;
        uint32_t cp;
    };
    const Case cases[] = {
        {"A", 1, 0x41},
        {"\xC2\x80", 2, 0x80},                // smallest 2-byte
        {"\xC3\x9F", 2, 0xDF},                // sharp s
        {"\xE0\xA0\x80", 3, 0x800},           // smallest 3-byte
        {"\xED\x9F\xBF", 3, 0xD7FF},          // below the surrogates
        {"\xEF\xBF\xBF", 3, 0xFFFF},
        {"\xF0\x90\x80\x80", 4, 0x10000},     // smallest 4-byte
        {"\xF4\x8F\xBF\xBF", 4, 0x10FFFF},    // largest code point
    };
    for (const Case& c : cases) {
        uint32_t cp = 0;
        TEST_ASSERT_EQUAL_size_t(c.len, decodeUtf8(c.text, &cp));
        TEST_ASSERT_EQUAL_HEX32(c.cp, cp);
    }
}

static void test_decode_rejects_invalid_sequences(void) {
    const char* cases[] = {
        "",                       // terminator
        "\x80",                   // lone continuation byte
        "\xC3",                   // truncated
        "\xC3" "A",               // continuation byte missing
        "\xE1" "e1",              // CP437 sharp s followed by ASCII
        "\xC0\x80", "\xC1\x81",  // overlong 2-byte
        "\xE0\x9F\xBF",           // overlong 3-byte
        "\xF0\x8F\xBF\xBF",       // overlong 4-byte
        "\xED\xA0\x80",           // surrogate
        "\xF4\x90\x80\x80",       // above U+10FFFF
        "\xF5\x80\x80\x80",       // invalid lead byte
        "\xFF",
    };
    for (const char* c : cases) {
        uint32_t cp = 0;
        TEST_ASSERT_EQUAL_size_t(0, decodeUtf8(c, &cp));
    }
}

static void test_prefix_keeps_whole_characters(void) {
    const char* text = "a\xC3\xA4" "b";   // a, a-umlaut, b
    TEST_ASSERT_EQUAL_size_t(0, utf8PrefixLen(text, 0));
    TEST_ASSERT_EQUAL_size_t(1, utf8PrefixLen(text, 1));
    TEST_ASSERT_EQUAL_size_t(1, utf8PrefixLen(text, 2));
    TEST_ASSERT_EQUAL_size_t(3, utf8PrefixLen(text, 3));
    TEST_ASSERT_EQUAL_size_t(4, utf8PrefixLen(text, 4));
    TEST_ASSERT_EQUAL_size_t(4, utf8PrefixLen(text, 100));
}

static void test_terminal_copy_replaces_controls_and_bad_bytes(void) {
    char out[33];
    // ESC sequence, CR LF, DEL, C1 CSI (U+009B), raw C1 byte, CP437 byte.
    cdc::core::copyTerminalSafe("a\x1b[2J\r\nb\x7f\xC2\x9B\x9B\xE1z", out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("a?[2J??b????z", out);

    cdc::core::copyTerminalSafe("Caf\xC3\xA9 \xF0\x9F\x98\x80", out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("Caf\xC3\xA9 \xF0\x9F\x98\x80", out);
}

static void test_terminal_copy_cuts_at_character_boundary(void) {
    char out[5];
    cdc::core::copyTerminalSafe("ab\xC3\xA4\xC3\xA4", out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("ab\xC3\xA4", out);
    char one[1];
    cdc::core::copyTerminalSafe("abc", one, sizeof(one));
    TEST_ASSERT_EQUAL_STRING("", one);
}

/** \brief The lines forEachLine() visits in \p text, each followed by '|'. */
static std::string visitedLines(const char* text) {
    std::string out;
    forEachLine(text, [&out](const char* line, size_t len) {
        out.append(line, len).append("|");
        return true;
    });
    return out;
}

static void test_lines_split_at_breaks(void) {
    TEST_ASSERT_EQUAL_STRING("", visitedLines(nullptr).c_str());
    TEST_ASSERT_EQUAL_STRING("", visitedLines("").c_str());
    TEST_ASSERT_EQUAL_STRING("one|", visitedLines("one").c_str());
    TEST_ASSERT_EQUAL_STRING("one|", visitedLines("one\n").c_str());
    TEST_ASSERT_EQUAL_STRING("one||three|", visitedLines("one\n\nthree").c_str());
    TEST_ASSERT_EQUAL_STRING("|two|", visitedLines("\ntwo\n").c_str());
}

static void test_lines_stop_when_the_visitor_stops(void) {
    int seen = 0;
    TEST_ASSERT_FALSE(forEachLine("a\nb\nc", [&seen](const char*, size_t) { return ++seen < 2; }));
    TEST_ASSERT_EQUAL_INT(2, seen);
    TEST_ASSERT_TRUE(forEachLine("a\nb", [](const char*, size_t) { return true; }));
}

static void test_encode_writes_rfc3629_forms(void) {
    char out[cdc::core::UTF8_MAX_BYTES];
    TEST_ASSERT_EQUAL_size_t(1, cdc::core::encodeUtf8('A', out));
    TEST_ASSERT_EQUAL_MEMORY("A", out, 1);
    TEST_ASSERT_EQUAL_size_t(2, cdc::core::encodeUtf8(0xE4, out));
    TEST_ASSERT_EQUAL_MEMORY("\xC3\xA4", out, 2);
    TEST_ASSERT_EQUAL_size_t(3, cdc::core::encodeUtf8(0x20AC, out));
    TEST_ASSERT_EQUAL_MEMORY("\xE2\x82\xAC", out, 3);
    TEST_ASSERT_EQUAL_size_t(4, cdc::core::encodeUtf8(0x1F600, out));
    TEST_ASSERT_EQUAL_MEMORY("\xF0\x9F\x98\x80", out, 4);
    TEST_ASSERT_EQUAL_size_t(0, cdc::core::encodeUtf8(0xD800, out));
    TEST_ASSERT_EQUAL_size_t(0, cdc::core::encodeUtf8(0x110000, out));
}

static void test_char_count_counts_characters(void) {
    const char* text = "a\xC3\xA4\xE2\x82\xAC";
    TEST_ASSERT_EQUAL_size_t(3, cdc::core::utf8CharCount(text, strlen(text)));
    TEST_ASSERT_EQUAL_size_t(0, cdc::core::utf8CharCount(text, 0));
}

static void test_formats_compare_by_their_conversions(void) {
    using cdc::core::sameConversions;
    TEST_ASSERT_TRUE(sameConversions("Day %u", "Tag %u"));
    TEST_ASSERT_TRUE(sameConversions("%s, %u of %u", "%s, %u von %u"));
    TEST_ASSERT_TRUE(sameConversions("battery %u%%", "Akku %u%%"));
    TEST_ASSERT_TRUE(sameConversions("%-5.2lf %*d", "x %-5.2lf y %*d"));
    TEST_ASSERT_TRUE(sameConversions("no args", "keine"));
    TEST_ASSERT_FALSE(sameConversions("Day %u", "Tag %s"));
    TEST_ASSERT_FALSE(sameConversions("%s, %u", "%u, %s"));
    TEST_ASSERT_FALSE(sameConversions("Day %u", "Tag"));
    TEST_ASSERT_FALSE(sameConversions("%u%%", "%u"));
    TEST_ASSERT_FALSE(sameConversions("%02u", "%2u"));
    TEST_ASSERT_TRUE(sameConversions("100% sure", "100% sicher"));
    for (const char* b : {"%s%n", "%s%.n", "%s%.s", "%s%S", "%s%'n", "%s%5-n", "%s%lhn", "%s%1$s", "%s% %%n", "%s%"}) {
        TEST_ASSERT_FALSE_MESSAGE(sameConversions("%s", b), b);
    }
    TEST_ASSERT_FALSE(sameConversions("%n", "%n"));
}

static void test_hex_digits_and_ascii_case(void) {
    using cdc::core::hexDigitValue;
    TEST_ASSERT_EQUAL_INT(0, hexDigitValue('0'));
    TEST_ASSERT_EQUAL_INT(9, hexDigitValue('9'));
    TEST_ASSERT_EQUAL_INT(10, hexDigitValue('a'));
    TEST_ASSERT_EQUAL_INT(15, hexDigitValue('F'));
    TEST_ASSERT_EQUAL_INT(-1, hexDigitValue('g'));
    TEST_ASSERT_EQUAL_INT(-1, hexDigitValue('\0'));
    TEST_ASSERT_EQUAL_STRING("de-at \xC3\x84", cdc::core::toLowerAscii("DE-At \xC3\x84").c_str());
    TEST_ASSERT_EQUAL_STRING("DE-AT \xC3\xA4", cdc::core::toUpperAscii("de-At \xC3\xA4").c_str());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_tokens_and_end_of_input);
    RUN_TEST(test_exact_fit_is_accepted);
    RUN_TEST(test_overlong_token_is_rejected);
    RUN_TEST(test_failure_propagates_through_chain);
    RUN_TEST(test_escaped_space_counts_as_one_char);
    RUN_TEST(test_trailing_backslash_is_kept);
    RUN_TEST(test_decode_valid_sequences);
    RUN_TEST(test_decode_rejects_invalid_sequences);
    RUN_TEST(test_prefix_keeps_whole_characters);
    RUN_TEST(test_terminal_copy_replaces_controls_and_bad_bytes);
    RUN_TEST(test_terminal_copy_cuts_at_character_boundary);
    RUN_TEST(test_lines_split_at_breaks);
    RUN_TEST(test_lines_stop_when_the_visitor_stops);
    RUN_TEST(test_encode_writes_rfc3629_forms);
    RUN_TEST(test_char_count_counts_characters);
    RUN_TEST(test_formats_compare_by_their_conversions);
    RUN_TEST(test_hex_digits_and_ascii_case);
    return UNITY_END();
}
