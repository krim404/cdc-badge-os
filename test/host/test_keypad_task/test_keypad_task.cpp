/**
 * \file
 * \brief Host unit test for the key event buffer of the keypad driver.
 *
 * Compiles components/cdc_hal/src/TCA9535Keypad.cpp on the host and runs its
 * keypad task against a scripted TCA9535 on a fake I2C bus 0. The test thread
 * plays the UI task: it takes the events from the buffer after the keypad task
 * has run. Covers that a long press is buffered as an event behind the short
 * presses detected before it, that getNextKey() leaves a long press for
 * getNextEvent(), that a deferred short press yields only the long press, and
 * that N, the system cancel key, yields exactly one event per press without any
 * view deferring it, also while key repeat is on.
 */

#include "../../../components/cdc_hal/src/TCA9535Keypad.cpp"

#include <unity.h>

#include <string>
#include <vector>

using cdc::hal::getKeypadInstance;
using cdc::hal::I2cDeviceHandle;
using cdc::hal::II2cBus;
using cdc::hal::IKeypad;
using cdc::hal::Key;
using cdc::hal::KeyEvent;
using cdc::hal::keypadBit;

uint32_t g_nowMs = 0;
TaskFunction_t g_taskFn = nullptr;
void* g_taskArg = nullptr;

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

namespace cdc::core {
SystemLock& SystemLock::instance() {
    static SystemLock lock;
    return lock;
}
}  // namespace cdc::core

static constexpr uint32_t kLongPressMs = 800;
static constexpr uint32_t kScanMs = cdc::hal::POLL_TIMEOUT_MS + cdc::hal::DEBOUNCE_MS;
static constexpr int kLongHoldScans = kLongPressMs / kScanMs + 2;
static constexpr int kShortHoldScans = 2;
static constexpr int kIdleScans = 3;

/** \brief Held keys (active high) per keypad task scan; read by the fake bus. */
static std::vector<uint16_t> s_script;
static size_t s_step = 0;
static uint16_t s_pressed = 0;

/** \brief Thrown by keypadTaskStep() to leave the keypad task loop. */
struct ScriptEnd {};

void keypadTaskStep() {
    if (s_step >= s_script.size()) throw ScriptEnd{};
    s_pressed = s_script[s_step++];
}

/** \brief I2C bus 0 with a TCA9535 whose inputs (active low) follow s_pressed. */
class FakeBus : public II2cBus {
public:
    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState::INITIALIZED; }
    const char* getName() const override { return "FakeBus"; }
    esp_err_t addDevice(uint8_t, I2cDeviceHandle* out) override {
        *out = this;
        return ESP_OK;
    }
    esp_err_t writeReg(I2cDeviceHandle, uint8_t, const uint8_t*, size_t) override { return ESP_OK; }
    esp_err_t readReg(I2cDeviceHandle, uint8_t reg, uint8_t* data, size_t) override {
        const uint16_t inputs = static_cast<uint16_t>(~s_pressed);
        *data = static_cast<uint8_t>(reg == cdc::hal::REG_INPUT_0 ? inputs : inputs >> 8);
        return ESP_OK;
    }
    esp_err_t writeRaw(uint8_t, const uint8_t*, size_t) override { return ESP_OK; }
    esp_err_t readRaw(uint8_t, uint8_t*, size_t) override { return ESP_OK; }
    esp_err_t writeReadRaw(uint8_t, const uint8_t*, size_t, uint8_t*, size_t) override { return ESP_OK; }
    bool probe(uint8_t) override { return true; }
    esp_err_t eepromRead(uint8_t, cdc::hal::EepromAddressing, uint16_t, uint8_t*, size_t) override { return ESP_OK; }
    esp_err_t eepromWrite(uint8_t, cdc::hal::EepromAddressing, uint16_t, const uint8_t*, size_t) override { return ESP_OK; }
};

static FakeBus s_bus;

namespace cdc::hal {
II2cBus* getI2cBus0() { return &s_bus; }
}  // namespace cdc::hal

static IKeypad& keypad() { return *getKeypadInstance(); }

/** \brief Appends `scans` scans that see `key` held alone. */
static void hold(Key key, int scans) {
    s_script.insert(s_script.end(), scans, keypadBit(key));
}

/** \brief Appends idle scans. */
static void release() {
    s_script.insert(s_script.end(), kIdleScans, 0);
}

/** \brief Runs the keypad task over the script, then clears the script. */
static void runKeypadTask() {
    s_step = 0;
    try {
        g_taskFn(g_taskArg);
    } catch (const ScriptEnd&) {
    }
    s_script.clear();
}

/** \brief Takes every buffered event; a long press is written as key and '*'. */
static std::string drainEvents() {
    std::string out;
    for (KeyEvent ev = keypad().getNextEvent(); ev.key != Key::KEY_NONE; ev = keypad().getNextEvent()) {
        if (!out.empty()) out += ' ';
        out += static_cast<char>(ev.key);
        if (ev.longPress) out += '*';
    }
    return out;
}

void setUp(void) {
    if (!g_taskFn) {
        TEST_ASSERT_TRUE(keypad().init());
        TEST_ASSERT_NOT_NULL(g_taskFn);
        keypad().setLongPressEnabled(true, kLongPressMs);
    }
    keypad().setDeferShortPress(IKeypad::DEFER_SRC_VIEW, false);
    keypad().setKeyRepeat(0, 0);
    release();
    runKeypadTask();
    drainEvents();
}

void tearDown(void) {}

void test_events_keep_detection_order() {
    hold(Key::KEY_2, kShortHoldScans);
    release();
    hold(Key::KEY_3, kLongHoldScans);
    release();
    hold(Key::KEY_4, kShortHoldScans);
    release();
    runKeypadTask();
    TEST_ASSERT_EQUAL_STRING("2 3 3* 4", drainEvents().c_str());
}

void test_get_next_key_leaves_long_press_for_get_next_event() {
    hold(Key::KEY_5, kLongHoldScans);
    release();
    runKeypadTask();
    TEST_ASSERT_EQUAL('5', static_cast<char>(keypad().getNextKey()));
    TEST_ASSERT_EQUAL(Key::KEY_NONE, keypad().getNextKey());
    TEST_ASSERT_TRUE(keypad().hasKey());
    const KeyEvent ev = keypad().getNextEvent();
    TEST_ASSERT_EQUAL('5', static_cast<char>(ev.key));
    TEST_ASSERT_TRUE(ev.longPress);
    TEST_ASSERT_FALSE(keypad().hasKey());
}

void test_deferred_long_n_buffers_only_the_long_press() {
    keypad().setDeferShortPress(IKeypad::DEFER_SRC_VIEW, true);
    hold(Key::KEY_NO, kLongHoldScans);
    release();
    hold(Key::KEY_NO, kShortHoldScans);
    release();
    runKeypadTask();
    TEST_ASSERT_EQUAL_STRING("N* N", drainEvents().c_str());
}

void test_n_yields_one_event_per_press_without_deferring_view() {
    hold(Key::KEY_NO, kLongHoldScans);
    release();
    hold(Key::KEY_NO, kShortHoldScans);
    release();
    runKeypadTask();
    TEST_ASSERT_EQUAL_STRING("N* N", drainEvents().c_str());
}

void test_n_long_press_overrides_key_repeat() {
    static constexpr uint16_t kRepeatInitialMs = 300;
    static constexpr uint16_t kRepeatPeriodMs = 120;
    keypad().setKeyRepeat(kRepeatInitialMs, kRepeatPeriodMs);
    hold(Key::KEY_NO, kLongHoldScans);
    release();
    runKeypadTask();
    TEST_ASSERT_EQUAL_STRING("N*", drainEvents().c_str());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_events_keep_detection_order);
    RUN_TEST(test_get_next_key_leaves_long_press_for_get_next_event);
    RUN_TEST(test_deferred_long_n_buffers_only_the_long_press);
    RUN_TEST(test_n_yields_one_event_per_press_without_deferring_view);
    RUN_TEST(test_n_long_press_overrides_key_repeat);
    return UNITY_END();
}
