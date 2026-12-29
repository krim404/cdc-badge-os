/**
 * ESP32-S3 Sleep Controller Implementation
 *
 * Manages light sleep and deep sleep modes.
 *
 * Light Sleep: CPU paused, fast wake, preserves state
 * Deep Sleep: Full power down, causes reset, state in RTC memory only
 */

#include "cdc_hal/ISleepController.h"
#include "cdc_hal/WakeCause.h"
#include "cdc_hal/IWifiController.h"
#include "cdc_hal/IKeypad.h"
#include "cdc_hal/IPowerManager.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_hal/hw_config.h"
#include "cdc_core/Raii.h"
#include "cdc_core/SleepBackstop.h"
#include "cdc_core/SleepTrace.h"
#include "cdc_log.h"
#include "esp_sleep.h"
#include "esp_private/esp_sleep_internal.h"
#include "soc/rtc.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "driver/gpio.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <sys/time.h>

static const char* TAG = "SLEEP";

namespace cdc::hal {

/** \brief Default light-sleep timer interval in seconds. */
static constexpr uint32_t DEFAULT_LIGHT_SLEEP_INTERVAL_S = 60;

/** \brief Microseconds per second for the sleep timer. */
static constexpr uint64_t US_PER_SECOND = 1000000ULL;

/** \brief Timer delay in seconds for a wakeup time that is already past. */
static constexpr uint64_t PAST_WAKEUP_DELAY_S = 1;

/** \brief Longest wait for the keypad IRQ line to rise before deep sleep, in ms. */
static constexpr uint32_t DEEP_SLEEP_IRQ_RELEASE_MS = 3000;

/** \brief Poll period of that wait, in ms. */
static constexpr uint32_t DEEP_SLEEP_IRQ_POLL_MS = 10;

/** \brief Active-low interrupt lines that wake the chip from light sleep. */
static constexpr gpio_num_t LIGHT_SLEEP_WAKE_PINS[] = {EXP_IRQ_PIN, CHG_IRQ_PIN};

/** \brief NVS namespace/key for persisted sleep interval. */
static constexpr const char* NVS_NAMESPACE = "sleep";
static constexpr const char* NVS_KEY_INTERVAL = "interval";

/** \brief Maximum number of registered callbacks per callback list. */
static constexpr size_t MAX_CALLBACKS = 8;

/** \brief RTC-retained flag indicating previous deep-sleep state. */
RTC_DATA_ATTR static bool g_was_in_deep_sleep = false;

// Diagnostic counters in RTC memory. The bootloader reloads RTC_DATA_ATTR
// variables on every boot except a deep-sleep wakeup, so they count the
// deep-sleep cycles since the last reset of any kind (power-on, EN, software,
// watchdog, panic).
RTC_DATA_ATTR static uint32_t g_diag_boot_count = 0;
RTC_DATA_ATTR static uint32_t g_diag_deep_sleep_count = 0;

class Esp32SleepController : public ISleepController {
public:
    Esp32SleepController() = default;

    // IService implementation
    bool init() override;
    bool start() override { state_ = core::ServiceState::STARTED; return true; }
    void stop() override { state_ = core::ServiceState::STOPPED; }
    core::ServiceState getState() const override { return state_; }
    const char* getName() const override { return "sleep"; }

    // ISleepController implementation
    void enterLightSleep() override;
    [[noreturn]] void enterDeepSleep(bool alarmWakeup) override;
    WakeupSource getWakeupSource() const override;
    bool wasKeypadWakeup() const override { return lastKeypadWake_; }
    bool wasInDeepSleep() const override { return g_was_in_deep_sleep; }
    void clearDeepSleepFlag() override { g_was_in_deep_sleep = false; }
    bool setLightSleepInterval(uint32_t seconds) override;
    uint32_t getLightSleepInterval() const override { return lightSleepIntervalS_; }
    void setWakeupTime(time_t unixTime) override { wakeupTime_ = unixTime; }
    void setPeriodicWakeup(uint32_t seconds) override { periodicWakeupS_ = seconds; }
    void setExtraWakePins(const ExtraWakePin (&pins)[EXTRA_WAKE_PINS]) override;
    bool extraPinWoke(int gpio) const override;
    void prepareGpioForSleep() override;
    void stabilizeGpioAfterWakeup() override;

    // Callback registration
    bool registerPreSleepCallback(const SleepCallbackEntry& entry) override;
    bool registerWakeupCallback(const SleepCallbackEntry& entry) override;
    void unregisterCallbacks(const char* moduleName) override;
#if FEATURE_AGENT_DEBUG
    bool debugRcFastKeptByInit() const override { return rcFastKeptByInit_; }
#endif

private:
    void invokeCallbacks(SleepCallbackEntry* callbacks, size_t count);
    static void sleepSecureElement();
    bool registerCallback(SleepCallbackEntry* callbacks, size_t* count,
                          const SleepCallbackEntry& entry, const char* logLabel);
    void loadFromNvs();
    bool keepRcFastInSleep();
    static bool isValidInterval(uint32_t seconds);

    uint64_t armTimerWakeup();
    void armGpioWakeup();
    uint64_t secondsToWakeupTime() const;

    core::ServiceState state_ = core::ServiceState::UNINITIALIZED;
    bool lastKeypadWake_ = false;
#if FEATURE_AGENT_DEBUG
    uint32_t lightSleepCount_ = 0;
    bool rcFastKeptByInit_ = false;
#endif
    uint32_t lightSleepIntervalS_ = DEFAULT_LIGHT_SLEEP_INTERVAL_S;
    time_t wakeupTime_ = 0;
    uint32_t periodicWakeupS_ = 0;

    struct ExtraWake {
        ExtraWakePin pin;
        bool armed = false;
        bool woke = false;
    };
    ExtraWake extraWake_[EXTRA_WAKE_PINS] = {};

    // Callback storage
    SleepCallbackEntry preSleepCallbacks_[MAX_CALLBACKS] = {};
    SleepCallbackEntry wakeupCallbacks_[MAX_CALLBACKS] = {};
    size_t preSleepCount_ = 0;
    size_t wakeupCount_ = 0;
};

/**
 * \brief Initializes sleep controller configuration and wake-state tracking.
 * \return `true` on successful initialization.
 */
bool Esp32SleepController::init() {
    if (state_ != core::ServiceState::UNINITIALIZED) {
        return state_ == core::ServiceState::INITIALIZED ||
               state_ == core::ServiceState::STARTED;
    }

    LOG_I(TAG, "Initializing sleep controller");

    // Load saved interval from NVS
    loadFromNvs();

#if FEATURE_AGENT_DEBUG
    rcFastKeptByInit_ = keepRcFastInSleep();
#else
    keepRcFastInSleep();
#endif
    core::sleepBackstopBoot();

    // Check if we woke from deep sleep
    esp_sleep_wakeup_cause_t cause = cdc::hal::wakeCause();

    // Single-line boot diagnostic (no per-loop logging). reset/wake are the
    // ESP-IDF enum values; boot/deep counters persist only across deep-sleep
    // wakeups (see g_diag_boot_count).
    ++g_diag_boot_count;
    LOG_W(TAG, "DeepSleep-Diag: boot#%lu reset=%d wake=%d deepEntries=%lu wasDeep=%d",
          (unsigned long)g_diag_boot_count, (int)esp_reset_reason(), (int)cause,
          (unsigned long)g_diag_deep_sleep_count, (int)g_was_in_deep_sleep);

    if (cause == ESP_SLEEP_WAKEUP_EXT0 || cause == ESP_SLEEP_WAKEUP_EXT1 ||
        cause == ESP_SLEEP_WAKEUP_TIMER) {
        // g_was_in_deep_sleep is already set in RTC memory
    } else if (g_was_in_deep_sleep) {
        // Reset occurred but not from deep sleep wakeup
        g_was_in_deep_sleep = false;
    }

    LOG_I(TAG, "Light sleep interval: %lu seconds", (unsigned long)lightSleepIntervalS_);

    state_ = core::ServiceState::INITIALIZED;
    return true;
}

/**
 * \brief Enters light sleep with configured wake sources.
 */
void Esp32SleepController::enterLightSleep() {
    // Pre-sleep callbacks may replace the timer and the backstop for this one
    // sleep. Arming the backstop on every entry restarts it once per wake
    // iteration; the caller disarms it when it stops sleeping.
    const uint64_t timerS = armTimerWakeup();
    CDC_SLEEP_STAGE(TimerArmed, lightSleepIntervalS_);
    core::sleepBackstopArmForTimer(timerS);

    // Invoke pre-sleep callbacks (modules can prepare for sleep)
    invokeCallbacks(preSleepCallbacks_, preSleepCount_);
    CDC_SLEEP_STAGE(PreCallbacks, 0);

    sleepSecureElement();

    // Prepare GPIO before sleep
    prepareGpioForSleep();
    CDC_SLEEP_STAGE(GpioPrepared, 0);

    // The drivers restore their edge interrupt type after every wakeup, which
    // replaces the level type the GPIO wakeup needs, so the wakeup is armed on
    // every entry, after prepareGpioForSleep() disabled the edge interrupts.
    armGpioWakeup();
    CDC_SLEEP_STAGE(GpioArmed, 0);

    LOG_D(TAG, "Entering light sleep...");

    // Enter light sleep
    CDC_SLEEP_STAGE(SleepStart, ++lightSleepCount_);
    const esp_err_t sleepErr = esp_light_sleep_start();
    CDC_SLEEP_STAGE(SleepReturn, static_cast<uint32_t>(sleepErr & 0xFFFF) |
                                     (static_cast<uint32_t>(cdc::hal::wakeCause()) << 16));
    if (sleepErr != ESP_OK) {
        LOG_W(TAG, "Light sleep not entered: %s", esp_err_to_name(sleepErr));
    }
    for (ExtraWake& extra : extraWake_) {
        if (!extra.armed) continue;
        const auto gpio = static_cast<gpio_num_t>(extra.pin.gpio);
        extra.woke = (gpio_get_level(gpio) != 0) == extra.pin.high;
        gpio_wakeup_disable(gpio);
        extra.armed = false;
    }

    // The TCA9535 holds its IRQ line low after a key event until the inputs are
    // read, so the line is sampled before recovery reads the expander. A key
    // event is also recognised on a timer wakeup, through the IRQ level or a
    // held key, so a missed GPIO wakeup cannot leave the badge asleep.
    auto* keypad = getKeypadInstance();
    lastKeypadWake_ = gpio_get_level(EXP_IRQ_PIN) == 0 ||
                      (keypad && keypad->anyKeyDown());
    CDC_SLEEP_STAGE(KeypadSampled, (lastKeypadWake_ ? 1u : 0u) |
                                       (gpio_get_level(EXP_IRQ_PIN) ? 2u : 0u) |
                                       (gpio_get_level(CHG_IRQ_PIN) ? 4u : 0u));

    // Resets the task watchdog for the calling task if it is subscribed to
    // it. The task that enters light sleep is not subscribed, so this does
    // nothing; the IDF stops the watchdog during light sleep.
    if (esp_task_wdt_status(nullptr) == ESP_OK) {
        esp_task_wdt_reset();
    }

    // Log wakeup cause
    esp_sleep_wakeup_cause_t cause = cdc::hal::wakeCause();
    if (cause == ESP_SLEEP_WAKEUP_GPIO) {
        LOG_D(TAG, "GPIO wakeup");
    } else if (cause == ESP_SLEEP_WAKEUP_TIMER) {
        LOG_D(TAG, "Timer wakeup");
    }

    // Stabilize GPIO after wakeup
    stabilizeGpioAfterWakeup();
    CDC_SLEEP_STAGE(GpioRecovered, getPowerManagerInstance() &&
                                       getPowerManagerInstance()->isUsbConnected() ? 1u : 0u);

    // Invoke wakeup callbacks (modules can resume operations)
    invokeCallbacks(wakeupCallbacks_, wakeupCount_);
    CDC_SLEEP_STAGE(WakeCallbacks, 0);
}

/**
 * \brief Puts the secure element to sleep; its next operation wakes it.
 */
void Esp32SleepController::sleepSecureElement() {
    auto* se = getSecureElementInstance();
    if (se) {
        se->sleep();
    }
}

/**
 * \brief Keeps RC_FAST powered in light and deep sleep while it drives the
 *        RTC slow clock.
 *
 * Powered down, it stops the RTC slow clock in sleep, and with it the timer
 * wakeup and the RTC watchdog. ESP-IDF requests RC_FAST in sleep only when
 * its startup switches the slow clock source to RC_FAST_D256; after a reset
 * that keeps the RTC domain (software, watchdog, panic, deep-sleep wakeup)
 * the source is already RC_FAST_D256 and the request is missing.
 *
 * \return true if the request was missing and has been made here.
 */
bool Esp32SleepController::keepRcFastInSleep() {
    if (rtc_clk_slow_src_get() != SOC_RTC_SLOW_CLK_SRC_RC_FAST_D256) return false;
    if (esp_sleep_sub_mode_dump_config(nullptr)[ESP_SLEEP_RTC_USE_RC_FAST_MODE] != 0) return false;
    const esp_err_t err = esp_sleep_sub_mode_config(ESP_SLEEP_RTC_USE_RC_FAST_MODE, true);
    if (err != ESP_OK) {
        LOG_E(TAG, "RC_FAST in sleep not requested: %s", esp_err_to_name(err));
        return false;
    }
    LOG_I(TAG, "RC_FAST kept on in sleep for the RTC slow clock");
    return true;
}

/**
 * \brief Seconds from now to the wakeup time.
 * \return 0 without a wakeup time, at least PAST_WAKEUP_DELAY_S otherwise.
 */
uint64_t Esp32SleepController::secondsToWakeupTime() const {
    if (wakeupTime_ == 0) return 0;
    const time_t now = time(nullptr);
    return wakeupTime_ > now ? static_cast<uint64_t>(wakeupTime_ - now) : PAST_WAKEUP_DELAY_S;
}

/**
 * \brief Arms the light-sleep timer wakeup with the configured interval,
 *        minute-aligned by lightSleepTimerUs(), or with the wakeup time or
 *        the periodic wakeup if one comes first; without any it disarms it.
 * \return Seconds of the armed timer, rounded up, 0 if none is armed.
 */
uint64_t Esp32SleepController::armTimerWakeup() {
    struct timeval now = {};
    gettimeofday(&now, nullptr);
    const int64_t nowUs = static_cast<int64_t>(now.tv_sec) * static_cast<int64_t>(US_PER_SECOND) + now.tv_usec;
    uint64_t timerUs = lightSleepTimerUs(lightSleepIntervalS_, nowUs);
    for (const uint64_t otherUs : {secondsToWakeupTime() * US_PER_SECOND,
                                   periodicWakeupTimerUs(periodicWakeupS_, nowUs)}) {
        if (otherUs > 0 && (timerUs == 0 || otherUs < timerUs)) timerUs = otherUs;
    }

    esp_err_t err = ESP_OK;
    if (timerUs > 0) {
        err = esp_sleep_enable_timer_wakeup(timerUs);
    } else {
        err = esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
        if (err == ESP_ERR_INVALID_STATE) err = ESP_OK;  // timer was not armed
    }
    if (err != ESP_OK) {
        LOG_E(TAG, "Light sleep timer arm failed: %s", esp_err_to_name(err));
        return 0;
    }
    return (timerUs + US_PER_SECOND - 1) / US_PER_SECOND;
}

/**
 * \brief Arms the low-level GPIO wakeup on the keypad and charger IRQ lines
 *        and the extra wake pins that do not have their wake level.
 */
void Esp32SleepController::armGpioWakeup() {
    for (gpio_num_t pin : LIGHT_SLEEP_WAKE_PINS) {
        const esp_err_t err = gpio_wakeup_enable(pin, GPIO_INTR_LOW_LEVEL);
        if (err != ESP_OK) {
            LOG_E(TAG, "GPIO%d wakeup arm failed: %s", pin, esp_err_to_name(err));
        }
    }
    for (ExtraWake& extra : extraWake_) {
        extra.woke = false;
        const auto gpio = static_cast<gpio_num_t>(extra.pin.gpio);
        if (gpio == GPIO_NUM_NC || (gpio_get_level(gpio) != 0) == extra.pin.high) continue;
        const esp_err_t err = gpio_wakeup_enable(gpio, extra.pin.high ? GPIO_INTR_HIGH_LEVEL : GPIO_INTR_LOW_LEVEL);
        extra.armed = err == ESP_OK;
        if (err != ESP_OK) LOG_E(TAG, "GPIO%d wakeup arm failed: %s", gpio, esp_err_to_name(err));
    }
    const esp_err_t err = esp_sleep_enable_gpio_wakeup();
    if (err != ESP_OK) {
        LOG_E(TAG, "GPIO wakeup enable failed: %s", esp_err_to_name(err));
    }
}

void Esp32SleepController::setExtraWakePins(const ExtraWakePin (&pins)[EXTRA_WAKE_PINS]) {
    for (size_t i = 0; i < EXTRA_WAKE_PINS; ++i) extraWake_[i] = ExtraWake{pins[i]};
}

bool Esp32SleepController::extraPinWoke(int gpio) const {
    for (const ExtraWake& extra : extraWake_) {
        if (extra.pin.gpio == gpio) return extra.woke;
    }
    return false;
}

/**
 * \brief Waits up to DEEP_SLEEP_IRQ_RELEASE_MS for the keypad IRQ line to
 *        rise, which it does once every key is back in its last read state.
 */
static void waitForKeypadIrqRelease() {
    if (gpio_input_enable(EXP_IRQ_PIN) != ESP_OK) return;
    for (uint32_t waitedMs = 0; gpio_get_level(EXP_IRQ_PIN) == 0 && waitedMs < DEEP_SLEEP_IRQ_RELEASE_MS;
         waitedMs += DEEP_SLEEP_IRQ_POLL_MS) {
        vTaskDelay(pdMS_TO_TICKS(DEEP_SLEEP_IRQ_POLL_MS));
    }
}

/**
 * \brief Enters deep sleep mode and never returns.
 */
[[noreturn]] void Esp32SleepController::enterDeepSleep(bool alarmWakeup) {
    LOG_I(TAG, "Entering deep sleep mode...");
    // The stored WiFi setting is kept; the boot after the wakeup restores it.
    if (auto* wifi = getWifiControllerInstance()) {
        wifi->disable();
    }

    auto* power = getPowerManagerInstance();
    if (power) {
        power->prepareForDeepSleep();
    }

    sleepSecureElement();

    // Mark that we're in deep sleep mode (survives reset)
    g_was_in_deep_sleep = true;
    ++g_diag_deep_sleep_count;

    // The expander holds its IRQ line low while a key differs from the last
    // read state; armed on a low line, EXT1 wakes the chip at once.
    waitForKeypadIrqRelease();

    // Callers may run before init(); without RC_FAST the RTC slow clock stops
    // in deep sleep and no wakeup source fires.
    keepRcFastInSleep();

    // GPIO wakeup, plus the timer for a wakeup time
    // Use EXT1 instead of EXT0 - less RTC GPIO issues on ESP32-S3
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_sleep_enable_ext1_wakeup_io(1ULL << EXP_IRQ_PIN, ESP_EXT1_WAKEUP_ANY_LOW);
    const uint64_t toWakeupTime = alarmWakeup ? secondsToWakeupTime() : 0;
    if (toWakeupTime > 0) {
        const esp_err_t err = esp_sleep_enable_timer_wakeup(toWakeupTime * US_PER_SECOND);
        if (err != ESP_OK) {
            LOG_E(TAG, "Deep sleep timer arm failed: %s", esp_err_to_name(err));
        }
    }

    // The backstop cannot be fed in deep sleep, where the next wakeup may be
    // hours away.
    core::sleepBackstopDisarm();

    // Enter deep sleep (causes reset on wake)
    esp_deep_sleep_start();

    // Never reached, but satisfies [[noreturn]]
    while (true) { }
}

/**
 * \brief Returns last wakeup source reported by ESP-IDF.
 * \return Wakeup source enum value.
 */
WakeupSource Esp32SleepController::getWakeupSource() const {
    esp_sleep_wakeup_cause_t cause = cdc::hal::wakeCause();

    switch (cause) {
        case ESP_SLEEP_WAKEUP_TIMER:
            return WakeupSource::TIMER;
        case ESP_SLEEP_WAKEUP_GPIO:
            return WakeupSource::GPIO;
        case ESP_SLEEP_WAKEUP_TOUCHPAD:
            return WakeupSource::TOUCHPAD;
        case ESP_SLEEP_WAKEUP_EXT0:
            return WakeupSource::EXT0;
        case ESP_SLEEP_WAKEUP_EXT1:
            return WakeupSource::EXT1;
        default:
            return WakeupSource::UNKNOWN;
    }
}

/**
 * \brief Whether a light-sleep interval is 0 or within the interval bounds.
 */
bool Esp32SleepController::isValidInterval(uint32_t seconds) {
    return seconds == 0 ||
           (seconds >= LIGHT_SLEEP_INTERVAL_MIN_S && seconds <= LIGHT_SLEEP_INTERVAL_MAX_S);
}

bool Esp32SleepController::setLightSleepInterval(uint32_t seconds) {
    if (!isValidInterval(seconds)) {
        LOG_W(TAG, "Light sleep interval %lus out of range", (unsigned long)seconds);
        return false;
    }
    if (lightSleepIntervalS_ == seconds) return true;

    core::NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    if (!nvs || nvs_set_u32(nvs, NVS_KEY_INTERVAL, seconds) != ESP_OK || nvs.commit() != ESP_OK) {
        LOG_E(TAG, "Light sleep interval not stored");
        return false;
    }
    lightSleepIntervalS_ = seconds;
    LOG_I(TAG, "Light sleep interval set to %lus", (unsigned long)seconds);
    return true;
}

/**
 * \brief Prepares GPIO/keypad state for entering sleep.
 */
void Esp32SleepController::prepareGpioForSleep() {
    LOG_D(TAG, "Preparing GPIO for sleep...");

    // Use keypad's comprehensive sleep preparation
    auto* keypad = getKeypadInstance();
    if (keypad) {
        keypad->prepareForSleep();
    }

    // Arm the charger IRQ line for the level-triggered USB-plug wakeup
    auto* power = getPowerManagerInstance();
    if (power) {
        power->prepareForSleep();
    }
}

/**
 * \brief Restores/stabilizes GPIO/keypad state after wake.
 */
void Esp32SleepController::stabilizeGpioAfterWakeup() {
    LOG_D(TAG, "Stabilizing GPIO after wakeup...");

    // Use keypad's comprehensive recovery (waits for keys, clears buffer, etc.)
    auto* keypad = getKeypadInstance();
    if (keypad) {
        keypad->recoverFromSleep();
    }

    // Refresh charger status (USB presence) and re-arm the charger IRQ
    auto* power = getPowerManagerInstance();
    if (power) {
        power->recoverFromSleep();
    }
}

/**
 * \brief Inserts a callback entry into the array, sorted by priority.
 * \param callbacks Backing storage for the callback list.
 * \param count In/out pointer to the current callback count.
 * \param entry Callback registration descriptor.
 * \param logLabel Human-readable label used in log messages.
 * \return `true` on successful registration, `false` when the limit is reached.
 */
bool Esp32SleepController::registerCallback(SleepCallbackEntry* callbacks, size_t* count,
                                            const SleepCallbackEntry& entry,
                                            const char* logLabel) {
    if (*count >= MAX_CALLBACKS) {
        LOG_W(TAG, "%s callback limit reached", logLabel);
        return false;
    }

    // Insert sorted by priority (lower priority = earlier in array)
    size_t insertPos = *count;
    for (size_t i = 0; i < *count; i++) {
        if (entry.priority < callbacks[i].priority) {
            insertPos = i;
            break;
        }
    }

    // Shift existing entries
    for (size_t i = *count; i > insertPos; i--) {
        callbacks[i] = callbacks[i - 1];
    }

    callbacks[insertPos] = entry;
    (*count)++;

    LOG_I(TAG, "Registered %s callback: %s (priority %d)",
             logLabel, entry.moduleName, entry.priority);
    return true;
}

/**
 * \brief Registers callback invoked before sleep transition.
 * \param entry Callback registration descriptor.
 * \return `true` on successful registration.
 */
bool Esp32SleepController::registerPreSleepCallback(const SleepCallbackEntry& entry) {
    return registerCallback(preSleepCallbacks_, &preSleepCount_, entry, "pre-sleep");
}

/**
 * \brief Registers callback invoked after wakeup.
 * \param entry Callback registration descriptor.
 * \return `true` on successful registration.
 */
bool Esp32SleepController::registerWakeupCallback(const SleepCallbackEntry& entry) {
    return registerCallback(wakeupCallbacks_, &wakeupCount_, entry, "wakeup");
}

/**
 * \brief Removes all callbacks belonging to one module.
 * \param moduleName Module name key.
 */
void Esp32SleepController::unregisterCallbacks(const char* moduleName) {
    if (!moduleName) return;

    // Remove from pre-sleep callbacks
    for (size_t i = 0; i < preSleepCount_; ) {
        if (preSleepCallbacks_[i].moduleName &&
            strcmp(preSleepCallbacks_[i].moduleName, moduleName) == 0) {
            // Shift remaining entries
            for (size_t j = i; j < preSleepCount_ - 1; j++) {
                preSleepCallbacks_[j] = preSleepCallbacks_[j + 1];
            }
            preSleepCount_--;
        } else {
            i++;
        }
    }

    // Remove from wakeup callbacks
    for (size_t i = 0; i < wakeupCount_; ) {
        if (wakeupCallbacks_[i].moduleName &&
            strcmp(wakeupCallbacks_[i].moduleName, moduleName) == 0) {
            for (size_t j = i; j < wakeupCount_ - 1; j++) {
                wakeupCallbacks_[j] = wakeupCallbacks_[j + 1];
            }
            wakeupCount_--;
        } else {
            i++;
        }
    }

    LOG_I(TAG, "Unregistered callbacks for: %s", moduleName);
}

/**
 * \brief Invokes callback list in current stored order.
 * \param callbacks Callback array.
 * \param count Number of active callbacks.
 */
void Esp32SleepController::invokeCallbacks(SleepCallbackEntry* callbacks, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (callbacks[i].callback) {
            LOG_D(TAG, "Invoking callback: %s", callbacks[i].moduleName);
            callbacks[i].callback(callbacks[i].context);
        }
    }
}

/**
 * \brief Loads the stored light-sleep interval; a value out of range keeps the default.
 */
void Esp32SleepController::loadFromNvs() {
    core::NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    uint32_t interval = 0;
    if (!nvs || nvs_get_u32(nvs, NVS_KEY_INTERVAL, &interval) != ESP_OK) return;
    if (!isValidInterval(interval)) {
        LOG_W(TAG, "Stored light sleep interval %lus out of range", (unsigned long)interval);
        return;
    }
    lightSleepIntervalS_ = interval;
}

/** \brief Singleton sleep-controller instance. */
static Esp32SleepController g_sleepController;

/**
 * \brief Returns the singleton sleep controller service instance.
 * \return Pointer to the global `ISleepController` implementation.
 */
ISleepController* getSleepControllerInstance() {
    return &g_sleepController;
}

} // namespace cdc::hal
