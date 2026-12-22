// Host unit tests for spelled secrets and codes in the speech output:
//   - a code goes out one digit per unit, each group on its own line
//   - letters carry their case: an upper case letter with the case word, a
//     lower case letter bare; digits are raw; any other character is the
//     symbol word and the character; only the space is a word
//   - non-ASCII letters (umlauts, sharp s, accents) are letters with case
//   - a line break in a secret is a unit of its own, a word like the space
//   - hex mode (fingerprints) reads hex digit letters without a case word
//   - no secret ever goes out as one word: every unit is one character, a
//     case word or symbol word with one character, or the space word
//   - typed as keyboard input, a character the keyboard cannot type becomes
//     its code point, so no spelled line is refused
// Compiles the text sink with the English I18n of fakes/A11yI18n.h and the
// keyboard engine with its US layout. Run with: pio test -e native

#include <unity.h>

#include <string>
#include <vector>

int g_lockDepth = 0;

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "../../../components/cdc_core/src/IKeyboardProvider.cpp"
#include "../../../components/cdc_core/src/ServiceRegistry.cpp"
#include "../../../components/cdc_keyboard/src/KeyboardEngine.cpp"
#include "../../../components/cdc_keyboard/src/KeyboardLayout.cpp"
#include "../../../components/cdc_ui/src/TextDescribeSink.cpp"
#include "../../../components/cdc_ui/src/AltText.cpp"
#include "../fakes/A11yI18n.h"

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

using namespace cdc::ui;

namespace {

constexpr size_t kOut = 1024;
char s_out[kOut];

std::string spell(const char* cp437, uint8_t group, SpellMode mode = SpellMode::TEXT) {
    TextDescribeSink sink(s_out, sizeof(s_out), DescribeDetail::FULL);
    sink.spelled(nullptr, cp437, group, mode);
    return s_out;
}

/** \brief Keyboard over the real engine; reports are dropped. */
class EngineKeyboard : public cdc::core::IKeyboardProvider, public cdc::keyboard::IKeyReportSink {
public:
    explicit EngineKeyboard(cdc::keyboard::UnicodeMethod method) : engine_(*this) {
        engine_.setUnicodeMethod(method);
    }
    bool isConnected() const override { return true; }
    bool typeStringUntil(const char*, uint16_t, TypingStop, void*) override { return true; }
    bool canTypeCodepoint(uint32_t codepoint) const override { return engine_.canTypeCodepoint(codepoint); }
    bool typeChar(char) override { return true; }
    bool isBusy() const override { return false; }
    void cancel() override {}
    bool sendKeyReport(uint8_t, const uint8_t*, uint8_t) override { return true; }

private:
    cdc::keyboard::KeyboardEngine engine_;
};

std::string typeable(const EngineKeyboard& kb, const std::string& text) {
    std::vector<char> out(text.size() * cdc::core::TYPEABLE_GROWTH + 1);
    cdc::core::typeableText(kb, text.data(), text.size(), out.data(), out.size());
    return out.data();
}

/** \brief True if \p kb has a key sequence for every character of \p s. */
bool allTypeable(const EngineKeyboard& kb, const std::string& s) {
    for (const char* p = s.c_str(); *p;) {
        uint32_t cp = 0;
        const size_t n = cdc::core::decodeUtf8(p, &cp);
        if (n == 0 || !kb.canTypeCodepoint(cp)) return false;
        p += n;
    }
    return true;
}

/** \brief Number of UTF-8 code points in \p s. */
size_t codePoints(const std::string& s) {
    size_t n = 0;
    for (const char c : s) {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++n;
    }
    return n;
}

/** \brief True if \p unit is one spoken unit: a character, a word and one character, or the space word. */
bool isOneUnit(const std::string& unit) {
    if (unit == "space" || unit == "line break") return true;
    for (const char* word : {"capital ", "symbol "}) {
        const std::string w(word);
        if (unit.compare(0, w.size(), w) == 0) return codePoints(unit.substr(w.size())) == 1;
    }
    return codePoints(unit) == 1;
}

}  // namespace

void setUp() {}
void tearDown() {}

void test_code_is_two_lines_of_single_digits() {
    TEST_ASSERT_EQUAL_STRING("4, 8, 1\n2, 9, 3\n", spell("481293", SPELL_GROUP_CODE).c_str());
}

void test_letters_have_case_digits_raw_symbols_with_word() {
    TEST_ASSERT_EQUAL_STRING("capital P, a, 5, symbol !\n", spell("Pa5!", SPELL_GROUP_PASSWORD).c_str());
    TEST_ASSERT_EQUAL_STRING("symbol @, symbol #, symbol -\n", spell("@#-", 0).c_str());
}

void test_space_is_a_word() {
    TEST_ASSERT_EQUAL_STRING("a, space, b\n", spell("a b", 0).c_str());
}

void test_line_break_is_a_word() {
    TEST_ASSERT_EQUAL_STRING("a, line break, capital B\n", spell("a\nB", 0).c_str());
    TEST_ASSERT_EQUAL_STRING("x, line break\ny\n", spell("x\ny", 2).c_str());
}

void test_hex_mode_reads_letters_without_case() {
    TEST_ASSERT_EQUAL_STRING("3, A, f, 0\nB, 9, symbol -\n", spell("3Af0B9-", 4, SpellMode::HEX).c_str());
    TEST_ASSERT_EQUAL_STRING("capital G\n", spell("G", 0, SpellMode::HEX).c_str());
}

void test_non_ascii_letters_have_case() {
    // CP437: Ä ä ß é £
    TEST_ASSERT_EQUAL_STRING("capital \xC3\x84, \xC3\xA4, \xC3\x9F, \xC3\xA9, symbol \xC2\xA3\n",
                             spell("\x8E\x84\xE1\x82\x9C", 0).c_str());
}

void test_secret_never_goes_out_as_one_word() {
    const char* secrets[] = {"Pal", "password", "481293", "Hunter2!", "ab cd", "\x8E\x81 x\x9C", "PaLLaDiuM", "two\nlines"};
    for (const char* secret : secrets) {
        const std::string out = spell(secret, SPELL_GROUP_PASSWORD);
        size_t units = 0;
        size_t start = 0;
        while (start < out.size()) {
            size_t end = out.find_first_of(",\n", start);
            const std::string unit = out.substr(start, end - start);
            TEST_ASSERT_TRUE_MESSAGE(isOneUnit(unit), (std::string(secret) + ": " + unit).c_str());
            ++units;
            start = end + (out[end] == ',' ? 2 : 1);  // ", " or "\n"
        }
        TEST_ASSERT_EQUAL_UINT(strlen(secret), units);
    }
}

void test_keyboard_gets_every_spelled_line() {
    const std::string spelled = spell("\x82\xE1\x9C", 0);  // é ß £
    EngineKeyboard ascii(cdc::keyboard::UnicodeMethod::ASCII_ONLY);
    TEST_ASSERT_FALSE(allTypeable(ascii, spelled));
    const std::string typed = typeable(ascii, spelled);
    TEST_ASSERT_EQUAL_STRING("U+00E9, \xC3\x9F, symbol U+00A3\n", typed.c_str());
    TEST_ASSERT_TRUE(allTypeable(ascii, typed));

    EngineKeyboard windows(cdc::keyboard::UnicodeMethod::WINDOWS);
    TEST_ASSERT_EQUAL_STRING(spelled.c_str(), typeable(windows, spelled).c_str());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_code_is_two_lines_of_single_digits);
    RUN_TEST(test_letters_have_case_digits_raw_symbols_with_word);
    RUN_TEST(test_space_is_a_word);
    RUN_TEST(test_line_break_is_a_word);
    RUN_TEST(test_hex_mode_reads_letters_without_case);
    RUN_TEST(test_non_ascii_letters_have_case);
    RUN_TEST(test_secret_never_goes_out_as_one_word);
    RUN_TEST(test_keyboard_gets_every_spelled_line);
    return UNITY_END();
}
