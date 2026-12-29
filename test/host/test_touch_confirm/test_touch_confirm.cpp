// Host unit tests for the touch confirmation the PIV and OpenPGP applets share
// (cdc_views/src/TouchConfirm.cpp):
//   - not cached: every operation asks
//   - cached: one touch covers kCacheMs for the same key only, not across a
//     lock and not when it confirmed an uncached request
//   - the command stays open while the prompt waits (the CCID driver sends
//     time extensions meanwhile), refusal on timeout, decline and abort
//   - a late answer never confirms a later request
// A worker thread plays the CCID worker, the test thread the main task with
// a fake button; the clock is faked, the poll interval is real.
// Run with: pio test -e native -f host/test_touch_confirm

#include <unity.h>
#include <atomic>
#include <chrono>
#include <initializer_list>
#include <thread>

#include "../../../components/cdc_views/src/TouchConfirm.cpp"

using namespace cdc::ui;

// Reason and keys as an applet defines them.
static constexpr uint8_t kReasonKey = 0;
static constexpr uint8_t kKeyA = 0x9A;
static constexpr uint8_t kKeyB = 0x9C;

static std::atomic<int64_t> g_now{1000};
static std::atomic<bool> g_abort{false};
static int64_t fakeNow() { return g_now.load(); }
static bool fakeAbort() { return g_abort.load(); }

// Real time the main task waits for a request before the test gives up.
static constexpr int kRequestWaitMs = 2000;

// confirm() on its own thread, as the CCID worker calls it.
struct Worker {
    std::thread thread;
    std::atomic<int> result{-1};  // -1 while waiting, else 0 or 1

    void start(TouchConfirm& touch, bool cached) {
        thread = std::thread([this, &touch, cached] {
            result = touch.confirm(kReasonKey, kKeyA, cached) ? 1 : 0;
        });
    }
    bool finish() {
        thread.join();
        return result == 1;
    }
};

// Main task: the next request to show, waiting for it in real time.
static bool nextRequest(TouchConfirm& touch, TouchConfirm::Request* r) {
    for (int i = 0; i < kRequestWaitMs; i++) {
        if (touch.takeRequest(r)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

void setUp() {
    g_now = 1000;
    g_abort = false;
}
void tearDown() {}

static void test_always_asks_every_time() {
    TouchConfirm touch(fakeNow, fakeAbort);
    uint32_t lastId = 0;
    for (int i = 0; i < 2; i++) {
        Worker w;
        w.start(touch, false);
        TouchConfirm::Request r;
        TEST_ASSERT_TRUE(nextRequest(touch, &r));
        TEST_ASSERT_EQUAL(kReasonKey, r.reason);
        TEST_ASSERT_EQUAL_HEX8(kKeyA, r.keyRef);
        TEST_ASSERT_NOT_EQUAL(lastId, r.id);
        lastId = r.id;
        // Shown once: the main task does not get the same prompt twice.
        TouchConfirm::Request again;
        TEST_ASSERT_FALSE(touch.takeRequest(&again));
        touch.answer(r.id, true);
        TEST_ASSERT_TRUE(w.finish());
    }
}

static void test_cached_touch_covers_its_window() {
    TouchConfirm touch(fakeNow, fakeAbort);
    Worker w;
    w.start(touch, true);
    TouchConfirm::Request r;
    TEST_ASSERT_TRUE(nextRequest(touch, &r));
    touch.answer(r.id, true);
    TEST_ASSERT_TRUE(w.finish());

    // Within the window: no prompt, no wait.
    g_now += TouchConfirm::kCacheMs - 1;
    TEST_ASSERT_TRUE(touch.confirm(kReasonKey, kKeyA, true));
    TEST_ASSERT_FALSE(touch.takeRequest(&r));

    // After the window the next operation asks again.
    g_now += 1;
    Worker w2;
    w2.start(touch, true);
    TEST_ASSERT_TRUE(nextRequest(touch, &r));
    touch.answer(r.id, true);
    TEST_ASSERT_TRUE(w2.finish());
}

static void test_cached_touch_covers_only_its_key() {
    TouchConfirm touch(fakeNow, fakeAbort);
    Worker w;
    w.start(touch, true);
    TouchConfirm::Request r;
    TEST_ASSERT_TRUE(nextRequest(touch, &r));
    touch.answer(r.id, true);
    TEST_ASSERT_TRUE(w.finish());

    // Another key within the window still asks.
    std::atomic<bool> otherConfirmed{false};
    std::thread other([&touch, &otherConfirmed] {
        otherConfirmed = touch.confirm(kReasonKey, kKeyB, true);
    });
    TEST_ASSERT_TRUE(nextRequest(touch, &r));
    TEST_ASSERT_EQUAL_HEX8(kKeyB, r.keyRef);
    touch.answer(r.id, true);
    other.join();
    TEST_ASSERT_TRUE(otherConfirmed.load());

    // The last touch was key B: key A asks again.
    Worker w2;
    w2.start(touch, true);
    TEST_ASSERT_TRUE(nextRequest(touch, &r));
    TEST_ASSERT_EQUAL_HEX8(kKeyA, r.keyRef);
    touch.answer(r.id, false);
    TEST_ASSERT_FALSE(w2.finish());
}

// Neither a touch for an uncached request nor one before a lock covers a
// later cached operation.
static void test_only_a_cached_touch_before_no_lock_counts() {
    TouchConfirm touch(fakeNow, fakeAbort);
    TouchConfirm::Request r;
    for (const bool cached : {false, true}) {
        Worker w;
        w.start(touch, cached);
        TEST_ASSERT_TRUE(nextRequest(touch, &r));
        touch.answer(r.id, true);
        TEST_ASSERT_TRUE(w.finish());
        if (cached) touch.forgetTouch();

        Worker next;
        next.start(touch, true);
        TEST_ASSERT_TRUE(nextRequest(touch, &r));
        touch.answer(r.id, false);
        TEST_ASSERT_FALSE(next.finish());
    }
}

static void test_waits_until_timeout_then_refuses() {
    TouchConfirm touch(fakeNow, fakeAbort);
    Worker w;
    w.start(touch, false);
    TouchConfirm::Request r;
    TEST_ASSERT_TRUE(nextRequest(touch, &r));

    // Unanswered just below the timeout: the command stays open over several polls.
    g_now += TouchConfirm::kTimeoutMs - 1;
    std::this_thread::sleep_for(std::chrono::milliseconds(3 * TouchConfirm::kPollMs));
    TEST_ASSERT_EQUAL_INT(-1, w.result.load());
    TEST_ASSERT_TRUE(touch.isWaiting(r.id));

    g_now += 1;
    TEST_ASSERT_FALSE(w.finish());
    TEST_ASSERT_FALSE(touch.isWaiting(r.id));

    // The late answer of the expired prompt does not confirm the next request.
    Worker w2;
    w2.start(touch, false);
    TouchConfirm::Request r2;
    TEST_ASSERT_TRUE(nextRequest(touch, &r2));
    touch.answer(r.id, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(2 * TouchConfirm::kPollMs));
    TEST_ASSERT_EQUAL_INT(-1, w2.result.load());
    touch.answer(r2.id, false);
    TEST_ASSERT_FALSE(w2.finish());
}

static void test_own_timeout() {
    TouchConfirm touch(fakeNow, fakeAbort);
    TouchConfirm::Request r;
    std::thread worker([&] { TEST_ASSERT_TRUE(touch.confirm(kReasonKey, kKeyA, false, 2 * TouchConfirm::kTimeoutMs)); });
    TEST_ASSERT_TRUE(nextRequest(touch, &r));
    g_now += TouchConfirm::kTimeoutMs + 1;
    std::this_thread::sleep_for(std::chrono::milliseconds(2 * TouchConfirm::kPollMs));
    TEST_ASSERT_TRUE(touch.isWaiting(r.id));
    touch.answer(r.id, true);
    worker.join();
}

static void test_abort_ends_the_wait() {
    TouchConfirm touch(fakeNow, fakeAbort);
    Worker w;
    w.start(touch, false);
    TouchConfirm::Request r;
    TEST_ASSERT_TRUE(nextRequest(touch, &r));
    g_abort = true;
    TEST_ASSERT_FALSE(w.finish());
    TEST_ASSERT_FALSE(touch.isWaiting(r.id));
    // A refused touch is no cached touch.
    g_abort = false;
    Worker w2;
    w2.start(touch, true);
    TEST_ASSERT_TRUE(nextRequest(touch, &r));
    touch.answer(r.id, false);
    TEST_ASSERT_FALSE(w2.finish());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_always_asks_every_time);
    RUN_TEST(test_cached_touch_covers_its_window);
    RUN_TEST(test_cached_touch_covers_only_its_key);
    RUN_TEST(test_only_a_cached_touch_before_no_lock_counts);
    RUN_TEST(test_waits_until_timeout_then_refuses);
    RUN_TEST(test_own_timeout);
    RUN_TEST(test_abort_ends_the_wait);
    return UNITY_END();
}
