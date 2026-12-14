// Host unit tests for the argument syntax of the ALARM shell command
// (AlarmCommandSyntax):
//   - ALARM ADD takes HH:MM with hour 00-23 and minute 00-59, an optional
//     repeat word and, after it, an optional label of at most ALARM_LABEL_MAX
//     characters; anything else is refused
//   - repeat words: once, daily, weekdays, weekend and comma lists of
//     two-letter day names, case-insensitive, each day once
//   - ALARM LIST names a weekday mask by its preset or as a day list from
//     Monday on, and that text parses back to the same mask
// Compiles components/cdc_os_ui/src/AlarmCommandSyntax.cpp.
// Run with: pio test -e native

#include <unity.h>

#include <cstring>
#include <initializer_list>
#include <string>

#include "../../../components/cdc_os_ui/src/AlarmCommandSyntax.cpp"

using namespace cdc::ui;
using namespace cdc::ui::alarm_cmd;

#define ASSERT_ADD(expected, actual) \
    TEST_ASSERT_EQUAL_INT(static_cast<int>(expected), static_cast<int>(actual))
#define ASSERT_ADD_MESSAGE(expected, actual, message) \
    TEST_ASSERT_EQUAL_INT_MESSAGE(static_cast<int>(expected), static_cast<int>(actual), message)

namespace {

constexpr uint8_t MONDAY = 0x02;
constexpr uint8_t WEDNESDAY = 0x08;
constexpr uint8_t SATURDAY = 0x40;
constexpr uint8_t SUNDAY = 0x01;

bool days(const char* word, uint8_t& mask) {
    return parseDays(word, std::strlen(word), mask);
}

AddError add(const char* args) {
    AddArgs out;
    return parseAdd(args, out);
}

}  // namespace

void setUp() {}
void tearDown() {}

void test_add_time_only_is_one_shot() {
    AddArgs a;
    a.days = ALARM_DAYS_DAILY;
    ASSERT_ADD(AddError::NONE, parseAdd("  07:05", a));
    TEST_ASSERT_EQUAL_UINT8(7, a.hour);
    TEST_ASSERT_EQUAL_UINT8(5, a.minute);
    TEST_ASSERT_EQUAL_UINT8(ALARM_DAYS_ONCE, a.days);
    TEST_ASSERT_EQUAL_STRING("", a.label);

    ASSERT_ADD(AddError::NONE, parseAdd("00:00", a));
    ASSERT_ADD(AddError::NONE, parseAdd("23:59", a));
    TEST_ASSERT_EQUAL_UINT8(23, a.hour);
    TEST_ASSERT_EQUAL_UINT8(59, a.minute);
}

void test_add_repeat_and_label() {
    AddArgs a;
    ASSERT_ADD(AddError::NONE, parseAdd("06:30 weekdays  Wake up now", a));
    TEST_ASSERT_EQUAL_UINT8(ALARM_DAYS_WORKDAYS, a.days);
    TEST_ASSERT_EQUAL_STRING("Wake up now", a.label);

    ASSERT_ADD(AddError::NONE, parseAdd("06:30 Mo,We", a));
    TEST_ASSERT_EQUAL_UINT8(MONDAY | WEDNESDAY, a.days);
    TEST_ASSERT_EQUAL_STRING("", a.label);

    ASSERT_ADD(AddError::NONE, parseAdd("06:30 once Pills", a));
    TEST_ASSERT_EQUAL_UINT8(ALARM_DAYS_ONCE, a.days);
    TEST_ASSERT_EQUAL_STRING("Pills", a.label);
}

void test_add_bad_time_refused() {
    for (const char* args : {"", "  ", "7:05", "07:5", "0705", "24:00", "12:60", "99:99", "07:05x",
                             "07-05", "-1:00", "07:05:00", "ab:cd", "daily 07:00"}) {
        ASSERT_ADD_MESSAGE(AddError::TIME, add(args), args);
    }
}

void test_add_bad_repeat_refused() {
    // A label needs the repeat word before it; a word that is none is refused.
    for (const char* args : {"07:00 Wake", "07:00 Mo,Tx", "07:00 Mo,,Tu", "07:00 Mo,", "07:00 ,Mo",
                             "07:00 Mo,Mo", "07:00 Monday", "07:00 workdays", "07:00 Mo;Tu"}) {
        ASSERT_ADD_MESSAGE(AddError::DAYS, add(args), args);
    }
}

void test_add_label_length_limit() {
    const std::string fits(ALARM_LABEL_MAX, 'x');
    const std::string longer(ALARM_LABEL_MAX + 1, 'x');
    ASSERT_ADD(AddError::NONE, add(("07:00 daily " + fits).c_str()));
    ASSERT_ADD(AddError::LABEL, add(("07:00 daily " + longer).c_str()));
}

void test_add_failure_leaves_output() {
    AddArgs a;
    a.hour = 9;
    a.days = ALARM_DAYS_WEEKEND;
    ASSERT_ADD(AddError::DAYS, parseAdd("07:00 nope", a));
    TEST_ASSERT_EQUAL_UINT8(9, a.hour);
    TEST_ASSERT_EQUAL_UINT8(ALARM_DAYS_WEEKEND, a.days);
}

void test_repeat_words() {
    uint8_t mask = 0;
    TEST_ASSERT_TRUE(days("once", mask));
    TEST_ASSERT_EQUAL_UINT8(ALARM_DAYS_ONCE, mask);
    TEST_ASSERT_TRUE(days("DAILY", mask));
    TEST_ASSERT_EQUAL_UINT8(ALARM_DAYS_DAILY, mask);
    TEST_ASSERT_TRUE(days("Weekdays", mask));
    TEST_ASSERT_EQUAL_UINT8(ALARM_DAYS_WORKDAYS, mask);
    TEST_ASSERT_TRUE(days("weekend", mask));
    TEST_ASSERT_EQUAL_UINT8(ALARM_DAYS_WEEKEND, mask);
    TEST_ASSERT_TRUE(days("su,SA", mask));
    TEST_ASSERT_EQUAL_UINT8(SUNDAY | SATURDAY, mask);
    TEST_ASSERT_TRUE(days("Mo,Tu,We,Th,Fr,Sa,Su", mask));
    TEST_ASSERT_EQUAL_UINT8(ALARM_DAYS_DAILY, mask);

    mask = 0x55;
    TEST_ASSERT_FALSE(days("", mask));
    TEST_ASSERT_FALSE(days("M", mask));
    TEST_ASSERT_FALSE(days("onc", mask));
    TEST_ASSERT_FALSE(days("onceX", mask));
    TEST_ASSERT_EQUAL_UINT8(0x55, mask);
}

void test_format_round_trip() {
    char text[DAYS_TEXT_MAX];
    formatDays(ALARM_DAYS_ONCE, text);
    TEST_ASSERT_EQUAL_STRING("once", text);
    formatDays(MONDAY | WEDNESDAY | SATURDAY | SUNDAY, text);
    TEST_ASSERT_EQUAL_STRING("Mo,We,Sa,Su", text);
    formatDays(ALARM_DAYS_WEEKEND, text);
    TEST_ASSERT_EQUAL_STRING("weekend", text);

    for (unsigned m = 0; m <= ALARM_DAYS_DAILY; ++m) {
        formatDays(static_cast<uint8_t>(m), text);
        uint8_t parsed = 0xFF;
        TEST_ASSERT_TRUE_MESSAGE(days(text, parsed), text);
        TEST_ASSERT_EQUAL_UINT8(m, parsed);
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_add_time_only_is_one_shot);
    RUN_TEST(test_add_repeat_and_label);
    RUN_TEST(test_add_bad_time_refused);
    RUN_TEST(test_add_bad_repeat_refused);
    RUN_TEST(test_add_label_length_limit);
    RUN_TEST(test_add_failure_leaves_output);
    RUN_TEST(test_repeat_words);
    RUN_TEST(test_format_round_trip);
    return UNITY_END();
}
