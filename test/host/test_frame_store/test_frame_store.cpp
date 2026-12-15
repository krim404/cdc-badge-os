// Host unit tests for FrameStore, the frame copy behind the plugin frame
// sequence host API (host_frames_set / host_frames_play):
//   - load() takes exactly count frames of whole-byte rows: a length that is
//     one byte off, a zero or oversized width, height or count, a missing
//     buffer and a length that only matches a 32-bit wrapped product are
//     refused and leave the stored frames unchanged
//   - the frames are a copy, each bitmap points at its own frame
//   - clear() and a new load() replace the frames
//   - fits() accepts a box only inside the area, edges included, and nothing
//     while the store is empty or the area shrank below the frame
//   - a FrameSequencer plays the stored frames
// Compiles components/cdc_views/src/FrameStore.cpp against the neighbouring
// heap, NVS and FreeRTOS shims.
// Run with: pio test -e native -f host/test_frame_store

#include <cstring>
#include <vector>
#include <unity.h>

#include "../../../components/cdc_views/src/FrameStore.cpp"

using cdc::ui::FrameSequencer;
using cdc::ui::FrameStore;

namespace {

constexpr uint16_t kBodyW = 296;
constexpr uint16_t kBodyH = 98;
constexpr uint32_t kW = 12;  // two bytes per row, four padding bits
constexpr uint32_t kH = 5;
constexpr uint32_t kFrameBytes = 2 * kH;

/** \brief count frames of kW x kH; every byte of frame i is i + 1. */
std::vector<uint8_t> frames(uint32_t count) {
    std::vector<uint8_t> data(count * kFrameBytes);
    for (uint32_t i = 0; i < count; ++i) {
        std::memset(data.data() + i * kFrameBytes, static_cast<int>(i + 1), kFrameBytes);
    }
    return data;
}

FrameStore::Result load(FrameStore& store, const std::vector<uint8_t>& data, uint32_t len,
                        uint32_t w, uint32_t h, uint32_t count) {
    return store.load(data.data(), len, w, h, count, kBodyW, kBodyH);
}

}  // namespace

void setUp(void) {}
void tearDown(void) {}

void test_frame_bytes_pads_rows_to_whole_bytes() {
    TEST_ASSERT_EQUAL_UINT32(5, FrameStore::frameBytes(1, 5));
    TEST_ASSERT_EQUAL_UINT32(5, FrameStore::frameBytes(8, 5));
    TEST_ASSERT_EQUAL_UINT32(10, FrameStore::frameBytes(9, 5));
    TEST_ASSERT_EQUAL_UINT32(37 * 98, FrameStore::frameBytes(kBodyW, kBodyH));
}

void test_load_copies_frames_and_points_at_each() {
    FrameStore store;
    std::vector<uint8_t> data = frames(3);
    TEST_ASSERT_TRUE(load(store, data, 3 * kFrameBytes, kW, kH, 3) == FrameStore::Result::OK);
    std::memset(data.data(), 0xEE, data.size());

    const cdc::ui::FrameSet& set = store.frames();
    TEST_ASSERT_EQUAL_UINT8(3, set.count);
    TEST_ASSERT_EQUAL_INT16(kW, set.width);
    TEST_ASSERT_EQUAL_INT16(kH, set.height);
    TEST_ASSERT_NOT_NULL(set.bitmaps);
    for (uint8_t i = 0; i < 3; ++i) {
        TEST_ASSERT_NOT_NULL(set.bitmaps[i]);
        TEST_ASSERT_EACH_EQUAL_UINT8(i + 1, set.bitmaps[i], kFrameBytes);
    }
    TEST_ASSERT_EQUAL_PTR(set.bitmaps[0] + kFrameBytes, set.bitmaps[1]);
}

void test_load_takes_the_limits() {
    FrameStore store;
    std::vector<uint8_t> big(FrameStore::MAX_FRAMES * FrameStore::frameBytes(kBodyW, kBodyH));
    TEST_ASSERT_TRUE(store.load(big.data(), static_cast<uint32_t>(big.size()), kBodyW, kBodyH,
                                FrameStore::MAX_FRAMES, kBodyW, kBodyH) ==
                     FrameStore::Result::OK);
    TEST_ASSERT_EQUAL_UINT8(FrameStore::MAX_FRAMES, store.frames().count);

    std::vector<uint8_t> one(1);
    TEST_ASSERT_TRUE(store.load(one.data(), 1, 1, 1, 1, kBodyW, kBodyH) == FrameStore::Result::OK);
    TEST_ASSERT_EQUAL_UINT8(1, store.frames().count);
}

void test_load_refuses_out_of_range_and_keeps_frames() {
    FrameStore store;
    const std::vector<uint8_t> good = frames(2);
    TEST_ASSERT_TRUE(load(store, good, 2 * kFrameBytes, kW, kH, 2) == FrameStore::Result::OK);
    const uint8_t* const before = store.frames().bitmaps[0];

    const std::vector<uint8_t> data = frames(FrameStore::MAX_FRAMES + 1);
    const auto invalid = FrameStore::Result::INVALID;
    TEST_ASSERT_TRUE(load(store, data, 2 * kFrameBytes - 1, kW, kH, 2) == invalid);
    TEST_ASSERT_TRUE(load(store, data, 2 * kFrameBytes + 1, kW, kH, 2) == invalid);
    TEST_ASSERT_TRUE(load(store, data, 0, kW, kH, 0) == invalid);
    TEST_ASSERT_TRUE(load(store, data, 0, 0, kH, 2) == invalid);
    TEST_ASSERT_TRUE(load(store, data, 0, kW, 0, 2) == invalid);
    TEST_ASSERT_TRUE(load(store, data, (FrameStore::MAX_FRAMES + 1) * kFrameBytes, kW, kH,
                          FrameStore::MAX_FRAMES + 1) == invalid);
    TEST_ASSERT_TRUE(store.load(data.data(), FrameStore::frameBytes(kBodyW + 1, 1), kBodyW + 1, 1,
                                1, kBodyW, kBodyH) == invalid);
    TEST_ASSERT_TRUE(store.load(data.data(), FrameStore::frameBytes(1, kBodyH + 1), 1, kBodyH + 1,
                                1, kBodyW, kBodyH) == invalid);
    TEST_ASSERT_TRUE(store.load(nullptr, kFrameBytes, kW, kH, 1, kBodyW, kBodyH) == invalid);

    TEST_ASSERT_EQUAL_UINT8(2, store.frames().count);
    TEST_ASSERT_EQUAL_PTR(before, store.frames().bitmaps[0]);
}

void test_load_refuses_a_length_matching_only_a_wrapped_product() {
    FrameStore store;
    constexpr uint32_t kMaxDim = 0xFFFF;
    // 16 * 8192 * 65535 = 2^33 - 131072; its low 32 bits fit a uint32_t.
    const uint64_t product = static_cast<uint64_t>(FrameStore::MAX_FRAMES) *
                             FrameStore::frameBytes(kMaxDim, kMaxDim);
    const uint32_t wrapped = static_cast<uint32_t>(product);
    TEST_ASSERT_NOT_EQUAL(product, wrapped);
    uint8_t byte = 0;
    TEST_ASSERT_TRUE(store.load(&byte, wrapped, kMaxDim, kMaxDim, FrameStore::MAX_FRAMES, kMaxDim,
                                kMaxDim) == FrameStore::Result::INVALID);
    TEST_ASSERT_EQUAL_UINT8(0, store.frames().count);
}

void test_clear_and_reload_replace_frames() {
    FrameStore store;
    TEST_ASSERT_TRUE(load(store, frames(4), 4 * kFrameBytes, kW, kH, 4) == FrameStore::Result::OK);
    store.clear();
    TEST_ASSERT_EQUAL_UINT8(0, store.frames().count);
    TEST_ASSERT_NULL(store.frames().bitmaps);

    TEST_ASSERT_TRUE(load(store, frames(4), 4 * kFrameBytes, kW, kH, 4) == FrameStore::Result::OK);
    std::vector<uint8_t> wide(2 * 3 * 2, 0x77);
    TEST_ASSERT_TRUE(store.load(wide.data(), static_cast<uint32_t>(wide.size()), 16, 3, 2, kBodyW,
                                kBodyH) == FrameStore::Result::OK);
    TEST_ASSERT_EQUAL_UINT8(2, store.frames().count);
    TEST_ASSERT_EQUAL_INT16(16, store.frames().width);
    TEST_ASSERT_EACH_EQUAL_UINT8(0x77, store.frames().bitmaps[1], 6);
}

void test_fits_only_inside_the_area() {
    FrameStore store;
    TEST_ASSERT_FALSE(store.fits(0, 0, kBodyW, kBodyH));
    TEST_ASSERT_TRUE(load(store, frames(1), kFrameBytes, kW, kH, 1) == FrameStore::Result::OK);

    TEST_ASSERT_TRUE(store.fits(0, 0, kBodyW, kBodyH));
    TEST_ASSERT_TRUE(store.fits(kBodyW - kW, kBodyH - kH, kBodyW, kBodyH));
    TEST_ASSERT_FALSE(store.fits(kBodyW - kW + 1, 0, kBodyW, kBodyH));
    TEST_ASSERT_FALSE(store.fits(0, kBodyH - kH + 1, kBodyW, kBodyH));
    TEST_ASSERT_FALSE(store.fits(-1, 0, kBodyW, kBodyH));
    TEST_ASSERT_FALSE(store.fits(0, -1, kBodyW, kBodyH));
    TEST_ASSERT_FALSE(store.fits(INT32_MAX, 0, kBodyW, kBodyH));
    TEST_ASSERT_FALSE(store.fits(0, INT32_MIN, kBodyW, kBodyH));
    TEST_ASSERT_FALSE(store.fits(0, 0, kW - 1, kBodyH));
    TEST_ASSERT_FALSE(store.fits(0, 0, kBodyW, kH - 1));
}

void test_sequencer_plays_the_stored_frames() {
    FrameStore store;
    TEST_ASSERT_TRUE(load(store, frames(3), 3 * kFrameBytes, kW, kH, 3) == FrameStore::Result::OK);
    FrameSequencer seq;
    TEST_ASSERT_FALSE(seq.start(store.frames(), 1, 3));
    TEST_ASSERT_TRUE(seq.start(store.frames(), 2, 3, true, FrameSequencer::DEFAULT_FRAME_MS));
    TEST_ASSERT_EQUAL_UINT8(2, seq.frame());
    TEST_ASSERT_EQUAL_UINT8(3, seq.frames().bitmaps[seq.frame()][0]);

    uint32_t now = 0;
    TEST_ASSERT_TRUE(seq.tick(now, true) == FrameSequencer::Step::NONE);
    now += FrameSequencer::DEFAULT_FRAME_MS;
    TEST_ASSERT_TRUE(seq.tick(now, true) == FrameSequencer::Step::FRAME);
    TEST_ASSERT_EQUAL_UINT8(1, seq.frame());
    now += FrameSequencer::DEFAULT_FRAME_MS;
    TEST_ASSERT_TRUE(seq.tick(now, true) == FrameSequencer::Step::FRAME);
    TEST_ASSERT_EQUAL_UINT8(0, seq.frame());
    now += FrameSequencer::DEFAULT_FRAME_MS;
    TEST_ASSERT_TRUE(seq.tick(now, true) == FrameSequencer::Step::DONE);
    TEST_ASSERT_FALSE(seq.running());
}

void test_sequencer_skips_overdue_frames_and_keeps_its_total_time() {
    constexpr uint32_t kFrameMs = 200;
    constexpr uint8_t kLength = 12;
    constexpr uint32_t kStart = 1000;
    FrameStore store;
    TEST_ASSERT_TRUE(load(store, frames(kLength), kLength * kFrameBytes, kW, kH, kLength) ==
                     FrameStore::Result::OK);
    FrameSequencer seq;
    TEST_ASSERT_TRUE(seq.start(store.frames(), 0, kLength, false, kFrameMs));

    TEST_ASSERT_TRUE(seq.tick(kStart, true) == FrameSequencer::Step::NONE);
    // A frame stays until the next one is due, even with the panel idle.
    TEST_ASSERT_TRUE(seq.tick(kStart + kFrameMs - 1, true) == FrameSequencer::Step::NONE);
    TEST_ASSERT_TRUE(seq.tick(kStart + kFrameMs, true) == FrameSequencer::Step::FRAME);
    TEST_ASSERT_EQUAL_UINT8(1, seq.frame());
    // The panel is still busy while frames 2 to 4 fall due: nothing advances.
    TEST_ASSERT_TRUE(seq.tick(kStart + 4 * kFrameMs, false) == FrameSequencer::Step::NONE);
    TEST_ASSERT_EQUAL_UINT8(1, seq.frame());
    // Then the latest due frame goes out; frames 2 and 3 are skipped.
    TEST_ASSERT_TRUE(seq.tick(kStart + 4 * kFrameMs + 50, true) == FrameSequencer::Step::FRAME);
    TEST_ASSERT_EQUAL_UINT8(4, seq.frame());
    TEST_ASSERT_TRUE(seq.tick(kStart + 5 * kFrameMs - 1, true) == FrameSequencer::Step::NONE);
    TEST_ASSERT_TRUE(seq.tick(kStart + kLength * kFrameMs - 1, true) == FrameSequencer::Step::FRAME);
    TEST_ASSERT_EQUAL_UINT8(kLength - 1, seq.frame());
    // The final frame is due after length frame times.
    TEST_ASSERT_TRUE(seq.tick(kStart + kLength * kFrameMs, true) == FrameSequencer::Step::DONE);
    TEST_ASSERT_FALSE(seq.running());
}

void test_sequencer_shows_the_final_frame_when_the_panel_lags_past_the_end() {
    constexpr uint32_t kFrameMs = 200;
    FrameStore store;
    TEST_ASSERT_TRUE(load(store, frames(4), 4 * kFrameBytes, kW, kH, 4) == FrameStore::Result::OK);
    FrameSequencer seq;
    TEST_ASSERT_TRUE(seq.start(store.frames(), 3, 4, true, kFrameMs));

    TEST_ASSERT_TRUE(seq.tick(0, true) == FrameSequencer::Step::NONE);
    TEST_ASSERT_TRUE(seq.tick(4 * kFrameMs, false) == FrameSequencer::Step::NONE);
    TEST_ASSERT_TRUE(seq.running());
    TEST_ASSERT_TRUE(seq.tick(4 * kFrameMs + 300, true) == FrameSequencer::Step::DONE);
    TEST_ASSERT_FALSE(seq.running());
    TEST_ASSERT_TRUE(seq.tick(5 * kFrameMs, true) == FrameSequencer::Step::NONE);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_frame_bytes_pads_rows_to_whole_bytes);
    RUN_TEST(test_load_copies_frames_and_points_at_each);
    RUN_TEST(test_load_takes_the_limits);
    RUN_TEST(test_load_refuses_out_of_range_and_keeps_frames);
    RUN_TEST(test_load_refuses_a_length_matching_only_a_wrapped_product);
    RUN_TEST(test_clear_and_reload_replace_frames);
    RUN_TEST(test_fits_only_inside_the_area);
    RUN_TEST(test_sequencer_plays_the_stored_frames);
    RUN_TEST(test_sequencer_skips_overdue_frames_and_keeps_its_total_time);
    RUN_TEST(test_sequencer_shows_the_final_frame_when_the_panel_lags_past_the_end);
    return UNITY_END();
}
