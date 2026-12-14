/**
 * \file
 * \brief Host unit test for the BLE listener tables (cdc_hal/BleListeners.h).
 *
 * Direct unit test of the real header-only BleListeners. Covers tokens, a full
 * table, replace, short-circuit dispatch, callbacks that change the table
 * during a dispatch, and tasks that add and remove listeners while another
 * dispatches events (run it under ThreadSanitizer as well).
 */

#include "cdc_hal/BleListeners.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include <unity.h>

using cdc::hal::BleListeners;
using cdc::hal::IBluetoothController;

using ConnCb = std::function<void(uint16_t)>;
using KeepCb = std::function<bool(uint16_t)>;

static constexpr size_t kSlots = 4;
static constexpr uint16_t kConn = 7;
static constexpr int kRounds = 20000;

static std::mutex g_lock;
static std::atomic<int> g_calls{0};

static void countCall(uint16_t conn) {
    if (conn == kConn) g_calls++;
}

void setUp(void) { g_calls = 0; }
void tearDown(void) {}

static void test_add_dispatch_remove(void) {
    BleListeners<ConnCb, kSlots> table(g_lock);
    TEST_ASSERT_FALSE(table.notify(kConn));

    auto a = table.add(countCall);
    auto b = table.add(countCall);
    TEST_ASSERT_NOT_EQUAL(a, b);
    TEST_ASSERT_TRUE(table.notify(kConn));
    TEST_ASSERT_EQUAL_INT(2, g_calls.load());

    table.remove(a);
    table.remove(IBluetoothController::INVALID_LISTENER);
    TEST_ASSERT_TRUE(table.notify(kConn));
    TEST_ASSERT_EQUAL_INT(3, g_calls.load());

    table.remove(b);
    TEST_ASSERT_FALSE(table.notify(kConn));
}

static void test_empty_callback_and_full_table_are_refused(void) {
    BleListeners<ConnCb, kSlots> table(g_lock);
    TEST_ASSERT_EQUAL_UINT16(IBluetoothController::INVALID_LISTENER, table.add(ConnCb{}));
    for (size_t i = 0; i < kSlots; i++) {
        TEST_ASSERT_EQUAL_UINT16(i, table.add(countCall));
    }
    TEST_ASSERT_EQUAL_UINT16(IBluetoothController::INVALID_LISTENER, table.add(countCall));
}

static void test_replace_keeps_one_listener(void) {
    BleListeners<ConnCb, kSlots> table(g_lock);
    table.add(countCall);
    table.add(countCall);
    table.replace(countCall);
    table.notify(kConn);
    TEST_ASSERT_EQUAL_INT(1, g_calls.load());

    table.replace(ConnCb{});
    TEST_ASSERT_FALSE(table.notify(kConn));
}

static void test_any_true_stops_at_first_keeper(void) {
    BleListeners<KeepCb, kSlots> table(g_lock);
    TEST_ASSERT_FALSE(table.anyTrue(kConn));

    int asked = 0;
    table.add([&](uint16_t) { asked++; return false; });
    table.add([&](uint16_t) { asked++; return true; });
    table.add([&](uint16_t) { asked++; return true; });
    TEST_ASSERT_TRUE(table.anyTrue(kConn));
    TEST_ASSERT_EQUAL_INT(2, asked);
}

static void test_callback_may_change_the_table(void) {
    BleListeners<ConnCb, kSlots> table(g_lock);
    IBluetoothController::ListenerToken self = IBluetoothController::INVALID_LISTENER;
    self = table.add([&](uint16_t conn) {
        table.remove(self);
        table.add(countCall);
        countCall(conn);
    });
    table.notify(kConn);
    TEST_ASSERT_EQUAL_INT(1, g_calls.load());

    g_calls = 0;
    table.notify(kConn);
    TEST_ASSERT_EQUAL_INT(1, g_calls.load());
}

static void test_add_and_remove_race_dispatch(void) {
    BleListeners<ConnCb, kSlots> table(g_lock);
    std::atomic<bool> stop{false};

    std::thread dispatcher([&] {
        while (!stop.load()) table.notify(kConn);
    });
    auto churn = [&] {
        for (int i = 0; i < kRounds; i++) {
            auto token = table.add(countCall);
            table.remove(token);
        }
    };
    std::thread a(churn);
    std::thread b(churn);
    a.join();
    b.join();
    stop = true;
    dispatcher.join();

    TEST_ASSERT_FALSE(table.notify(kConn));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_add_dispatch_remove);
    RUN_TEST(test_empty_callback_and_full_table_are_refused);
    RUN_TEST(test_replace_keeps_one_listener);
    RUN_TEST(test_any_true_stops_at_first_keeper);
    RUN_TEST(test_callback_may_change_the_table);
    RUN_TEST(test_add_and_remove_race_dispatch);
    return UNITY_END();
}
