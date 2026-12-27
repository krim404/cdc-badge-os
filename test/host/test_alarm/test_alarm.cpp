// Host unit tests for alarms.
// The scheduler (AlarmSchedule):
//   - next occurrence of daily alarms and weekday masks, in local time with a
//     timezone offset, across month and year ends and a leap day
//   - an alarm is due from its occurrence for CATCH_UP_S, once; older
//     occurrences and the time before adding or enabling never ring
//   - one-shot alarms: the user's is disabled, a plugin's deleted once done,
//     also once their time and snooze passed without ringing; a passed
//     one-shot cannot be enabled again
//   - snooze rings again after SNOOZE_S; disabling drops it
//   - without a set clock nothing is due or next, and no alarm can be added,
//     edited or enabled
//   - one pool of CAPACITY alarms for the user and all plugins, invalid times
// The plugin-facing contract (what host_alarm_* maps to): an owner removes
//   only its own alarms, labels are sanitized.
// The alarm view (AlarmView) on the real ViewStack: Y stops, N snoozes, a
//   long press of N stops, every other key is swallowed, so a ringing alarm
//   over the locked badge gives no access to the lock screen below.
// The alarm service (AlarmService): deleting or disabling the ringing alarm,
//   by id, with all alarms of its plugin or with all alarms, ends the ring at
//   once (view gone, frontlight restored); a change to another alarm keeps it
//   ringing. Deleting all alarms removes those of the user and of every
//   plugin, never reuses their ids and does nothing on an empty table.
// Compiles components/cdc_os_ui/src/AlarmSchedule.cpp,
// components/cdc_os_ui/src/AlarmService.cpp and
// components/cdc_ui/src/ViewStack.cpp against the neighbouring `freertos/`,
// `nvs.h` (never opens) and `esp_heap_caps.h` shims. Logging, the event bus,
// the display, the frontlight, the keypad and the clock are stubbed here.
// Run with: pio test -e native

#include <unity.h>

#include <cstring>
#include <initializer_list>

int g_lockDepth = 0;

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "../../../components/cdc_os_ui/src/AlarmSchedule.cpp"
#include "../../../components/cdc_ui/src/ViewStack.cpp"
#include "../fakes/A11ySupport.h"
#define TAG ALARM_SERVICE_TAG
#include "../../../components/cdc_os_ui/src/AlarmService.cpp"
#undef TAG
#include "cdc_hal/IRtc.h"
#include "cdc_os_ui/views/AlarmView.h"

void log_write(log_level_t, const char*, const char*, ...) {}

namespace cdc::core {
EventBus& EventBus::instance() {
    static EventBus bus;
    return bus;
}
bool EventBus::publish(EventType, uint32_t) { return false; }
}  // namespace cdc::core

namespace {
int s_backlightRestores = 0;
}  // namespace

namespace cdc::hal {
IDisplay* getDisplayInstance() { return nullptr; }
IKeypad* getKeypadInstance() { return nullptr; }
void alertBacklight(bool) {}
void restoreBacklight() { ++s_backlightRestores; }
}  // namespace cdc::hal

namespace cdc::ui {
// Drawing and the shown text are not under test.
void AlarmView::setAlarm(const char*, const char*) {}
void AlarmView::render(bool) {}
const char* AlarmView::getFooterHint() const { return ""; }
}  // namespace cdc::ui

using namespace cdc::ui;

namespace {

constexpr int64_t MINUTE = 60;
constexpr int64_t HOUR = 60 * MINUTE;
constexpr int32_t CET = 1 * HOUR;
constexpr int32_t CEST = 2 * HOUR;

/** \brief Unix time of a UTC date (days-from-civil, proleptic Gregorian). */
int64_t utc(int y, int m, int d, int hh, int mm) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (era * 146097 + doe - 719468) * 24 * HOUR + hh * HOUR + mm * MINUTE;
}

AlarmClock at(int64_t now, int32_t tz = 0) {
    AlarmClock c;
    c.now = now;
    c.tzOffsetS = tz;
    c.set = true;
    return c;
}

AlarmTime repeat(uint8_t hour, uint8_t minute, uint8_t days) {
    AlarmTime t;
    t.hour = hour;
    t.minute = minute;
    t.days = days;
    return t;
}

AlarmTime once(int64_t when) {
    AlarmTime t;
    t.onceAt = when;
    return t;
}

constexpr uint8_t SUNDAY = 0x01;

struct TableHolder {
    AlarmSchedule::Table storage{};
};

/** \brief Scheduler with its own table. */
struct TestSchedule : TableHolder, AlarmSchedule {
    TestSchedule() : AlarmSchedule(storage) {}
};

uint8_t usedSlots(const AlarmSchedule& s) {
    uint8_t n = 0;
    for (const AlarmEntry& e : s.table().entries) {
        if (e.id != 0) ++n;
    }
    return n;
}

}  // namespace

void setUp() {}
void tearDown() {}

// ---------------------------------------------------------------------------
// Next occurrence
// ---------------------------------------------------------------------------

void test_daily_rings_today_or_tomorrow() {
    TEST_ASSERT_EQUAL_INT64(utc(2026, 3, 10, 7, 30),
                            AlarmSchedule::nextTime(7, 30, ALARM_DAYS_DAILY, utc(2026, 3, 10, 6, 0), 0));
    TEST_ASSERT_EQUAL_INT64(utc(2026, 3, 11, 7, 30),
                            AlarmSchedule::nextTime(7, 30, ALARM_DAYS_DAILY, utc(2026, 3, 10, 7, 30), 0));
}

void test_weekday_masks() {
    // Friday 08:00: workdays continue on Monday, the weekend on Saturday.
    const int64_t friday = utc(2026, 3, 13, 8, 0);
    TEST_ASSERT_EQUAL_INT64(utc(2026, 3, 16, 7, 30),
                            AlarmSchedule::nextTime(7, 30, ALARM_DAYS_WORKDAYS, friday, 0));
    TEST_ASSERT_EQUAL_INT64(utc(2026, 3, 14, 7, 30),
                            AlarmSchedule::nextTime(7, 30, ALARM_DAYS_WEEKEND, friday, 0));
    TEST_ASSERT_EQUAL_INT64(utc(2026, 3, 15, 7, 30), AlarmSchedule::nextTime(7, 30, SUNDAY, friday, 0));
    TEST_ASSERT_EQUAL_INT64(0, AlarmSchedule::nextTime(7, 30, ALARM_DAYS_ONCE, friday, 0));
}

void test_timezone_sets_day_and_time() {
    // Saturday 23:30 UTC is Sunday 01:30 at UTC+2.
    const int64_t now = utc(2026, 3, 14, 23, 30);
    TEST_ASSERT_EQUAL_INT64(utc(2026, 3, 15, 5, 30), AlarmSchedule::nextTime(7, 30, SUNDAY, now, CEST));
    TEST_ASSERT_EQUAL_INT64(utc(2026, 3, 16, 5, 30),
                            AlarmSchedule::nextTime(7, 30, ALARM_DAYS_WORKDAYS, now, CEST));
    // Tuesday 06:00 UTC is Tuesday 01:00 at UTC-5.
    TEST_ASSERT_EQUAL_INT64(utc(2026, 3, 10, 12, 30),
                            AlarmSchedule::nextTime(7, 30, ALARM_DAYS_DAILY, utc(2026, 3, 10, 6, 0), -5 * HOUR));

    uint8_t h = 0;
    uint8_t m = 0;
    AlarmSchedule::localHourMinute(utc(2026, 3, 14, 23, 30), CET, h, m);
    TEST_ASSERT_EQUAL_UINT8(0, h);
    TEST_ASSERT_EQUAL_UINT8(30, m);
}

void test_month_year_and_leap_day() {
    TEST_ASSERT_EQUAL_INT64(utc(2026, 2, 1, 7, 30),
                            AlarmSchedule::nextTime(7, 30, ALARM_DAYS_DAILY, utc(2026, 1, 31, 8, 0), 0));
    TEST_ASSERT_EQUAL_INT64(utc(2027, 1, 1, 7, 30),
                            AlarmSchedule::nextTime(7, 30, ALARM_DAYS_DAILY, utc(2026, 12, 31, 23, 0), 0));
    TEST_ASSERT_EQUAL_INT64(utc(2028, 2, 29, 7, 30),
                            AlarmSchedule::nextTime(7, 30, ALARM_DAYS_DAILY, utc(2028, 2, 28, 8, 0), 0));
    // New Year in local time: 2026-12-31 23:30 UTC is 2027-01-01 00:30 at UTC+1.
    TEST_ASSERT_EQUAL_INT64(utc(2027, 1, 1, 6, 30),
                            AlarmSchedule::nextTime(7, 30, ALARM_DAYS_DAILY, utc(2026, 12, 31, 23, 30), CET));
}

// ---------------------------------------------------------------------------
// Due, catch-up window, missed occurrences
// ---------------------------------------------------------------------------

void test_due_once_per_occurrence_within_window() {
    TestSchedule s;
    const uint32_t id = s.add(nullptr, repeat(7, 30, ALARM_DAYS_DAILY), "", at(utc(2026, 3, 10, 6, 0)));
    TEST_ASSERT_NOT_EQUAL(0, id);

    const int64_t ring = utc(2026, 3, 10, 7, 30);
    TEST_ASSERT_FALSE(s.isDue(at(ring - 1)));
    TEST_ASSERT_TRUE(s.isDue(at(ring)));
    TEST_ASSERT_EQUAL_INT64(ring, s.nextEvent(at(ring - 1)));

    // Woken late but inside the window: rings once.
    const int64_t late = ring + AlarmSchedule::CATCH_UP_S - 1;
    const AlarmEntry* e = s.fire(at(late));
    TEST_ASSERT_NOT_NULL(e);
    TEST_ASSERT_EQUAL_UINT32(id, e->id);
    TEST_ASSERT_FALSE(s.isDue(at(late)));
    TEST_ASSERT_NULL(s.fire(at(late)));
    TEST_ASSERT_EQUAL_INT64(ring + 24 * HOUR, s.nextEvent(at(late)));
}

void test_missed_occurrence_does_not_ring() {
    TestSchedule s;
    s.add(nullptr, repeat(7, 30, ALARM_DAYS_DAILY), "", at(utc(2026, 3, 10, 6, 0)));
    const int64_t ring = utc(2026, 3, 10, 7, 30);
    TEST_ASSERT_FALSE(s.isDue(at(ring + AlarmSchedule::CATCH_UP_S)));
    TEST_ASSERT_NULL(s.fire(at(ring + 2 * HOUR)));
    TEST_ASSERT_EQUAL_INT64(ring + 24 * HOUR, s.nextEvent(at(ring + 2 * HOUR)));
}

void test_adding_or_enabling_after_the_time_does_not_ring() {
    TestSchedule s;
    const int64_t ring = utc(2026, 3, 10, 7, 30);
    const uint32_t id = s.add(nullptr, repeat(7, 30, ALARM_DAYS_DAILY), "", at(ring + 5 * MINUTE));
    TEST_ASSERT_FALSE(s.isDue(at(ring + 5 * MINUTE)));

    TEST_ASSERT_TRUE(s.setEnabled(id, false, at(ring + 6 * MINUTE)));
    TEST_ASSERT_TRUE(s.setEnabled(id, true, at(ring + 24 * HOUR + MINUTE)));
    TEST_ASSERT_FALSE(s.isDue(at(ring + 24 * HOUR + 2 * MINUTE)));
    TEST_ASSERT_EQUAL_INT64(ring + 48 * HOUR, s.nextEvent(at(ring + 24 * HOUR + 2 * MINUTE)));
}

void test_disabled_alarm_never_due() {
    TestSchedule s;
    const int64_t now = utc(2026, 3, 10, 6, 0);
    const uint32_t id = s.add(nullptr, repeat(7, 30, ALARM_DAYS_DAILY), "", at(now));
    TEST_ASSERT_TRUE(s.setEnabled(id, false, at(now)));
    TEST_ASSERT_FALSE(s.isDue(at(utc(2026, 3, 10, 7, 30))));
    TEST_ASSERT_EQUAL_INT64(0, s.nextEvent(at(now)));
}

// ---------------------------------------------------------------------------
// One-shot alarms and snooze
// ---------------------------------------------------------------------------

void test_user_once_disabled_after_ringing() {
    TestSchedule s;
    const int64_t now = utc(2026, 3, 10, 6, 0);
    const int64_t ring = now + HOUR;
    const uint32_t id = s.add(nullptr, once(ring), "", at(now));
    TEST_ASSERT_EQUAL_INT64(ring, s.nextEvent(at(now)));
    TEST_ASSERT_NOT_NULL(s.fire(at(ring)));
    s.finish(id);

    const AlarmEntry* e = s.find(id);
    TEST_ASSERT_NOT_NULL(e);
    TEST_ASSERT_FALSE(e->enabled);
    TEST_ASSERT_FALSE(s.isDue(at(ring + MINUTE)));
    TEST_ASSERT_EQUAL_INT64(0, s.nextEvent(at(ring + MINUTE)));
}

void test_plugin_once_deleted_after_ringing() {
    TestSchedule s;
    const int64_t now = utc(2026, 3, 10, 6, 0);
    const uint32_t id = s.add("timer", once(now + HOUR), "", at(now));
    TEST_ASSERT_NOT_NULL(s.fire(at(now + HOUR)));
    s.finish(id);
    TEST_ASSERT_NULL(s.find(id));
}

void test_repeating_alarm_stays_after_ringing() {
    TestSchedule s;
    const uint32_t id = s.add("clock", repeat(7, 30, ALARM_DAYS_DAILY), "", at(utc(2026, 3, 10, 6, 0)));
    TEST_ASSERT_NOT_NULL(s.fire(at(utc(2026, 3, 10, 7, 30))));
    s.finish(id);
    TEST_ASSERT_NOT_NULL(s.find(id));
    TEST_ASSERT_TRUE(s.find(id)->enabled);
}

void test_snooze_rings_again() {
    TestSchedule s;
    const int64_t now = utc(2026, 3, 10, 6, 0);
    const int64_t ring = now + HOUR;
    const uint32_t id = s.add(nullptr, once(ring), "", at(now));
    TEST_ASSERT_NOT_NULL(s.fire(at(ring)));

    const int64_t pressed = ring + 20;
    s.snooze(id, pressed);
    const int64_t again = pressed + AlarmSchedule::SNOOZE_S;
    TEST_ASSERT_EQUAL_INT64(again, s.nextEvent(at(pressed)));
    TEST_ASSERT_FALSE(s.isDue(at(again - 1)));
    TEST_ASSERT_EQUAL_UINT32(id, s.fire(at(again))->id);
    TEST_ASSERT_FALSE(s.isDue(at(again)));

    s.finish(id);
    TEST_ASSERT_FALSE(s.find(id)->enabled);
}

void test_disabling_drops_snooze() {
    TestSchedule s;
    const int64_t now = utc(2026, 3, 10, 6, 0);
    const uint32_t id = s.add(nullptr, repeat(6, 30, ALARM_DAYS_DAILY), "", at(now));
    TEST_ASSERT_NOT_NULL(s.fire(at(now + 30 * MINUTE)));
    s.snooze(id, now + 30 * MINUTE);
    TEST_ASSERT_TRUE(s.setEnabled(id, false, at(now + 31 * MINUTE)));
    TEST_ASSERT_TRUE(s.setEnabled(id, true, at(now + 32 * MINUTE)));
    TEST_ASSERT_FALSE(s.isDue(at(now + 30 * MINUTE + AlarmSchedule::SNOOZE_S)));
}

void test_expired_once_finished_unless_ringing_or_snoozed() {
    TestSchedule s;
    const int64_t now = utc(2026, 3, 10, 6, 0);
    const int64_t ring = now + HOUR;
    const uint32_t user = s.add(nullptr, once(ring), "", at(now));
    const uint32_t plugin = s.add("timer", once(ring), "", at(now));
    const uint32_t ringing = s.add(nullptr, once(ring), "", at(now));
    const int64_t expired = ring + AlarmSchedule::CATCH_UP_S;

    TEST_ASSERT_EQUAL_UINT8(0, s.finishExpired(at(expired - 1), 0));
    TEST_ASSERT_EQUAL_UINT8(0, s.finishExpired(AlarmClock{expired, 0, false}, 0));
    TEST_ASSERT_EQUAL_UINT8(2, s.finishExpired(at(expired), ringing));
    TEST_ASSERT_FALSE(s.find(user)->enabled);
    TEST_ASSERT_NULL(s.find(plugin));
    TEST_ASSERT_TRUE(s.find(ringing)->enabled);

    s.snooze(ringing, expired);
    TEST_ASSERT_EQUAL_UINT8(0, s.finishExpired(at(expired + AlarmSchedule::SNOOZE_S), 0));
    TEST_ASSERT_EQUAL_UINT8(1, s.finishExpired(
        at(expired + AlarmSchedule::SNOOZE_S + AlarmSchedule::CATCH_UP_S), 0));
    TEST_ASSERT_FALSE(s.find(ringing)->enabled);
}

void test_repeating_alarm_never_expires() {
    TestSchedule s;
    const int64_t now = utc(2026, 3, 10, 6, 0);
    const uint32_t id = s.add(nullptr, repeat(6, 30, ALARM_DAYS_DAILY), "", at(now));
    TEST_ASSERT_EQUAL_UINT8(0, s.finishExpired(at(now + 2 * 24 * HOUR), 0));
    TEST_ASSERT_TRUE(s.find(id)->enabled);
}

void test_passed_once_cannot_be_enabled() {
    TestSchedule s;
    const int64_t now = utc(2026, 3, 10, 6, 0);
    const int64_t ring = now + HOUR;
    const uint32_t id = s.add(nullptr, once(ring), "", at(now));
    TEST_ASSERT_TRUE(s.setEnabled(id, false, at(now)));
    TEST_ASSERT_TRUE(s.setEnabled(id, true, at(ring - 1)));
    TEST_ASSERT_TRUE(s.setEnabled(id, false, at(ring - 1)));
    TEST_ASSERT_FALSE(s.setEnabled(id, true, at(ring)));
    TEST_ASSERT_FALSE(s.find(id)->enabled);
}

// ---------------------------------------------------------------------------
// Clock not set
// ---------------------------------------------------------------------------

void test_clock_not_set_nothing_rings_or_is_set() {
    TestSchedule s;
    const int64_t now = utc(2026, 3, 10, 6, 0);
    const uint32_t id = s.add(nullptr, repeat(7, 30, ALARM_DAYS_DAILY), "", at(now));
    TEST_ASSERT_TRUE(s.setEnabled(id, false, at(now)));

    AlarmClock unset = at(utc(2026, 3, 10, 7, 30));
    unset.set = false;
    TEST_ASSERT_EQUAL_UINT32(0, s.add(nullptr, repeat(8, 0, ALARM_DAYS_DAILY), "", unset));
    TEST_ASSERT_FALSE(s.edit(id, repeat(8, 0, ALARM_DAYS_DAILY), "", unset));
    TEST_ASSERT_FALSE(s.setEnabled(id, true, unset));
    TEST_ASSERT_TRUE(s.setEnabled(id, false, unset));

    TEST_ASSERT_TRUE(s.setEnabled(id, true, at(now)));
    TEST_ASSERT_FALSE(s.isDue(unset));
    TEST_ASSERT_NULL(s.fire(unset));
    TEST_ASSERT_EQUAL_INT64(0, s.nextEvent(unset));
    TEST_ASSERT_TRUE(s.isDue(at(unset.now)));
}

// ---------------------------------------------------------------------------
// Limits, validation, owners, labels
// ---------------------------------------------------------------------------

void test_one_pool_for_user_and_plugins() {
    TestSchedule s;
    const AlarmClock c = at(utc(2026, 3, 10, 6, 0));
    // One plugin may take most of the pool, the user and others share the rest.
    uint32_t pluginA = 0;
    for (uint8_t i = 0; i < AlarmSchedule::CAPACITY - 2; ++i) {
        pluginA = s.add("a", repeat(i % 24, i % 60, ALARM_DAYS_DAILY), "", c);
        TEST_ASSERT_NOT_EQUAL(0, pluginA);
    }
    TEST_ASSERT_NOT_EQUAL(0, s.add(nullptr, repeat(7, 0, ALARM_DAYS_DAILY), "", c));
    TEST_ASSERT_FALSE(s.isFull());
    TEST_ASSERT_NOT_EQUAL(0, s.add("b", repeat(7, 1, ALARM_DAYS_DAILY), "", c));
    TEST_ASSERT_TRUE(s.isFull());
    TEST_ASSERT_EQUAL_UINT8(AlarmSchedule::CAPACITY, usedSlots(s));

    // Full pool: neither the user nor any plugin can add.
    TEST_ASSERT_EQUAL_UINT32(0, s.add(nullptr, repeat(9, 0, ALARM_DAYS_DAILY), "", c));
    TEST_ASSERT_EQUAL_UINT32(0, s.add("a", repeat(9, 0, ALARM_DAYS_DAILY), "", c));
    TEST_ASSERT_EQUAL_UINT32(0, s.add("c", repeat(9, 0, ALARM_DAYS_DAILY), "", c));

    // A freed slot is free for anyone.
    TEST_ASSERT_TRUE(s.remove("a", pluginA));
    TEST_ASSERT_NOT_EQUAL(0, s.add(nullptr, repeat(9, 0, ALARM_DAYS_DAILY), "", c));
}

void test_invalid_times_rejected() {
    TestSchedule s;
    const AlarmClock c = at(utc(2026, 3, 10, 6, 0));
    TEST_ASSERT_EQUAL_UINT32(0, s.add("p", repeat(24, 0, ALARM_DAYS_DAILY), "", c));
    TEST_ASSERT_EQUAL_UINT32(0, s.add("p", repeat(7, 60, ALARM_DAYS_DAILY), "", c));
    TEST_ASSERT_EQUAL_UINT32(0, s.add("p", repeat(7, 0, 0x80), "", c));
    TEST_ASSERT_EQUAL_UINT32(0, s.add("p", once(c.now), "", c));
    TEST_ASSERT_EQUAL_UINT32(0, s.add("p", once(0), "", c));
    TEST_ASSERT_EQUAL_UINT8(0, usedSlots(s));
}

void test_owner_removes_only_its_own() {
    TestSchedule s;
    const AlarmClock c = at(utc(2026, 3, 10, 6, 0));
    const uint32_t a1 = s.add("a", repeat(7, 0, ALARM_DAYS_DAILY), "", c);
    const uint32_t a2 = s.add("a", repeat(7, 1, ALARM_DAYS_DAILY), "", c);
    const uint32_t b1 = s.add("b", repeat(7, 2, ALARM_DAYS_DAILY), "", c);
    const uint32_t u1 = s.add(nullptr, repeat(7, 3, ALARM_DAYS_DAILY), "", c);

    TEST_ASSERT_FALSE(s.remove("b", a1));
    TEST_ASSERT_FALSE(s.remove("a", u1));
    TEST_ASSERT_FALSE(s.remove("a", 0));
    TEST_ASSERT_TRUE(s.remove("a", a1));
    TEST_ASSERT_NULL(s.find(a1));

    TEST_ASSERT_EQUAL_UINT8(1, s.removeOwner("a"));
    TEST_ASSERT_NULL(s.find(a2));
    TEST_ASSERT_NOT_NULL(s.find(b1));
    TEST_ASSERT_NOT_NULL(s.find(u1));
    TEST_ASSERT_EQUAL_UINT8(0, s.removeOwner(""));
    TEST_ASSERT_NOT_NULL(s.find(u1));

    // The Alarms menu removes any alarm.
    TEST_ASSERT_TRUE(s.remove(nullptr, b1));
}

void test_ids_are_not_reused() {
    TestSchedule s;
    const AlarmClock c = at(utc(2026, 3, 10, 6, 0));
    const uint32_t first = s.add("a", repeat(7, 0, ALARM_DAYS_DAILY), "", c);
    TEST_ASSERT_TRUE(s.remove("a", first));
    const uint32_t second = s.add("a", repeat(7, 0, ALARM_DAYS_DAILY), "", c);
    TEST_ASSERT_NOT_EQUAL(first, second);
    TEST_ASSERT_FALSE(s.remove("a", first));
}

void test_label_sanitized() {
    char out[ALARM_LABEL_MAX + 1];
    AlarmSchedule::sanitizeLabel("Wake\x01 up\n\x7F!", out);
    TEST_ASSERT_EQUAL_STRING("Wake up!", out);

    AlarmSchedule::sanitizeLabel("M\xC3\xBC" "de", out);  // "Müde"
    TEST_ASSERT_EQUAL_STRING("M\x81" "de", out);           // CP437 u-umlaut

    AlarmSchedule::sanitizeLabel("a\xF0\x9F\x98\x80" "b", out);  // emoji has no CP437 glyph
    TEST_ASSERT_EQUAL_STRING("ab", out);

    AlarmSchedule::sanitizeLabel("0123456789012345678901234567890123456789", out);
    TEST_ASSERT_EQUAL_UINT(ALARM_LABEL_MAX, std::strlen(out));

    AlarmSchedule::sanitizeLabel(nullptr, out);
    TEST_ASSERT_EQUAL_STRING("", out);

    TestSchedule s;
    const uint32_t id = s.add("p", repeat(7, 0, ALARM_DAYS_DAILY), "Tea\tTime", at(utc(2026, 3, 10, 6, 0)));
    TEST_ASSERT_EQUAL_STRING("TeaTime", s.find(id)->label);
}

void test_edit_replaces_time_and_enables() {
    TestSchedule s;
    const AlarmClock c = at(utc(2026, 3, 10, 6, 0));
    const uint32_t id = s.add(nullptr, repeat(7, 0, ALARM_DAYS_DAILY), "old", c);
    TEST_ASSERT_TRUE(s.setEnabled(id, false, c));
    TEST_ASSERT_TRUE(s.edit(id, repeat(6, 45, ALARM_DAYS_WORKDAYS), "new", c));
    const AlarmEntry* e = s.find(id);
    TEST_ASSERT_TRUE(e->enabled);
    TEST_ASSERT_EQUAL_STRING("new", e->label);
    TEST_ASSERT_EQUAL_INT64(utc(2026, 3, 10, 6, 45), s.nextEvent(c));
    TEST_ASSERT_FALSE(s.edit(id + 1, repeat(6, 45, ALARM_DAYS_DAILY), "", c));
}

// ---------------------------------------------------------------------------
// Alarm view
// ---------------------------------------------------------------------------

namespace {

/** \brief Root view standing in for the lock screen; counts what reaches it. */
class LockRoot : public ViewBase {
public:
    void render(bool) override {}
    InputResult onKey(char) override { ++keys; return InputResult::CONSUMED; }
    InputResult onLongPress(char) override { ++keys; return InputResult::CONSUMED; }
    InputResult onCancel() override { ++keys; return InputResult::CONSUMED; }
    const char* getName() const override { return "LockRoot"; }
    int keys = 0;
};

LockRoot s_lock;
AlarmView s_alarm;
int s_stops = 0;
int s_snoozes = 0;

/** \brief The owner closes the view, as AlarmService does. */
void onStop() {
    ++s_stops;
    ViewStack::instance().remove(&s_alarm);
}
void onSnooze() {
    ++s_snoozes;
    ViewStack::instance().remove(&s_alarm);
}

void showAlarmOverLock() {
    auto& stack = ViewStack::instance();
    stack.popToRoot();
    if (stack.depth() == 0) stack.push(&s_lock);
    s_lock.keys = 0;
    s_stops = 0;
    s_snoozes = 0;
    s_alarm.setActions(onStop, onSnooze);
    stack.push(&s_alarm);
}

}  // namespace

void test_view_y_stops() {
    showAlarmOverLock();
    ViewStack::instance().dispatchKey(KEY_YES);
    TEST_ASSERT_EQUAL_INT(1, s_stops);
    TEST_ASSERT_EQUAL_INT(0, s_snoozes);
    TEST_ASSERT_EQUAL_UINT8(1, ViewStack::instance().depth());
    TEST_ASSERT_EQUAL_PTR(&s_lock, ViewStack::instance().current());
    TEST_ASSERT_EQUAL_INT(0, s_lock.keys);
}

void test_view_n_snoozes() {
    showAlarmOverLock();
    ViewStack::instance().dispatchKey(KEY_NO);
    TEST_ASSERT_EQUAL_INT(0, s_stops);
    TEST_ASSERT_EQUAL_INT(1, s_snoozes);
    TEST_ASSERT_EQUAL_PTR(&s_lock, ViewStack::instance().current());
    TEST_ASSERT_EQUAL_INT(0, s_lock.keys);
}

void test_view_long_n_stops() {
    showAlarmOverLock();
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, ViewStack::instance().dispatchLongPress(KEY_NO));
    TEST_ASSERT_EQUAL_INT(1, s_stops);
    TEST_ASSERT_EQUAL_INT(0, s_snoozes);
    TEST_ASSERT_EQUAL_PTR(&s_lock, ViewStack::instance().current());
    TEST_ASSERT_EQUAL_INT(0, s_lock.keys);
}

void test_view_other_keys_give_no_access() {
    showAlarmOverLock();
    auto& stack = ViewStack::instance();
    for (char key : {'0', '1', '2', '3', '5', '8', '9'}) stack.dispatchKey(key);
    for (char key : {'0', '3', '5', KEY_YES}) stack.dispatchLongPress(key);
    TEST_ASSERT_EQUAL_INT(0, s_lock.keys);
    TEST_ASSERT_EQUAL_INT(0, s_stops);
    TEST_ASSERT_EQUAL_INT(0, s_snoozes);
    TEST_ASSERT_EQUAL_PTR(&s_alarm, stack.current());
    stack.remove(&s_alarm);
}

// ---------------------------------------------------------------------------
// Alarm service: removing or disabling the ringing alarm ends the ring
// ---------------------------------------------------------------------------

namespace {

/** \brief Set clock at UTC whose time the test moves. */
class FakeClock : public cdc::hal::IRtc {
public:
    time_t now = 0;
    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState::STARTED; }
    const char* getName() const override { return "rtc"; }
    void getTime(struct tm*) const override {}
    void getTimeStr(char*, size_t) const override {}
    void getDateStr(char*, size_t) const override {}
    bool setTime(int, int, int) override { return false; }
    bool setDate(int, int, int) override { return false; }
    bool setTimestamp(time_t) override { return false; }
    time_t getTimestamp() const override { return now; }
    bool isTimeSet() const override { return true; }
    time_t getLastSetTime() const override { return now; }
    cdc::hal::ExternalClockReading syncExternalClock(cdc::hal::ClockSync) override { return {}; }
    void releaseExternalClock() override {}
    void setTimezoneOffset(int8_t) override {}
    int8_t getTimezoneOffset() const override { return 0; }
    void setDaylightSaving(bool) override {}
    bool isDaylightSaving() const override { return false; }
};

FakeClock s_clock;
constexpr const char* PLUGIN = "demo_plugin";
constexpr uint32_t POLL_MS = 1000;

/** \brief Adds a daily alarm of \p owner one minute ahead, on a day no other
 *         test uses, and polls until it rings over the lock screen. */
uint32_t ringNewAlarm(const char* owner) {
    static int day = 1;
    auto& service = AlarmService::instance();
    service.init(&s_clock, nullptr);
    auto& stack = ViewStack::instance();
    stack.popToRoot();
    if (stack.depth() == 0) stack.push(&s_lock);

    s_clock.now = utc(2026, 4, day++, 7, 0);
    const uint32_t id = service.add(owner, repeat(7, 1, ALARM_DAYS_DAILY), "wake");
    s_clock.now += MINUTE;
    service.poll(POLL_MS);
    s_backlightRestores = 0;
    return id;
}

bool alarmViewShown() {
    const IView* top = ViewStack::instance().current();
    return top && std::strcmp(top->getName(), "AlarmView") == 0;
}

void assertRingEnded() {
    TEST_ASSERT_FALSE(AlarmService::instance().isRinging());
    TEST_ASSERT_FALSE(alarmViewShown());
    TEST_ASSERT_EQUAL_PTR(&s_lock, ViewStack::instance().current());
    TEST_ASSERT_EQUAL_INT(1, s_backlightRestores);
}

}  // namespace

void test_service_delete_ringing_alarm_ends_ring() {
    const uint32_t id = ringNewAlarm(nullptr);
    TEST_ASSERT_NOT_EQUAL(0, id);
    TEST_ASSERT_TRUE(AlarmService::instance().isRinging());
    TEST_ASSERT_TRUE(alarmViewShown());

    TEST_ASSERT_TRUE(AlarmService::instance().remove(nullptr, id));
    assertRingEnded();
}

void test_service_disable_ringing_alarm_ends_ring() {
    auto& service = AlarmService::instance();
    const uint32_t id = ringNewAlarm(PLUGIN);
    TEST_ASSERT_TRUE(service.isRinging());

    TEST_ASSERT_TRUE(service.setEnabled(id, false));
    assertRingEnded();
    // Disabled, not finished: the plugin's alarm stays.
    AlarmEntry e{};
    TEST_ASSERT_TRUE(service.find(id, e));
    TEST_ASSERT_FALSE(e.enabled);
    TEST_ASSERT_TRUE(service.remove(nullptr, id));
}

void test_service_plugin_clear_ends_ring() {
    ringNewAlarm(PLUGIN);
    TEST_ASSERT_TRUE(AlarmService::instance().isRinging());

    TEST_ASSERT_EQUAL_UINT8(1, AlarmService::instance().removeOwner(PLUGIN));
    assertRingEnded();
}

void test_service_change_to_other_alarm_keeps_ring() {
    auto& service = AlarmService::instance();
    const uint32_t id = ringNewAlarm(nullptr);
    const uint32_t other = service.add(nullptr, repeat(12, 0, ALARM_DAYS_DAILY), "");
    TEST_ASSERT_NOT_EQUAL(0, other);

    TEST_ASSERT_TRUE(service.setEnabled(other, false));
    TEST_ASSERT_TRUE(service.remove(nullptr, other));
    TEST_ASSERT_TRUE(service.isRinging());
    TEST_ASSERT_TRUE(alarmViewShown());
    TEST_ASSERT_EQUAL_INT(0, s_backlightRestores);

    service.stop();
    assertRingEnded();
    TEST_ASSERT_TRUE(service.remove(nullptr, id));
}

void test_service_remove_all_mixed_owners() {
    auto& service = AlarmService::instance();
    service.init(&s_clock, nullptr);
    s_clock.now = utc(2026, 5, 1, 7, 0);
    const uint32_t user = service.add(nullptr, repeat(8, 0, ALARM_DAYS_DAILY), "");
    TEST_ASSERT_NOT_EQUAL(0, service.add(PLUGIN, repeat(9, 0, ALARM_DAYS_DAILY), ""));
    const uint32_t other = service.add("other_plugin", once(s_clock.now + HOUR), "");
    TEST_ASSERT_TRUE(service.setEnabled(other, false));

    TEST_ASSERT_EQUAL_UINT8(3, service.removeAll());
    AlarmEntry entries[AlarmSchedule::CAPACITY];
    TEST_ASSERT_EQUAL_UINT8(0, service.list(entries, AlarmSchedule::CAPACITY, nullptr));
    const uint32_t next = service.add(nullptr, repeat(8, 0, ALARM_DAYS_DAILY), "");
    TEST_ASSERT_GREATER_THAN_UINT32(other, next);
    TEST_ASSERT_GREATER_THAN_UINT32(user, other);
    TEST_ASSERT_EQUAL_UINT8(1, service.removeAll());
}

void test_service_remove_all_ends_ring() {
    auto& service = AlarmService::instance();
    ringNewAlarm(PLUGIN);
    TEST_ASSERT_NOT_EQUAL(0, service.add(nullptr, repeat(12, 0, ALARM_DAYS_DAILY), ""));
    TEST_ASSERT_TRUE(service.isRinging());

    TEST_ASSERT_EQUAL_UINT8(2, service.removeAll());
    assertRingEnded();
}

void test_service_remove_all_empty() {
    auto& service = AlarmService::instance();
    service.init(&s_clock, nullptr);
    TEST_ASSERT_EQUAL_UINT8(0, service.removeAll());
    TEST_ASSERT_FALSE(service.isRinging());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_daily_rings_today_or_tomorrow);
    RUN_TEST(test_weekday_masks);
    RUN_TEST(test_timezone_sets_day_and_time);
    RUN_TEST(test_month_year_and_leap_day);
    RUN_TEST(test_due_once_per_occurrence_within_window);
    RUN_TEST(test_missed_occurrence_does_not_ring);
    RUN_TEST(test_adding_or_enabling_after_the_time_does_not_ring);
    RUN_TEST(test_disabled_alarm_never_due);
    RUN_TEST(test_user_once_disabled_after_ringing);
    RUN_TEST(test_plugin_once_deleted_after_ringing);
    RUN_TEST(test_repeating_alarm_stays_after_ringing);
    RUN_TEST(test_snooze_rings_again);
    RUN_TEST(test_expired_once_finished_unless_ringing_or_snoozed);
    RUN_TEST(test_repeating_alarm_never_expires);
    RUN_TEST(test_passed_once_cannot_be_enabled);
    RUN_TEST(test_disabling_drops_snooze);
    RUN_TEST(test_clock_not_set_nothing_rings_or_is_set);
    RUN_TEST(test_one_pool_for_user_and_plugins);
    RUN_TEST(test_invalid_times_rejected);
    RUN_TEST(test_owner_removes_only_its_own);
    RUN_TEST(test_ids_are_not_reused);
    RUN_TEST(test_label_sanitized);
    RUN_TEST(test_edit_replaces_time_and_enables);
    RUN_TEST(test_view_y_stops);
    RUN_TEST(test_view_n_snoozes);
    RUN_TEST(test_view_long_n_stops);
    RUN_TEST(test_view_other_keys_give_no_access);
    RUN_TEST(test_service_delete_ringing_alarm_ends_ring);
    RUN_TEST(test_service_disable_ringing_alarm_ends_ring);
    RUN_TEST(test_service_plugin_clear_ends_ring);
    RUN_TEST(test_service_change_to_other_alarm_keeps_ring);
    RUN_TEST(test_service_remove_all_mixed_owners);
    RUN_TEST(test_service_remove_all_ends_ring);
    RUN_TEST(test_service_remove_all_empty);
    return UNITY_END();
}
