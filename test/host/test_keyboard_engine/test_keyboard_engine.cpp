/**
 * \file
 * \brief Host tests of the typing contract of KeyboardEngine: text the
 *        selected Unicode method cannot type is refused before any report,
 *        typing stops at the first report the transport does not take and
 *        reports false, and a fully delivered text ends with all keys up.
 *        A stop check ends typing at the next character boundary, and one
 *        that is already true sends no character.
 *        No Unicode method presses Enter.
 *        A key sequence mixes characters, raw keys and pauses under the same
 *        rules. The shell names of the Unicode methods map to the methods and back.
 */

#include <unity.h>

#include <string>
#include <utility>
#include <vector>

#include "cdc_keyboard/KeyboardEngine.h"
#include "cdc_keyboard/KeyboardLayout.h"

#include "../../../components/cdc_keyboard/src/KeyboardEngine.cpp"
#include "../../../components/cdc_keyboard/src/KeyboardLayout.cpp"

using cdc::keyboard::KeyboardEngine;
using cdc::keyboard::UnicodeMethod;

namespace {

/// Records reports and refuses every report after `acceptLimit`.
class FakeSink : public cdc::keyboard::IKeyReportSink {
public:
    bool sendKeyReport(uint8_t modifier, const uint8_t* keycodes, uint8_t numKeys) override {
        attempts++;
        if (attempts > acceptLimit) return false;
        delivered.push_back({modifier, numKeys ? keycodes[0] : static_cast<uint8_t>(0)});
        return true;
    }
    bool isConnected() const override { return true; }

    struct Report { uint8_t modifier; uint8_t key; };
    std::vector<Report> delivered;
    int attempts = 0;
    int acceptLimit = 1 << 30;
};

}  // namespace

void setUp(void) {}
void tearDown(void) {}

static void test_full_text_is_delivered_and_released(void) {
    FakeSink sink;
    KeyboardEngine engine(sink);
    TEST_ASSERT_TRUE(engine.typeString("ab", 0));
    TEST_ASSERT_EQUAL_INT(5, static_cast<int>(sink.delivered.size()));
    TEST_ASSERT_EQUAL_UINT8(0, sink.delivered.back().key);
    TEST_ASSERT_EQUAL_UINT8(0, sink.delivered.back().modifier);
}

/// Stop check that turns true once `after` checks were made.
struct StopAfter {
    int after;
    int checks = 0;
    static bool check(void* ctx) {
        auto* self = static_cast<StopAfter*>(ctx);
        return self->checks++ >= self->after;
    }
};

static void test_stop_check_ends_typing_at_a_character_boundary(void) {
    FakeSink sink;
    KeyboardEngine engine(sink);
    StopAfter atOnce{0};
    TEST_ASSERT_FALSE(engine.typeString("ab", 0, StopAfter::check, &atOnce));
    TEST_ASSERT_EQUAL_INT(1, static_cast<int>(sink.delivered.size()));  // the release only

    FakeSink second;
    KeyboardEngine other(second);
    StopAfter afterOne{1};
    TEST_ASSERT_FALSE(other.typeString("ab", 0, StopAfter::check, &afterOne));
    TEST_ASSERT_EQUAL_INT(3, static_cast<int>(second.delivered.size()));  // a down, a up, release
    TEST_ASSERT_FALSE(other.isBusy());
}

static void test_failed_report_stops_typing_and_reports_false(void) {
    FakeSink sink;
    sink.acceptLimit = 3;
    KeyboardEngine engine(sink);
    TEST_ASSERT_FALSE(engine.typeString("correct horse", 0));
    // a down, a up, c down, then the refused c up and one release attempt.
    TEST_ASSERT_EQUAL_INT(5, sink.attempts);
    TEST_ASSERT_FALSE(engine.isBusy());
}

static void test_untypeable_text_sends_nothing(void) {
    FakeSink sink;
    KeyboardEngine engine(sink);
    TEST_ASSERT_FALSE(engine.typeString("ok\x01", 0));
    TEST_ASSERT_FALSE(engine.typeString("\xF0\x9F\x98\x80", 0));  // U+1F600 has no ASCII fallback
    TEST_ASSERT_FALSE(engine.typeString("\xC1\x81", 0));          // overlong
    TEST_ASSERT_EQUAL_INT(0, sink.attempts);
}

static void test_ascii_fallback_and_unicode_methods(void) {
    FakeSink sink;
    KeyboardEngine engine(sink);
    TEST_ASSERT_TRUE(engine.typeString("\xC3\xA4", 0));  // U+00E4 -> "ae"
    TEST_ASSERT_EQUAL_UINT8(cdc::keyboard::KeyCode::KEY_A, sink.delivered[0].key);

    engine.setUnicodeMethod(UnicodeMethod::LINUX);
    TEST_ASSERT_TRUE(engine.typeString("\xF0\x9F\x98\x80", 0));
    for (const auto& report : sink.delivered) {
        TEST_ASSERT_NOT_EQUAL(cdc::keyboard::KeyCode::KEY_ENTER, report.key);
    }
}

static void test_typed_keys(void) {
    using Key = cdc::core::IKeyboardProvider::TypedKey;
    FakeSink sink;
    KeyboardEngine engine(sink);
    const Key keys[] = {Key::text('a'), Key::pause(), Key::key(0x59), Key::key(0x04, true), Key::text('\n')};
    TEST_ASSERT_TRUE(engine.typeKeys(keys, 5, 0));
    const std::vector<std::pair<int, int>> expected = {{0, 0x04}, {0, 0}, {0, 0x59}, {0, 0}, {2, 0x04},
                                                       {0, 0},    {0, 0x28}, {0, 0}, {0, 0}};
    TEST_ASSERT_EQUAL_INT(expected.size(), sink.delivered.size());
    for (size_t i = 0; i < expected.size(); i++) {
        TEST_ASSERT_EQUAL_UINT8(expected[i].first, sink.delivered[i].modifier);
        TEST_ASSERT_EQUAL_UINT8(expected[i].second, sink.delivered[i].key);
    }

    // A character without a key: nothing is sent. A refused report ends the sequence.
    FakeSink none;
    KeyboardEngine other(none);
    const Key untypeable[] = {Key::text('a'), Key::text('\x01')};
    TEST_ASSERT_FALSE(other.typeKeys(untypeable, 2, 0));
    TEST_ASSERT_EQUAL_INT(0, none.attempts);
    none.acceptLimit = 2;
    TEST_ASSERT_FALSE(other.typeKeys(keys, 5, 0));
    TEST_ASSERT_EQUAL_INT(4, none.attempts);
    TEST_ASSERT_FALSE(other.isBusy());
}

static void test_unicode_method_names_round_trip(void) {
    std::string choices;
    for (uint8_t i = 0; i <= static_cast<uint8_t>(UnicodeMethod::MACOS); ++i) {
        const auto method = static_cast<UnicodeMethod>(i);
        const char* name = cdc::keyboard::unicodeMethodName(method);
        UnicodeMethod parsed = UnicodeMethod::ASCII_ONLY;
        TEST_ASSERT_TRUE(cdc::keyboard::unicodeMethodByName(name, parsed));
        TEST_ASSERT_EQUAL_UINT8(i, static_cast<uint8_t>(parsed));
        if (!choices.empty()) choices += '|';
        choices += name;
    }
    TEST_ASSERT_EQUAL_STRING(cdc::keyboard::UNICODE_METHOD_CHOICES, choices.c_str());

    UnicodeMethod parsed = UnicodeMethod::ASCII_ONLY;
    TEST_ASSERT_TRUE(cdc::keyboard::unicodeMethodByName("linux", parsed));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(UnicodeMethod::LINUX), static_cast<uint8_t>(parsed));
    TEST_ASSERT_FALSE(cdc::keyboard::unicodeMethodByName("ascii_only", parsed));
    TEST_ASSERT_FALSE(cdc::keyboard::unicodeMethodByName(nullptr, parsed));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_full_text_is_delivered_and_released);
    RUN_TEST(test_failed_report_stops_typing_and_reports_false);
    RUN_TEST(test_untypeable_text_sends_nothing);
    RUN_TEST(test_stop_check_ends_typing_at_a_character_boundary);
    RUN_TEST(test_ascii_fallback_and_unicode_methods);
    RUN_TEST(test_typed_keys);
    RUN_TEST(test_unicode_method_names_round_trip);
    return UNITY_END();
}
