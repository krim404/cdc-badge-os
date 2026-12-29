/**
 * \file
 * \brief Host unit tests for the hardware-free parts of the plugin triggers:
 *        frames cut from the byte stream, the mailbox with its lifetime and
 *        wiping, a frame that is still in front of the scanner, the pulses of
 *        a pin, the limit of a locked badge and the choice of the owners.
 * Run with: pio test -e native
 */

#include <unity.h>

#include "../../../components/plugin_manager/include/plugin_manager/TriggerCore.h"

#include <string>
#include <vector>

using namespace cdc::plugin_manager;
using Fed = UartTriggerMailbox::Fed;

static constexpr uint32_t SILENCE  = UartFrameReader::SILENCE_MS;
static constexpr uint32_t AWAY     = UartLastFrame::AWAY_MS;
static constexpr uint32_t LIFETIME = TRIGGER_LIFETIME_MS;

static std::vector<uint8_t> s_storage;
static UartTriggerMailbox s_box;

static Fed feed(const std::string& bytes, uint32_t now) {
    return s_box.feed(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), now);
}

static void silence(uint32_t from, uint32_t ms) {
    feed("", from);
    feed("", from + ms);
}

static std::string frame(const std::string& data, char head = 3) {
    return std::string{head, static_cast<char>(data.size() >> 8), static_cast<char>(data.size() & 0xFF)} + data;
}

static std::string readAll() {
    std::string out(s_box.available(), '\0');
    TEST_ASSERT_EQUAL_size_t(out.size(), s_box.read(reinterpret_cast<uint8_t*>(&out[0]), out.size()));
    return out;
}

static void assertWiped() {
    for (uint8_t b : s_storage) TEST_ASSERT_EQUAL_HEX8(0, b);
}

/// A mailbox on a port that opens at 0.
void setUp(void) {
    s_storage.assign(UartTriggerMailbox::STORAGE_BYTES, 0);
    s_box.reset({3, 4});
    s_box.setStorage(s_storage.data());
    s_box.portOpened(0);
}
void tearDown(void) { s_box.reset({}); }

static void test_frame_in_pieces(void) {
    const std::string f = frame("hello", 4);
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Nothing), static_cast<int>(feed(f.substr(0, 2), 200)));
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Nothing), static_cast<int>(feed(f.substr(2, 4), 250)));
    TEST_ASSERT_EQUAL_size_t(0, s_box.available());
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Frame), static_cast<int>(feed(f.substr(6), 300)));
    TEST_ASSERT_TRUE(f == readAll());
    TEST_ASSERT_EQUAL_size_t(0, s_box.available());
    assertWiped();
}

static void test_largest_frame_and_bad_lengths(void) {
    const std::string big(UartFrameReader::DATA_MAX, '7');
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Frame), static_cast<int>(feed(frame(big), 200)));
    TEST_ASSERT_TRUE(frame(big) == readAll());
    feed(frame(big + "7"), 300);
    TEST_ASSERT_EQUAL_size_t(0, s_box.available());
    silence(400, SILENCE);
    feed(frame(""), 600);
    TEST_ASSERT_EQUAL_size_t(0, s_box.available());
    assertWiped();
}

static void test_cut_frame_is_skipped_up_to_the_silence(void) {
    s_box.skipUntilSilence();
    feed(std::string("ail of a frame") + frame("x"), 200);
    TEST_ASSERT_EQUAL_size_t(0, s_box.available());
    silence(300, SILENCE - 1);
    feed(frame("x"), 300 + SILENCE - 1);
    TEST_ASSERT_EQUAL_size_t(0, s_box.available());
    silence(600, SILENCE);
    feed(frame("whole"), 800);
    TEST_ASSERT_TRUE(frame("whole") == readAll());
}

static void test_other_bytes_and_partial_frames_are_dropped(void) {
    feed(std::string("\x02\x00\x00\x01\x00\x33\x31", 7), 200);  // register reply of a scanner
    silence(250, SILENCE);
    feed(frame("abcdef").substr(0, 5), 400);
    silence(450, SILENCE);
    assertWiped();
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Frame), static_cast<int>(feed(frame("ok"), 600)));
}

static void test_late_poll_is_no_silence(void) {
    const std::string f = frame("abcdef");
    feed(f.substr(0, 4), 200);
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Frame), static_cast<int>(feed(f.substr(4), 5000)));
}

static void test_newer_frame_replaces_and_repeat_keeps_the_age(void) {
    feed(frame("first"), 1000);
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Repeat), static_cast<int>(feed(frame("first"), 2000)));
    s_box.expire(1000 + LIFETIME - 1);
    TEST_ASSERT_TRUE(s_box.available() > 0);
    s_box.expire(1000 + LIFETIME);
    TEST_ASSERT_EQUAL_size_t(0, s_box.available());
    assertWiped();

    feed(frame("a longer one"), 500000);
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Frame), static_cast<int>(feed(frame("new") + frame("newer"), 501000)));
    s_box.expire(500000 + LIFETIME);
    TEST_ASSERT_TRUE(frame("newer") == readAll());
    assertWiped();
}

static void test_broken_newer_frame_leaves_the_waiting_one(void) {
    feed(frame("keep"), 1000);
    feed(frame("broken").substr(0, 5), 1100);
    silence(1200, SILENCE);
    TEST_ASSERT_TRUE(frame("keep") == readAll());
}

static void test_partial_read_discard_and_end_wipe(void) {
    uint8_t out[4];
    feed(frame("secret"), 1000);
    TEST_ASSERT_EQUAL_size_t(4, s_box.read(out, sizeof(out)));
    TEST_ASSERT_EQUAL_size_t(5, s_box.available());
    feed(frame("other").substr(0, 5), 1100);
    s_box.discard();
    assertWiped();

    silence(1200, SILENCE);
    feed(frame("another"), 2000);
    s_box.reset({3, 4});
    assertWiped();
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Nothing), static_cast<int>(feed(frame("x"), 3000)));
}

static void test_limit_rests_until_the_unlock(void) {
    TriggerLimit limit;
    for (int i = 0; i < TriggerLimit::LIMIT; ++i) {
        TEST_ASSERT_FALSE(limit.reached());
        limit.noteEvent();
        limit.noteTimerWake();
    }
    TEST_ASSERT_TRUE(limit.reached());
    limit.noteTimerWake();
    TEST_ASSERT_TRUE(limit.reached());
    limit.reset();
    TEST_ASSERT_FALSE(limit.reached());
}

static void test_silent_wakeups_count_only_in_a_row(void) {
    TriggerLimit limit;
    for (int i = 0; i < 10; ++i) {
        limit.noteSilentWake();
        limit.noteSilentWake();
        limit.noteTimerWake();
    }
    TEST_ASSERT_FALSE(limit.reached());
    for (int i = 0; i < TriggerLimit::LIMIT; ++i) limit.noteSilentWake();
    TEST_ASSERT_TRUE(limit.reached());
}

static void test_the_frame_the_owner_took_is_ignored_until_it_was_away(void) {
    // The owner reads A from its UART and closes the port; A stays in view.
    const std::string a = frame("A");
    s_box.noteTaken(reinterpret_cast<const uint8_t*>(a.data()), a.size(), 1000);
    s_box.portOpened(1500);
    for (uint32_t t = 2000; t < 20000; t += AWAY - 1) {
        TEST_ASSERT_EQUAL(static_cast<int>(Fed::Nothing), static_cast<int>(feed(a, t)));
    }
    assertWiped();
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Frame), static_cast<int>(feed(frame("B"), 20000)));
    readAll();
    s_box.noteTaken(reinterpret_cast<const uint8_t*>(a.data()), a.size(), 21000);
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Nothing), static_cast<int>(feed(a, 21000 + AWAY - 1)));
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Frame), static_cast<int>(feed(a, 21000 + 2 * AWAY)));
}

static void test_nothing_is_dropped_without_a_known_frame(void) {
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Frame), static_cast<int>(feed(frame("first"), 0)));
    s_box.reset({3, 4});
    s_box.setStorage(s_storage.data());
    s_box.portOpened(10);
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Frame), static_cast<int>(feed(frame("first"), 20)));
}

static void test_a_repeat_lost_while_the_port_reopens_is_still_the_same(void) {
    const std::string a = frame("A");
    s_box.noteTaken(reinterpret_cast<const uint8_t*>(a.data()), a.size(), 1000);
    s_box.portOpened(1000 + AWAY + 100);
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Nothing), static_cast<int>(feed(a, 1000 + AWAY + 900)));
    // Long after the owner saw it the same code is a new one.
    s_box.portOpened(60000);
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Frame), static_cast<int>(feed(a, 60010)));
}

static void test_a_dismissed_frame_does_not_come_back(void) {
    feed(frame("no"), 1000);
    feed(frame("no"), 2000);
    s_box.discard();
    silence(2100, SILENCE);
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Nothing), static_cast<int>(feed(frame("no"), 3000)));
    TEST_ASSERT_EQUAL(static_cast<int>(Fed::Frame), static_cast<int>(feed(frame("yes"), 3100)));
}

static constexpr int64_t MS = 1000;

static void test_pin_level_counts_after_the_debounce_time_once(void) {
    GpioPulseDetector d;
    d.begin(false, 20);
    TEST_ASSERT_TRUE(d.edge(true, 0));
    TEST_ASSERT_FALSE(d.poll(true, 19 * MS));
    TEST_ASSERT_TRUE(d.poll(true, 20 * MS));
    TEST_ASSERT_FALSE(d.poll(true, 500 * MS));
    d.edge(false, 600 * MS);
    d.edge(true, 601 * MS);  // the contact bounces on release
    d.edge(false, 602 * MS);
    TEST_ASSERT_FALSE(d.poll(false, 650 * MS));
}

static void test_short_press_between_two_polls_counts(void) {
    GpioPulseDetector d;
    d.begin(false, 20);
    d.edge(true, 0);
    d.edge(false, 1 * MS);
    d.edge(true, 2 * MS);
    d.edge(false, 30 * MS);
    TEST_ASSERT_TRUE(d.poll(false, 50 * MS));
    TEST_ASSERT_FALSE(d.poll(false, 100 * MS));
}

static void test_glitches_and_an_active_start_level_do_not_count(void) {
    GpioPulseDetector d;
    d.begin(true, 20);
    TEST_ASSERT_FALSE(d.poll(true, 1000 * MS));
    d.edge(false, 1100 * MS);
    d.edge(true, 1200 * MS);
    d.edge(false, 1200 * MS + 500);
    TEST_ASSERT_FALSE(d.poll(false, 1250 * MS));
    TEST_ASSERT_TRUE(d.edge(true, 1300 * MS));
    TEST_ASSERT_TRUE(d.poll(true, 1350 * MS));
}

static void test_noisy_pin_switches_its_interrupt_off(void) {
    GpioPulseDetector d;
    d.begin(false, 20);
    int edges = 1;
    while (d.edge(edges % 2 != 0, edges)) ++edges;
    TEST_ASSERT_EQUAL(GpioPulseDetector::EDGES_MAX, edges);
    TEST_ASSERT_FALSE(d.poll(false, 50 * MS));
    TEST_ASSERT_TRUE(d.edge(true, 51 * MS));
}

static TriggerCandidate candidate(const char* id, bool confirmed, bool enabled, int uart_pin, int gpio_pin) {
    TriggerCandidate c;
    c.id = id;
    c.confirmed = confirmed;
    c.enabled = enabled;
    if (uart_pin >= 0) c.uart = UartTriggerSpec{static_cast<uint8_t>(uart_pin), 9600, {3, 4}};
    if (gpio_pin >= 0) c.gpio = GpioTriggerSpec{static_cast<uint8_t>(gpio_pin), false, GpioTriggerSpec::Pull::Up, 20};
    return c;
}

static void test_owner_is_the_first_allowed_and_enabled(void) {
    std::vector<TriggerCandidate> c = {candidate("new", false, true, 3, 4), candidate("off", true, false, 3, 4),
                                       candidate("button", true, true, -1, 4), candidate("scan", true, true, 3, -1),
                                       candidate("late", true, true, 3, 5)};
    TEST_ASSERT_EQUAL(3, uartTriggerOwner(c));
    TEST_ASSERT_EQUAL(2, gpioTriggerOwner(c));
    c[1].enabled = true;
    TEST_ASSERT_EQUAL(1, uartTriggerOwner(c));
    TEST_ASSERT_EQUAL(1, gpioTriggerOwner(c));
    TEST_ASSERT_EQUAL(-1, uartTriggerOwner({}));
    TEST_ASSERT_EQUAL(-1, gpioTriggerOwner({candidate("new", false, true, -1, 4)}));
}

static void test_pin_of_the_uart_trigger_is_no_gpio_trigger(void) {
    const std::vector<TriggerCandidate> c = {candidate("button", true, true, -1, 3), candidate("scan", true, true, 3, -1),
                                             candidate("other", true, true, -1, 2)};
    TEST_ASSERT_EQUAL(1, uartTriggerOwner(c));
    TEST_ASSERT_EQUAL(2, gpioTriggerOwner(c));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_frame_in_pieces);
    RUN_TEST(test_largest_frame_and_bad_lengths);
    RUN_TEST(test_cut_frame_is_skipped_up_to_the_silence);
    RUN_TEST(test_other_bytes_and_partial_frames_are_dropped);
    RUN_TEST(test_late_poll_is_no_silence);
    RUN_TEST(test_newer_frame_replaces_and_repeat_keeps_the_age);
    RUN_TEST(test_broken_newer_frame_leaves_the_waiting_one);
    RUN_TEST(test_partial_read_discard_and_end_wipe);
    RUN_TEST(test_limit_rests_until_the_unlock);
    RUN_TEST(test_silent_wakeups_count_only_in_a_row);
    RUN_TEST(test_the_frame_the_owner_took_is_ignored_until_it_was_away);
    RUN_TEST(test_nothing_is_dropped_without_a_known_frame);
    RUN_TEST(test_a_repeat_lost_while_the_port_reopens_is_still_the_same);
    RUN_TEST(test_a_dismissed_frame_does_not_come_back);
    RUN_TEST(test_pin_level_counts_after_the_debounce_time_once);
    RUN_TEST(test_short_press_between_two_polls_counts);
    RUN_TEST(test_glitches_and_an_active_start_level_do_not_count);
    RUN_TEST(test_noisy_pin_switches_its_interrupt_off);
    RUN_TEST(test_owner_is_the_first_allowed_and_enabled);
    RUN_TEST(test_pin_of_the_uart_trigger_is_no_gpio_trigger);
    return UNITY_END();
}
