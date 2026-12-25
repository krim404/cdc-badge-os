// Host unit tests for the keypad event state machine (cdc_hal/KeypadScanner.h):
//   - a digit is queued at key-down, Y one scan later or at release, N at
//     release while long press is enabled (its long press is the system cancel)
//   - deferred short press: queued at release, dropped after a long press
//   - long press fires once; key repeat replaces it
//   - the N+Y rescue chord fires once per hold and again right after release,
//     takes no short press or long press of N or Y with it, and its remainders
//     queue nothing until every key is released
//   - rollover from one key to another, bits outside the key mask
//   - keys held at ignoreHeldKeys() stay silent until released
//   - key lock: 1+9 locks only while armed, 1+9 alone for the full hold time
//     unlocks, a locked keypad queues nothing and never fires the rescue chord,
//     and a disarmed lock passes every key
// Run with: pio test -e native

#include <string>
#include <unity.h>

#include "cdc_hal/KeypadScanner.h"

using cdc::hal::Key;
using cdc::hal::KeypadScanner;
using cdc::hal::keypadBit;

static constexpr uint32_t kScanMs = 60;
static constexpr uint32_t kLongMs = 800;
static constexpr uint16_t kN = keypadBit(Key::KEY_NO);
static constexpr uint16_t kY = keypadBit(Key::KEY_YES);
static constexpr uint16_t k1 = keypadBit(Key::KEY_1);
static constexpr uint16_t k2 = keypadBit(Key::KEY_2);
static constexpr uint16_t k9 = keypadBit(Key::KEY_9);
static constexpr uint32_t kUnlockMs = 2000;
static constexpr int kUnlockScans = kUnlockMs / kScanMs + 2;

struct Sink {
    std::string pressed;
    std::string longPressed;
    std::string edges;
    int chords = 0;
    void press(Key k) { pressed += static_cast<char>(k); }
    void edge(Key k, bool down) { edges += down ? '+' : '-'; edges += static_cast<char>(k); }
    void longPress(Key k) { longPressed += static_cast<char>(k); }
    void panicChord() { ++chords; }
};

static KeypadScanner g_scanner;
static Sink g_sink;
static KeypadScanner::Config g_cfg;
static uint32_t g_now;

void setUp(void) {
    g_scanner = KeypadScanner{};
    g_sink = Sink{};
    g_cfg = KeypadScanner::Config{};
    g_cfg.longPressEnabled = true;
    g_cfg.longPressMs = kLongMs;
    g_now = 0;
}
void tearDown(void) {}

/** Feeds the same key state for the given number of scans. */
static void scan(uint16_t pressed, int scans = 1) {
    for (int i = 0; i < scans; ++i) {
        g_now += kScanMs;
        g_scanner.sample(pressed, g_now, g_cfg, g_sink);
    }
}

static void test_digit_queued_at_key_down(void) {
    scan(k1);
    TEST_ASSERT_EQUAL_STRING("1", g_sink.pressed.c_str());
    scan(k1, 3);
    scan(0);
    TEST_ASSERT_EQUAL_STRING("1", g_sink.pressed.c_str());
    TEST_ASSERT_EQUAL_STRING("+1-1", g_sink.edges.c_str());
    TEST_ASSERT_EQUAL_STRING("", g_sink.longPressed.c_str());
}

static void test_n_and_y_wait_one_scan(void) {
    g_cfg.longPressEnabled = false;
    scan(kN);
    TEST_ASSERT_EQUAL_STRING("", g_sink.pressed.c_str());
    scan(kN);
    TEST_ASSERT_EQUAL_STRING("N", g_sink.pressed.c_str());
    scan(0);
    scan(kY);
    TEST_ASSERT_EQUAL_STRING("N", g_sink.pressed.c_str());
    scan(kY);
    TEST_ASSERT_EQUAL_STRING("NY", g_sink.pressed.c_str());
    scan(0);
    TEST_ASSERT_EQUAL_STRING("NY", g_sink.pressed.c_str());
}

static void test_n_waits_for_release_and_long_n_drops_short(void) {
    scan(kN, 3);
    TEST_ASSERT_EQUAL_STRING("", g_sink.pressed.c_str());
    scan(0);
    TEST_ASSERT_EQUAL_STRING("N", g_sink.pressed.c_str());
    scan(kN, kLongMs / kScanMs + 2);
    scan(0);
    TEST_ASSERT_EQUAL_STRING("N", g_sink.pressed.c_str());
    TEST_ASSERT_EQUAL_STRING("N", g_sink.longPressed.c_str());
}

static void test_deferred_press_on_release_and_dropped_after_long_press(void) {
    g_cfg.deferShortPress = true;
    scan(k1, 2);
    TEST_ASSERT_EQUAL_STRING("", g_sink.pressed.c_str());
    scan(0);
    TEST_ASSERT_EQUAL_STRING("1", g_sink.pressed.c_str());
    scan(k2, kLongMs / kScanMs + 2);
    scan(0);
    TEST_ASSERT_EQUAL_STRING("1", g_sink.pressed.c_str());
    TEST_ASSERT_EQUAL_STRING("2", g_sink.longPressed.c_str());
}

static void test_long_press_fires_once(void) {
    scan(k1, 3 * kLongMs / kScanMs);
    scan(0);
    TEST_ASSERT_EQUAL_STRING("1", g_sink.longPressed.c_str());
    TEST_ASSERT_EQUAL_STRING("1", g_sink.pressed.c_str());
}

static void test_key_repeat_replaces_long_press(void) {
    g_cfg.repeatInitialMs = 300;
    g_cfg.repeatPeriodMs = 120;
    scan(k2, 10);  // 60 ms after key-down up to 600 ms
    scan(0);
    TEST_ASSERT_EQUAL_STRING("2222", g_sink.pressed.c_str());
    TEST_ASSERT_EQUAL_STRING("", g_sink.longPressed.c_str());
}

static void test_chord_twice_in_a_row(void) {
    scan(kN | kY, 2);
    scan(0);
    scan(kN | kY, 2);
    scan(0);
    TEST_ASSERT_EQUAL_INT(2, g_sink.chords);
    TEST_ASSERT_EQUAL_STRING("", g_sink.pressed.c_str());
}

static void test_chord_fires_once_per_hold(void) {
    scan(kN | kY);
    scan(kN | kY | k1);
    scan(kN | kY, 20);
    scan(0);
    TEST_ASSERT_EQUAL_INT(1, g_sink.chords);
}

static void test_chord_takes_pending_n_and_its_long_press(void) {
    scan(kN);
    scan(kN | kY, 20);
    scan(0);
    TEST_ASSERT_EQUAL_INT(1, g_sink.chords);
    TEST_ASSERT_EQUAL_STRING("", g_sink.pressed.c_str());
    TEST_ASSERT_EQUAL_STRING("", g_sink.longPressed.c_str());
}

static void test_chord_remainder_stays_silent(void) {
    scan(kY);
    scan(kN | kY);
    scan(kN, 20);
    scan(0);
    scan(kY);
    scan(0);
    TEST_ASSERT_EQUAL_INT(1, g_sink.chords);
    TEST_ASSERT_EQUAL_STRING("Y", g_sink.pressed.c_str());
    TEST_ASSERT_EQUAL_STRING("", g_sink.longPressed.c_str());
}

static void test_rollover_and_back(void) {
    scan(k1);
    scan(k1 | k2);
    scan(k2);
    scan(0);
    scan(k1);
    scan(k1 | k2, 20);
    scan(k1, 20);
    scan(0);
    TEST_ASSERT_EQUAL_STRING("121", g_sink.pressed.c_str());
    TEST_ASSERT_EQUAL_STRING("", g_sink.longPressed.c_str());
}

static void test_bits_outside_mask_ignored(void) {
    static constexpr uint16_t kUnused = 1u << 12;
    scan(k1);
    scan(k1 | kUnused);
    scan(k1);
    scan(kUnused);
    TEST_ASSERT_EQUAL_STRING("1", g_sink.pressed.c_str());
    TEST_ASSERT_FALSE(g_scanner.anyHeld());
}

static void test_held_keys_ignored_until_release(void) {
    scan(k1);
    g_scanner.ignoreHeldKeys(g_sink);
    TEST_ASSERT_TRUE(g_scanner.anyHeld());
    scan(k1, 3 * kLongMs / kScanMs);
    scan(k2);
    scan(0);
    scan(k2);
    scan(0);
    TEST_ASSERT_EQUAL_STRING("12", g_sink.pressed.c_str());
    TEST_ASSERT_EQUAL_STRING("", g_sink.longPressed.c_str());
}

static void test_ignore_without_held_key_releases_at_next_scan(void) {
    g_scanner.ignoreHeldKeys(g_sink);
    scan(0);
    TEST_ASSERT_FALSE(g_scanner.anyHeld());
    scan(k1);
    TEST_ASSERT_EQUAL_STRING("1", g_sink.pressed.c_str());
}

/** Records whether the scanner still reports a held key at the late short press. */
struct HeldAtPress : Sink {
    bool held = false;
    void press(Key) { held = g_scanner.anyHeld(); }
};

static void test_held_until_the_release_press_is_queued(void) {
    g_cfg.deferShortPress = true;
    HeldAtPress sink;
    g_scanner.sample(kY, 0, g_cfg, sink);
    g_scanner.sample(0, kScanMs, g_cfg, sink);
    TEST_ASSERT_TRUE(sink.held);
    TEST_ASSERT_FALSE(g_scanner.anyHeld());
}

/** Arms the key lock as the lock screen does, with presses on release. */
static void armKeyLock(void) {
    g_cfg.deferShortPress = true;
    g_cfg.keyLockArmed = true;
    g_cfg.keyUnlockMs = kUnlockMs;
}

/** Arms and engages the key lock, then releases all keys. */
static void engageKeyLock(void) {
    armKeyLock();
    scan(k1 | k9);
    scan(0);
    TEST_ASSERT_TRUE(g_scanner.keyLocked());
}

static void test_key_lock_engages_on_staggered_chord_without_a_press(void) {
    armKeyLock();
    scan(k1);
    scan(k1 | k9);
    TEST_ASSERT_TRUE(g_scanner.keyLocked());
    scan(k9);
    scan(0);
    TEST_ASSERT_TRUE(g_scanner.keyLocked());
    TEST_ASSERT_EQUAL_STRING("", g_sink.pressed.c_str());
    TEST_ASSERT_EQUAL_STRING("", g_sink.longPressed.c_str());
}

static void test_key_lock_needs_arming(void) {
    scan(k1 | k9, kUnlockScans);
    scan(0);
    TEST_ASSERT_FALSE(g_scanner.keyLocked());
}

static void test_key_lock_hold_that_locked_never_unlocks(void) {
    armKeyLock();
    scan(k1 | k9, 3 * kUnlockScans);
    scan(k1);
    scan(k1 | k9, kUnlockScans);
    TEST_ASSERT_TRUE(g_scanner.keyLocked());
}

static void test_locked_keypad_queues_nothing(void) {
    engageKeyLock();
    scan(k2, 2);
    scan(0);
    scan(kN, kLongMs / kScanMs + 2);
    scan(0);
    scan(kN | kY, 2);
    scan(0);
    TEST_ASSERT_EQUAL_STRING("", g_sink.pressed.c_str());
    TEST_ASSERT_EQUAL_STRING("", g_sink.longPressed.c_str());
    TEST_ASSERT_EQUAL_INT(0, g_sink.chords);
}

static void test_key_unlock_needs_the_full_hold_of_the_chord_alone(void) {
    engageKeyLock();
    scan(k1 | k9, kUnlockScans / 2);
    TEST_ASSERT_TRUE(g_scanner.keyUnlockHeld());
    scan(k1 | k9 | k2);
    TEST_ASSERT_FALSE(g_scanner.keyUnlockHeld());
    scan(k1 | k9, kUnlockScans / 2 + 1);
    TEST_ASSERT_TRUE(g_scanner.keyLocked());
    scan(0);
    scan(k1 | k9, kUnlockScans);
    TEST_ASSERT_FALSE(g_scanner.keyLocked());
}

static void test_key_unlock_leaves_no_press_and_does_not_lock_again(void) {
    engageKeyLock();
    scan(k1 | k9, 2 * kUnlockScans);
    scan(k9);
    scan(k1 | k9);
    scan(k1);
    scan(0);
    TEST_ASSERT_FALSE(g_scanner.keyLocked());
    TEST_ASSERT_EQUAL_STRING("", g_sink.pressed.c_str());
    scan(k2);
    scan(0);
    TEST_ASSERT_EQUAL_STRING("2", g_sink.pressed.c_str());
}

static void test_key_unlock_counts_a_chord_held_at_wakeup(void) {
    engageKeyLock();
    g_scanner.ignoreHeldKeys(g_sink);
    scan(k1 | k9, kUnlockScans);
    TEST_ASSERT_FALSE(g_scanner.keyLocked());
}

static void test_disarmed_key_lock_passes_keys_and_stays_engaged(void) {
    engageKeyLock();
    g_cfg.keyLockArmed = false;
    scan(kY);
    scan(0);
    scan(k1 | k9, kUnlockScans);
    scan(0);
    TEST_ASSERT_EQUAL_STRING("Y", g_sink.pressed.c_str());
    TEST_ASSERT_TRUE(g_scanner.keyLocked());
}

static void test_key_held_while_the_lock_is_armed_again_stays_silent(void) {
    engageKeyLock();
    g_cfg.keyLockArmed = false;
    scan(k2);
    g_cfg.keyLockArmed = true;
    scan(k2);
    scan(0);
    TEST_ASSERT_EQUAL_STRING("", g_sink.pressed.c_str());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_key_lock_engages_on_staggered_chord_without_a_press);
    RUN_TEST(test_key_lock_needs_arming);
    RUN_TEST(test_key_lock_hold_that_locked_never_unlocks);
    RUN_TEST(test_locked_keypad_queues_nothing);
    RUN_TEST(test_key_unlock_needs_the_full_hold_of_the_chord_alone);
    RUN_TEST(test_key_unlock_leaves_no_press_and_does_not_lock_again);
    RUN_TEST(test_key_unlock_counts_a_chord_held_at_wakeup);
    RUN_TEST(test_disarmed_key_lock_passes_keys_and_stays_engaged);
    RUN_TEST(test_key_held_while_the_lock_is_armed_again_stays_silent);
    RUN_TEST(test_digit_queued_at_key_down);
    RUN_TEST(test_held_until_the_release_press_is_queued);
    RUN_TEST(test_n_and_y_wait_one_scan);
    RUN_TEST(test_n_waits_for_release_and_long_n_drops_short);
    RUN_TEST(test_deferred_press_on_release_and_dropped_after_long_press);
    RUN_TEST(test_long_press_fires_once);
    RUN_TEST(test_key_repeat_replaces_long_press);
    RUN_TEST(test_chord_twice_in_a_row);
    RUN_TEST(test_chord_fires_once_per_hold);
    RUN_TEST(test_chord_takes_pending_n_and_its_long_press);
    RUN_TEST(test_chord_remainder_stays_silent);
    RUN_TEST(test_rollover_and_back);
    RUN_TEST(test_bits_outside_mask_ignored);
    RUN_TEST(test_held_keys_ignored_until_release);
    RUN_TEST(test_ignore_without_held_key_releases_at_next_scan);
    return UNITY_END();
}
