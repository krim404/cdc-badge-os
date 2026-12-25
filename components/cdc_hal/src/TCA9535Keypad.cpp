/**
 * TCA9535 I/O Expander - 12-Key Keypad HAL Implementation
 * Interrupt-driven with FreeRTOS task and circular buffer
 */

#include "cdc_hal/IKeypad.h"
#include "cdc_hal/II2cBus.h"
#include "cdc_hal/KeypadScanner.h"
#include "cdc_hal/hw_config.h"
#include "cdc_core/SystemLock.h"
#include "cdc_log.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <atomic>

static const char* TAG = "Keypad";

namespace cdc::hal {

/** \brief TCA9535 register-address constants. */
static constexpr uint8_t REG_INPUT_0    = 0x00;
static constexpr uint8_t REG_INPUT_1    = 0x01;
static constexpr uint8_t REG_OUTPUT_0   = 0x02;
static constexpr uint8_t REG_OUTPUT_1   = 0x03;
static constexpr uint8_t REG_POLARITY_0 = 0x04;
static constexpr uint8_t REG_POLARITY_1 = 0x05;
static constexpr uint8_t REG_CONFIG_0   = 0x06;
static constexpr uint8_t REG_CONFIG_1   = 0x07;

/** \brief Keypad task scheduling configuration. */
static constexpr uint32_t TASK_STACK_SIZE = 6144;
static constexpr UBaseType_t TASK_PRIORITY = 5;
static constexpr uint32_t POLL_TIMEOUT_MS = 50;
static constexpr uint32_t DEBOUNCE_MS = 10;

/** \brief Default long-press detection threshold in milliseconds.
 *  Long enough to avoid accidental triggers, short enough to feel responsive. */
static constexpr uint32_t LONG_PRESS_THRESHOLD_MS = 800;

/** \brief Hold time of 1 + 9 that releases the key lock, in milliseconds. */
static constexpr uint32_t KEY_UNLOCK_HOLD_MS = 2000;

/** \brief Ring-buffer configuration for queued key events. */
static constexpr size_t KEY_BUFFER_SIZE = 16;

/**
 * Concrete TCA9535 keypad implementation
 */
class TCA9535Keypad : public IKeypad {
public:
    TCA9535Keypad() = default;

    // IService implementation
    bool init() override;
    bool start() override;
    void stop() override;
    core::ServiceState getState() const override { return state_; }
    const char* getName() const override { return "keypad"; }

    // IKeypad implementation
    void poll() override {}  // Handled by task
    bool isKeyPressed(Key key) const override;
    Key getNextKey() override;
    KeyEvent getNextEvent() override;
    bool hasKey() const override;
    bool anyKeyDown() const override;
    void setCallback(KeyCallback callback) override { callback_ = callback; }
    void setLongPressEnabled(bool enabled, uint32_t thresholdMs) override;
    void setPanicChordCallback(PanicChordCallback callback) override { panicChordCallback_ = callback; }
    void setKeyLockArmed(bool armed) override { keyLockArmed_ = armed; }
    bool isKeyLocked() const override { return scanner_.keyLocked(); }
    bool isKeyUnlockHeld() const override { return scanner_.keyUnlockHeld(); }
    void setDeferShortPress(uint32_t source, bool enabled) override {
        if (enabled) deferSources_ |= source;
        else deferSources_ &= ~source;
    }
    void setKeyRepeat(uint16_t initial_ms, uint16_t period_ms) override {
        keyRepeatInitialMs_ = initial_ms;
        keyRepeatPeriodMs_  = period_ms;
    }
    void prepareForSleep() override;
    void recoverFromSleep() override;
    void clearBuffer() override;
#if FEATURE_AGENT_DEBUG
    bool debugPress(const Key* keys, uint8_t count, uint32_t holdMs) override;
    bool debugInjectActive() const override;
    void debugAllowInject(bool allowed) override { injectAllowed_ = allowed; }
#endif

private:
    /** \brief Forwards scanner events to the key buffer and the callbacks. */
    struct ScanSink {
        TCA9535Keypad& kp;
        void press(Key key) { kp.bufferAdd({key, false}); }
        void edge(Key key, bool down) { if (kp.callback_) kp.callback_(key, down); }
        void longPress(Key key) { kp.bufferAdd({key, true}); }
        void panicChord() { if (kp.panicChordCallback_) kp.panicChordCallback_(); }
    };

    bool readPressed(uint16_t& pressed) const;
    void bufferAdd(KeyEvent event);
    KeyEvent bufferGet(bool shortOnly);
    static void taskFunc(void* arg);
    static void IRAM_ATTR isrHandler(void* arg);

    core::ServiceState state_ = core::ServiceState::UNINITIALIZED;

    // I2C device
    II2cBus* bus_ = nullptr;
    I2cDeviceHandle device_ = nullptr;

    // Key event buffer (circular) - protected by bufferMux_
    KeyEvent keyBuffer_[KEY_BUFFER_SIZE] = {};
    uint8_t bufferHead_ = 0;
    uint8_t bufferTail_ = 0;
    mutable portMUX_TYPE bufferMux_ = portMUX_INITIALIZER_UNLOCKED;

    // Task handles
    SemaphoreHandle_t semaphore_ = nullptr;
    TaskHandle_t taskHandle_ = nullptr;

    // Key state, owned by the keypad task
    KeypadScanner scanner_;
    // Set between prepareForSleep() and recoverFromSleep(): the ISR and the
    // keypad task leave the expander alone
    std::atomic<bool> inSleepMode_{false};
    // The keypad task clears the buffer and ignores held keys until release
    std::atomic<bool> resyncRequested_{false};

    // Callbacks
    KeyCallback callback_ = nullptr;
    PanicChordCallback panicChordCallback_ = nullptr;
    uint32_t deferSources_ = 0;
    bool longPressEnabled_ = false;
    std::atomic<bool> keyLockArmed_{false};
    uint32_t longPressThresholdMs_ = LONG_PRESS_THRESHOLD_MS;

    // Key-repeat (re-emit held key; mutually exclusive with long-press)
    uint16_t keyRepeatInitialMs_ = 0;
    uint16_t keyRepeatPeriodMs_  = 0;

#if FEATURE_AGENT_DEBUG
    // Injected key press: active-high bits of the held keys and the tick time
    // (ms) at which the keypad task releases them
    std::atomic<uint16_t> injectedBits_{0};
    std::atomic<uint32_t> injectReleaseMs_{0};
    std::atomic<bool> injectAllowed_{true};
#endif
};

/**
 * \brief Initializes keypad hardware, ISR, and worker task.
 * \return `true` on successful initialization.
 */
bool TCA9535Keypad::init() {
    if (state_ != core::ServiceState::UNINITIALIZED) {
        return state_ == core::ServiceState::INITIALIZED ||
               state_ == core::ServiceState::STARTED;
    }

    // Get I2C bus
    bus_ = getI2cBus0();
    if (!bus_ || bus_->getState() != core::ServiceState::INITIALIZED) {
        LOG_E(TAG, "I2C bus not initialized");
        state_ = core::ServiceState::ERROR;
        return false;
    }

    // Add TCA9535 device
    if (bus_->addDevice(EXPANDER_ADDR, &device_) != ESP_OK) {
        LOG_E(TAG, "Failed to add TCA9535 device");
        state_ = core::ServiceState::ERROR;
        return false;
    }

    // Configure TCA9535
    uint8_t allHigh = 0xFF;
    uint8_t noInvert = 0x00;
    uint8_t allInputs = 0xFF;

    // Set output registers high (for proper pull-up reading)
    if (bus_->writeReg(device_, REG_OUTPUT_0, &allHigh, 1) != ESP_OK ||
        bus_->writeReg(device_, REG_OUTPUT_1, &allHigh, 1) != ESP_OK ||
        bus_->writeReg(device_, REG_POLARITY_0, &noInvert, 1) != ESP_OK ||
        bus_->writeReg(device_, REG_POLARITY_1, &noInvert, 1) != ESP_OK ||
        bus_->writeReg(device_, REG_CONFIG_0, &allInputs, 1) != ESP_OK ||
        bus_->writeReg(device_, REG_CONFIG_1, &allInputs, 1) != ESP_OK) {
        LOG_E(TAG, "Failed to configure TCA9535");
        state_ = core::ServiceState::ERROR;
        return false;
    }

    // Read initial state to clear any pending interrupt; keys held at boot
    // produce no events until they are released
    uint16_t pressed = 0;
    if (readPressed(pressed)) {
        LOG_I(TAG, "Initial keys down: 0x%03X", pressed);
    } else {
        LOG_W(TAG, "Initial keypad read failed");
    }
    resyncRequested_ = true;

    // Create semaphore
    semaphore_ = xSemaphoreCreateBinary();
    if (!semaphore_) {
        LOG_E(TAG, "Failed to create semaphore");
        state_ = core::ServiceState::ERROR;
        return false;
    }

    // Configure interrupt pin
    gpio_config_t io_conf = {};
    io_conf.pin_bit_mask = (1ULL << EXP_IRQ_PIN);
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.intr_type = GPIO_INTR_NEGEDGE;
    esp_err_t err = gpio_config(&io_conf);

    // Install ISR service (may already be installed by another driver)
    if (err == ESP_OK) {
        err = gpio_install_isr_service(0);
        if (err == ESP_ERR_INVALID_STATE) err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = gpio_isr_handler_add(EXP_IRQ_PIN, isrHandler, this);
    }
    if (err != ESP_OK) {
        LOG_E(TAG, "Keypad IRQ setup failed: %s", esp_err_to_name(err));
        vSemaphoreDelete(semaphore_);
        semaphore_ = nullptr;
        state_ = core::ServiceState::ERROR;
        return false;
    }

    // Stack in internal RAM. The task scans the expander and buffers key
    // events, which the UI task dispatches.
    BaseType_t ret = xTaskCreateWithCaps(taskFunc, "keypad", TASK_STACK_SIZE,
                                  this, TASK_PRIORITY, &taskHandle_,
                                  MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (ret != pdPASS) {
        LOG_E(TAG, "Failed to create task");
        err = gpio_isr_handler_remove(EXP_IRQ_PIN);
        if (err != ESP_OK) {
            LOG_E(TAG, "Keypad IRQ removal failed: %s", esp_err_to_name(err));
        }
        vSemaphoreDelete(semaphore_);
        semaphore_ = nullptr;
        state_ = core::ServiceState::ERROR;
        return false;
    }

    state_ = core::ServiceState::INITIALIZED;
    LOG_I(TAG, "TCA9535 keypad initialized (IRQ=GPIO%d)", EXP_IRQ_PIN);
    return true;
}

/**
 * \brief Starts keypad service state.
 * \return `true` if service is started after the call.
 */
bool TCA9535Keypad::start() {
    if (state_ == core::ServiceState::INITIALIZED ||
        state_ == core::ServiceState::STOPPED) {
        state_ = core::ServiceState::STARTED;
        return true;
    }
    return state_ == core::ServiceState::STARTED;
}

/**
 * \brief Stops keypad service state.
 */
void TCA9535Keypad::stop() {
    if (state_ == core::ServiceState::STARTED) {
        state_ = core::ServiceState::STOPPED;
    }
}

/**
 * \brief Reads the held keys from the TCA9535 (inputs are active low).
 * \param pressed Receives the held keys, active high, KEYPAD_KEY_MASK bits only.
 * \return `false` if the I2C read failed; pressed is then unchanged.
 */
bool TCA9535Keypad::readPressed(uint16_t& pressed) const {
    if (!device_) return false;

    uint8_t lo = 0xFF, hi = 0xFF;
    if (bus_->readReg(device_, REG_INPUT_0, &lo, 1) != ESP_OK) return false;
    if (bus_->readReg(device_, REG_INPUT_1, &hi, 1) != ESP_OK) return false;

    uint16_t held = static_cast<uint16_t>(~((hi << 8) | lo)) & KEYPAD_KEY_MASK;
#if FEATURE_AGENT_DEBUG
    // Injected keys overlay the physical state
    held |= injectedBits_.load();
#endif
    pressed = held;
    return true;
}

#if FEATURE_AGENT_DEBUG
/**
 * \brief Holds the given keys as if physically pressed for holdMs.
 * \param keys Keys to press together.
 * \param count Number of entries in keys.
 * \param holdMs Hold time in milliseconds.
 * \return false if injection is refused, a previous injection is still active or a key is invalid.
 */
bool TCA9535Keypad::debugPress(const Key* keys, uint8_t count, uint32_t holdMs) {
    if (!keys || count == 0 || !semaphore_ || !injectAllowed_ || debugInjectActive()) return false;

    uint16_t bits = 0;
    for (uint8_t i = 0; i < count; i++) {
        const uint16_t bit = keypadBit(keys[i]);
        if (bit == 0) return false;
        bits |= bit;
    }

    injectReleaseMs_ = xTaskGetTickCount() * portTICK_PERIOD_MS + holdMs;
    injectedBits_ = bits;
    xSemaphoreGive(semaphore_);
    return true;
}

/**
 * \brief Returns whether an injected press is held or its release is not yet
 *        processed by the keypad task.
 * \return `true` while a new injection must wait.
 */
bool TCA9535Keypad::debugInjectActive() const {
    return injectedBits_ != 0 || scanner_.anyHeld();
}
#endif

/**
 * \brief Checks whether specified key is currently pressed.
 * \param key Key to test.
 * \return `true` when key is active.
 */
bool TCA9535Keypad::isKeyPressed(Key key) const {
    const uint16_t bit = keypadBit(key);
    uint16_t pressed = 0;
    return bit != 0 && readPressed(pressed) && pressed == bit;
}

/**
 * \brief Retrieves the next buffered short press.
 * \return Next key, or `KEY_NONE` if the buffer is empty or holds a long press next.
 */
Key TCA9535Keypad::getNextKey() {
    return bufferGet(true).key;
}

/**
 * \brief Retrieves the next buffered short or long press.
 * \return Next event; its key is `KEY_NONE` if the buffer is empty.
 */
KeyEvent TCA9535Keypad::getNextEvent() {
    return bufferGet(false);
}

/**
 * \brief Returns whether key buffer currently contains entries.
 * \return `true` when a key is available.
 */
bool TCA9535Keypad::hasKey() const {
    portENTER_CRITICAL(&bufferMux_);
    bool hasKey = bufferHead_ != bufferTail_;
    portEXIT_CRITICAL(&bufferMux_);
    return hasKey;
}

/**
 * \brief Returns whether any keypad key is physically held down or, while
 *        awake, its release is not yet processed by the keypad task.
 * \return `true` when any key is pressed.
 */
bool TCA9535Keypad::anyKeyDown() const {
    if (!inSleepMode_ && scanner_.anyHeld()) return true;
    uint16_t pressed = 0;
    return readPressed(pressed) && pressed != 0;
}

/**
 * \brief Enables/disables long-press detection and sets threshold.
 * \param enabled Long-press enable state.
 * \param thresholdMs Threshold in milliseconds.
 */
void TCA9535Keypad::setLongPressEnabled(bool enabled, uint32_t thresholdMs) {
    longPressEnabled_ = enabled;
    longPressThresholdMs_ = thresholdMs;
}

/**
 * \brief Adds an event to the circular buffer if space is available.
 * \param event Event to enqueue.
 */
void TCA9535Keypad::bufferAdd(KeyEvent event) {
    if (event.key == Key::KEY_NONE) return;

    portENTER_CRITICAL(&bufferMux_);
    uint8_t nextHead = (bufferHead_ + 1) % KEY_BUFFER_SIZE;
    if (nextHead != bufferTail_) {
        keyBuffer_[bufferHead_] = event;
        bufferHead_ = nextHead;
    }
    portEXIT_CRITICAL(&bufferMux_);
}

/**
 * \brief Pops the oldest event from the circular buffer.
 * \param shortOnly Leave a long press in the buffer and return no event.
 * \return Dequeued event; its key is `KEY_NONE` if nothing was dequeued.
 */
KeyEvent TCA9535Keypad::bufferGet(bool shortOnly) {
    KeyEvent event;
    portENTER_CRITICAL(&bufferMux_);
    if (bufferHead_ != bufferTail_ && !(shortOnly && keyBuffer_[bufferTail_].longPress)) {
        event = keyBuffer_[bufferTail_];
        bufferTail_ = (bufferTail_ + 1) % KEY_BUFFER_SIZE;
    }
    portEXIT_CRITICAL(&bufferMux_);
    return event;
}

/**
 * \brief GPIO ISR forwarding key interrupt to worker task.
 * \param arg Keypad instance pointer.
 */
void IRAM_ATTR TCA9535Keypad::isrHandler(void* arg) {
    auto* self = static_cast<TCA9535Keypad*>(arg);
    if (self->inSleepMode_) return;

    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    xSemaphoreGiveFromISR(self->semaphore_, &xHigherPriorityTaskWoken);
    portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
}

/**
 * \brief Worker task: debounces, reads the expander and feeds the key scanner.
 * \param arg Keypad instance pointer.
 */
void TCA9535Keypad::taskFunc(void* arg) {
    auto* self = static_cast<TCA9535Keypad*>(arg);
    ScanSink sink{*self};
    LOG_I(TAG, "Keypad task started");

    while (true) {
        // Wait for IRQ or timeout (poll fallback)
        xSemaphoreTake(self->semaphore_, pdMS_TO_TICKS(POLL_TIMEOUT_MS));

#if FEATURE_AGENT_DEBUG
        // Release injected keys once their hold time has elapsed
        if (self->injectedBits_ != 0 &&
            static_cast<int32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS -
                                 self->injectReleaseMs_) >= 0) {
            self->injectedBits_ = 0;
        }
#endif

        // Small debounce delay
        vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));

        // Drop input events while the system is heading into lockdown:
        // the lockdown window leaves enough time for the e-paper to render
        // the final screen and the user must not be able to mutate any
        // residual state in that window.
        if (cdc::core::SystemLock::instance().isLocked()) {
            continue;
        }

        // The sleep controller samples the expander IRQ line after wakeup;
        // reading the inputs would release it.
        if (self->inSleepMode_) {
            continue;
        }

        if (self->resyncRequested_.exchange(false)) {
            self->clearBuffer();
            self->scanner_.ignoreHeldKeys(sink);
        }

        uint16_t pressed = 0;
        if (!self->readPressed(pressed)) {
            continue;
        }

        const KeypadScanner::Config cfg{
            self->deferSources_ != 0,
            self->longPressEnabled_,
            self->longPressThresholdMs_,
            self->keyRepeatInitialMs_,
            self->keyRepeatPeriodMs_,
            self->keyLockArmed_,
            KEY_UNLOCK_HOLD_MS,
        };
        self->scanner_.sample(pressed, xTaskGetTickCount() * portTICK_PERIOD_MS, cfg, sink);
    }
}

/**
 * \brief Prepares keypad interrupt handling for system sleep entry.
 */
void TCA9535Keypad::prepareForSleep() {
    LOG_D(TAG, "Preparing keypad for sleep...");

    // 1. The ISR and the keypad task leave the expander alone
    inSleepMode_ = true;

    // 2. Disable GPIO interrupt at hardware level
    gpio_intr_disable(EXP_IRQ_PIN);
}

/**
 * \brief Restores keypad operation after wakeup. The keypad task then clears
 *        the key buffer and ignores the keys held at wakeup until they are
 *        released, so the wakeup press is never delivered.
 */
void TCA9535Keypad::recoverFromSleep() {
    LOG_D(TAG, "Recovering keypad after sleep...");

    gpio_intr_disable(EXP_IRQ_PIN);

    resyncRequested_ = true;
    inSleepMode_ = false;

    // Restore the edge-triggered interrupt type (wakeup used level-triggered)
    gpio_set_intr_type(EXP_IRQ_PIN, GPIO_INTR_NEGEDGE);
    gpio_intr_enable(EXP_IRQ_PIN);

    // Scan at once: the read releases an IRQ line still held low
    xSemaphoreGive(semaphore_);
}

/**
 * \brief Clears pending key buffer.
 */
void TCA9535Keypad::clearBuffer() {
    portENTER_CRITICAL(&bufferMux_);
    bufferHead_ = 0;
    bufferTail_ = 0;
    portEXIT_CRITICAL(&bufferMux_);
}

/** \brief Singleton keypad instance. */
static TCA9535Keypad g_keypad;

/**
 * \brief Returns the singleton keypad service instance.
 * \return Pointer to the global `IKeypad` implementation.
 */
IKeypad* getKeypadInstance() {
    return &g_keypad;
}

} // namespace cdc::hal
