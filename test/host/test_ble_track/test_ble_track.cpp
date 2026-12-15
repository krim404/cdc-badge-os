// Host unit tests for the RSSI tracking ring (cdc_hal/RssiTrack.h):
//   - only packets of the tracked address are recorded
//   - nothing is recorded while no address is tracked
//   - take() returns the samples oldest first and removes them; samples
//     beyond its capacity stay for the next call
//   - a packet beyond the capacity overwrites the oldest one
//   - the age is the time since the packet, across the 32-bit wraparound
//   - stop() and a new start() drop every recorded sample
// Run with: pio test -e native -f host/test_ble_track

#include <unity.h>

#include <cstdint>
#include <cstring>

#include "cdc_hal/RssiTrack.h"

namespace {

using cdc::hal::RssiSample;
using cdc::hal::RssiTrack;

constexpr size_t kCap = RssiTrack::kCapacity;
constexpr uint32_t kNowMs = 100000;
constexpr int8_t kRssi = -60;

RssiTrack g_track;
RssiSample g_out[kCap * 2];

/// Address whose bytes are all \p b.
struct Addr {
    uint8_t v[RssiTrack::kAddrLen];
};
Addr addr(uint8_t b) {
    Addr a;
    std::memset(a.v, b, sizeof(a.v));
    return a;
}

const Addr kTarget = addr(0xA1);
const Addr kOther = addr(0xB2);

size_t takeAll(uint32_t nowMs = kNowMs) {
    return g_track.take(g_out, sizeof(g_out) / sizeof(g_out[0]), nowMs);
}

}  // namespace

void setUp() {
    g_track.stop();
    std::memset(g_out, 0, sizeof(g_out));
}

void tearDown() {}

void test_records_only_the_tracked_address() {
    g_track.start(kTarget.v);
    g_track.record(kOther.v, -40, kNowMs);
    g_track.record(kTarget.v, kRssi, kNowMs);
    Addr nearMiss = kTarget;
    nearMiss.v[RssiTrack::kAddrLen - 1] ^= 1;
    g_track.record(nearMiss.v, -41, kNowMs);

    TEST_ASSERT_EQUAL(1, takeAll());
    TEST_ASSERT_EQUAL_INT8(kRssi, g_out[0].rssi);
}

void test_inactive_ignores_packets() {
    g_track.record(kTarget.v, kRssi, kNowMs);
    TEST_ASSERT_EQUAL(0, takeAll());
}

void test_take_returns_oldest_first_and_clears() {
    g_track.start(kTarget.v);
    for (int i = 0; i < 3; i++) {
        g_track.record(kTarget.v, static_cast<int8_t>(-50 - i), kNowMs + i);
    }
    TEST_ASSERT_EQUAL(3, takeAll(kNowMs + 10));
    TEST_ASSERT_EQUAL_INT8(-50, g_out[0].rssi);
    TEST_ASSERT_EQUAL_INT8(-51, g_out[1].rssi);
    TEST_ASSERT_EQUAL_INT8(-52, g_out[2].rssi);
    TEST_ASSERT_EQUAL(0, takeAll());

    g_track.record(kTarget.v, -70, kNowMs + 20);
    TEST_ASSERT_EQUAL(1, takeAll(kNowMs + 20));
    TEST_ASSERT_EQUAL_INT8(-70, g_out[0].rssi);
}

void test_take_leaves_samples_beyond_its_capacity() {
    g_track.start(kTarget.v);
    for (int i = 0; i < 5; i++) {
        g_track.record(kTarget.v, static_cast<int8_t>(-50 - i), kNowMs);
    }
    TEST_ASSERT_EQUAL(2, g_track.take(g_out, 2, kNowMs));
    TEST_ASSERT_EQUAL_INT8(-50, g_out[0].rssi);
    TEST_ASSERT_EQUAL_INT8(-51, g_out[1].rssi);
    TEST_ASSERT_EQUAL(3, takeAll());
    TEST_ASSERT_EQUAL_INT8(-52, g_out[0].rssi);
    TEST_ASSERT_EQUAL_INT8(-54, g_out[2].rssi);
}

void test_full_ring_overwrites_oldest() {
    constexpr size_t kExtra = 5;
    g_track.start(kTarget.v);
    for (size_t i = 0; i < kCap + kExtra; i++) {
        g_track.record(kTarget.v, static_cast<int8_t>(-(int)i), kNowMs + i);
    }
    TEST_ASSERT_EQUAL(kCap, takeAll(kNowMs + kCap + kExtra));
    for (size_t i = 0; i < kCap; i++) {
        TEST_ASSERT_EQUAL_INT8(-(int)(i + kExtra), g_out[i].rssi);
    }
    TEST_ASSERT_EQUAL(0, takeAll());
}

void test_age_is_time_since_the_packet() {
    constexpr uint32_t kBeforeWrap = UINT32_MAX - 99;
    constexpr uint32_t kAfterWrap = 50;
    g_track.start(kTarget.v);
    g_track.record(kTarget.v, kRssi, kNowMs);
    g_track.record(kTarget.v, kRssi, kNowMs + 250);
    TEST_ASSERT_EQUAL(2, takeAll(kNowMs + 1000));
    TEST_ASSERT_EQUAL_UINT32(1000, g_out[0].ageMs);
    TEST_ASSERT_EQUAL_UINT32(750, g_out[1].ageMs);

    g_track.record(kTarget.v, kRssi, kBeforeWrap);
    TEST_ASSERT_EQUAL(1, takeAll(kAfterWrap));
    TEST_ASSERT_EQUAL_UINT32(150, g_out[0].ageMs);
}

void test_stop_and_restart_drop_samples() {
    g_track.start(kTarget.v);
    g_track.record(kTarget.v, kRssi, kNowMs);
    g_track.stop();
    TEST_ASSERT_EQUAL(0, takeAll());
    g_track.record(kTarget.v, kRssi, kNowMs);
    TEST_ASSERT_EQUAL(0, takeAll());

    g_track.start(kTarget.v);
    g_track.record(kTarget.v, kRssi, kNowMs);
    g_track.start(kOther.v);
    TEST_ASSERT_EQUAL(0, takeAll());
    g_track.record(kTarget.v, kRssi, kNowMs);
    g_track.record(kOther.v, -45, kNowMs);
    TEST_ASSERT_EQUAL(1, takeAll());
    TEST_ASSERT_EQUAL_INT8(-45, g_out[0].rssi);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_records_only_the_tracked_address);
    RUN_TEST(test_inactive_ignores_packets);
    RUN_TEST(test_take_returns_oldest_first_and_clears);
    RUN_TEST(test_take_leaves_samples_beyond_its_capacity);
    RUN_TEST(test_full_ring_overwrites_oldest);
    RUN_TEST(test_age_is_time_since_the_packet);
    RUN_TEST(test_stop_and_restart_drop_samples);
    return UNITY_END();
}
