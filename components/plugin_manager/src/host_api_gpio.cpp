/**
 * \file host_api_gpio.cpp
 * \brief GPIO / PWM / ADC / I2C / SAO host API with capability + pin-lock,
 *        and edge watches delivered by the plugin tick.
 *
 * Per-call enforcement on top of the load-time CapabilityChecker:
 *   1. Pin must be allowed by the plugin manifest (gpio_pins, pwm_pins,
 *      adc_pins, or the Grove/SAO pins with `grove`/`sao`); every call that
 *      claims a pin accepts a pin from any of these lists.
 *   2. Pin must not be locked by another plugin.
 *   3. Pin must be on the plugin allow list and not on the firmware-internal
 *      block list (PluginGpioPolicy.h: display SPI, TROPIC01 CS and IRQ,
 *      charger I2C, USB, UART0 while it is the console).
 *
 * A plugin trigger (PluginTrigger.h) listens on a free pin without a lock and
 * closes when a plugin or the serial shell claims it.
 *
 * The serial GPIO commands share the pin policy but not the lock table.
 */

#include "cdc_hal/hw_config.h"
#include "cdc_hal/II2cBus.h"
#include "cdc_hal/IRtc.h"
#include "plugin_manager/CapabilityChecker.h"
#include "plugin_manager/host_api.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginGpioPolicy.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/GpioTrigger.h"
#include "mod_sao/sao.h"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_attr.h"
#include "esp_private/gpio.h"
#include "freertos/FreeRTOS.h"
#include "hal/gpio_ll.h"
#include "cdc_log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <utility>

extern "C" void* plg_get_active_plugin(void);
extern "C" void  plg_log_warn(const char* msg);
extern "C" int   plg_gpio_acquire(uint8_t pin);

namespace {

constexpr const char* TAG = "plg_gpio";

struct PinLock {
    void* owner = nullptr;
    bool  in_use = false;
    bool  held = false;  // taken by a UART, SPI bus, pixel strip or the Grove I2C through plg_gpio_acquire
    bool  i2c = false;   // held by the Grove I2C, which has no close call: host_gpio_release gives it back
};
constexpr size_t MAX_GPIO_PINS = 49;
std::array<PinLock, MAX_GPIO_PINS> s_pin_locks{};
// Guards the lock table: plugins claim pins from the plugin tick task, the
// serial shell from the main task.
portMUX_TYPE s_lock_mux = portMUX_INITIALIZER_UNLOCKED;
// Owner of the pins the serial shell's UART and SPI hold.
char s_shell_owner;

cdc::plugin_manager::Plugin* active() {
    return static_cast<cdc::plugin_manager::Plugin*>(plg_get_active_plugin());
}

bool manifest_allows_gpio(uint8_t pin) {
    auto* p = active();
    return p && cdc::plugin_manager::manifestGrantsPin(p->manifest().capabilities, pin);
}

// Claims `pin` for the calling plugin. A pin held by a peripheral is refused
// unless `allow_held`, for the calls that cannot disturb its routing.
int acquire_lock(uint8_t pin, bool allow_held = false) {
    if (pin >= MAX_GPIO_PINS) return HOST_ERR_INVALID_ARG;
    if (!cdc::plugin_manager::gpio_policy::isAllowed(pin)) return HOST_ERR_NO_CAPABILITY;
    if (!manifest_allows_gpio(pin)) return HOST_ERR_NO_CAPABILITY;

    auto* a = active();
    int rc = HOST_OK;
    portENTER_CRITICAL(&s_lock_mux);
    PinLock& lock = s_pin_locks[pin];
    if (lock.in_use && lock.owner != a) {
        rc = HOST_ERR_BUSY;
    } else if (lock.held && !allow_held) {
        rc = HOST_ERR_BUSY;
    } else {
        lock.owner  = a;
        lock.in_use = true;
    }
    portEXIT_CRITICAL(&s_lock_mux);
    if (rc == HOST_OK) cdc::plugin_manager::PluginTrigger::yieldPin(pin);
    return rc;
}

void release_lock(uint8_t pin) {
    if (pin >= MAX_GPIO_PINS) return;
    portENTER_CRITICAL(&s_lock_mux);
    s_pin_locks[pin] = PinLock{};
    portEXIT_CRITICAL(&s_lock_mux);
}

// Edge watches. The ISR masks its pin's interrupt and flags it; the plugin
// tick (plg_gpio_pump) clears the flag, unmasks the pin and fires the owner's
// action. A pin therefore raises at most one interrupt per tick.
struct PinWatch {
    gpio_int_type_t type      = GPIO_INTR_DISABLE;  // GPIO_INTR_DISABLE: not watched
    uint32_t        action_id = 0;
    int8_t          started   = -1;  // level that started the plugin (GpioTrigger.h), until it is delivered
};
std::array<PinWatch, MAX_GPIO_PINS> s_watches{};
std::array<std::atomic<bool>, MAX_GPIO_PINS> s_watch_pending{};

void IRAM_ATTR watch_isr(void* arg)
{
    const auto pin = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    gpio_ll_intr_disable(&GPIO, pin);
    s_watch_pending[pin].store(true, std::memory_order_relaxed);
}

bool watched(uint8_t pin) {
    return pin < MAX_GPIO_PINS && s_watches[pin].type != GPIO_INTR_DISABLE;
}

// Enables input and the edge interrupt of a watched pin.
bool watch_arm(uint8_t pin) {
    const auto io = static_cast<gpio_num_t>(pin);
    return gpio_input_enable(io) == ESP_OK &&
           gpio_set_intr_type(io, s_watches[pin].type) == ESP_OK &&
           gpio_intr_enable(io) == ESP_OK;
}

void watch_stop(uint8_t pin) {
    if (!watched(pin)) return;
    const auto io = static_cast<gpio_num_t>(pin);
    gpio_intr_disable(io);
    gpio_isr_handler_remove(io);
    s_watches[pin] = PinWatch{};
    s_watch_pending[pin].store(false, std::memory_order_relaxed);
}

// Pin and port release shared by every path that gives a pin back.
void pin_free(uint8_t pin) {
    watch_stop(pin);
    gpio_reset_pin(static_cast<gpio_num_t>(pin));
    gpio_od_disable(static_cast<gpio_num_t>(pin));
    release_lock(pin);
}

// Plugin PWM: each PWM pin gets its own low-speed LEDC channel so duties are
// independent. The frontlight timer and channel (EPD_LED_LEDC_*) are never
// used. All plugin channels share PWM_TIMER and therefore one frequency; the
// timer clock is XTAL like the frontlight timer, since all low-speed timers
// share one clock source.
constexpr ledc_mode_t      PWM_MODE        = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t     PWM_TIMER       = LEDC_TIMER_1;
constexpr ledc_timer_bit_t PWM_RESOLUTION  = LEDC_TIMER_10_BIT;
constexpr uint32_t         PWM_DUTY_MAX    = (1u << PWM_RESOLUTION) - 1;
constexpr uint32_t         PWM_DEFAULT_HZ  = 5000;
constexpr uint16_t         PER_MILLE_MAX   = 1000;
static_assert(PWM_TIMER != EPD_LED_LEDC_TIMER, "plugin PWM must not share the frontlight timer");

struct PwmChannel {
    uint8_t pin   = 0;
    bool    used  = false;
    void*   owner = nullptr;
};
std::array<PwmChannel, LEDC_CHANNEL_MAX> s_pwm_channels{};
// Frequency PWM_TIMER runs at, 0 while it is not configured.
uint32_t s_pwm_freq_hz = 0;

int pwm_channel_for(uint8_t pin) {
    for (size_t i = 0; i < s_pwm_channels.size(); ++i)
        if (s_pwm_channels[i].used && s_pwm_channels[i].pin == pin)
            return static_cast<int>(i);
    return -1;
}

// PWM channel on `pin` owned by the active plugin, or -1.
int pwm_channel_owned(uint8_t pin) {
    int ch = pwm_channel_for(pin);
    return (ch >= 0 && s_pwm_channels[ch].owner == active()) ? ch : -1;
}

// True if a channel other than `ch` runs on PWM_TIMER.
bool pwm_timer_shared(int ch) {
    for (size_t i = 0; i < s_pwm_channels.size(); ++i)
        if (s_pwm_channels[i].used && static_cast<int>(i) != ch) return true;
    return false;
}

int pwm_channel_alloc(uint8_t pin) {
    for (size_t i = 0; i < s_pwm_channels.size(); ++i) {
        if (i == static_cast<size_t>(EPD_LED_LEDC_CHANNEL)) continue;
        if (!s_pwm_channels[i].used) {
            s_pwm_channels[i] = { pin, true, active() };
            return static_cast<int>(i);
        }
    }
    return -1;
}

// Stops channel `ch` with the output held low and frees it.
bool pwm_channel_free(int ch) {
    esp_err_t err = ledc_stop(PWM_MODE, static_cast<ledc_channel_t>(ch), 0);
    if (err != ESP_OK) LOG_W(TAG, "ledc_stop channel %d failed: %s", ch, esp_err_to_name(err));
    s_pwm_channels[ch] = PwmChannel{};
    return err == ESP_OK;
}

uint32_t pwm_duty(uint16_t duty_per_mille) {
    return (PWM_DUTY_MAX * duty_per_mille) / PER_MILLE_MAX;
}

// Plugins reach the expansion bus (I2C1) and the Grove port. Bus 0 carries the
// charger (BQ25895) and IO expander (TCA9535) and is never exposed to plugins
// (header J3 pins 27/28 lead it off the board). The
// TROPIC01 is on SPI, not I2C, so it is unreachable here by design.
bool manifest_allows_i2c(uint8_t bus) {
    auto* p = active();
    if (!p) return false;
    for (uint8_t b : p->manifest().capabilities.i2c_bus) if (b == bus) return true;
    return false;
}

// Fetch the expansion bus, ensuring its driver is installed (idempotent).
cdc::hal::II2cBus* expansion_bus() {
    auto* bus = cdc::hal::getI2cBus1();
    return (bus && bus->init()) ? bus : nullptr;
}

constexpr uint8_t GROVE_I2C_PINS[] = { GROVE_I2C_SCL_PIN, GROVE_I2C_SDA_PIN };

/// Gives back the Grove pins the calling plugin holds for I2C.
void release_grove_i2c() {
    for (uint8_t pin : GROVE_I2C_PINS)
        if (s_pin_locks[pin].i2c && s_pin_locks[pin].owner == active()) pin_free(pin);
}

/// The Grove bus for the calling plugin. Its first call takes both pins; they
/// stay with I2C until host_gpio_release or the unload.
int open_grove_i2c(cdc::hal::II2cTransfer*& out) {
    static cdc::hal::II2cTransfer* s_bus = nullptr;
    auto* p = active();
    if (!p || !p->manifest().capabilities.grove) return HOST_ERR_NO_CAPABILITY;

    const bool open = std::all_of(std::begin(GROVE_I2C_PINS), std::end(GROVE_I2C_PINS), [p](uint8_t pin) {
        return s_pin_locks[pin].i2c && s_pin_locks[pin].owner == p;
    });
    if (!open) {
        release_grove_i2c();
        for (uint8_t pin : GROVE_I2C_PINS) {
            const int rc = plg_gpio_acquire(pin);
            if (rc != HOST_OK) {
                release_grove_i2c();
                return rc;
            }
            s_pin_locks[pin].i2c = true;
        }
        s_bus = cdc::hal::openGroveI2c();
        if (!s_bus) {
            release_grove_i2c();
            return HOST_ERR_GENERIC;
        }
    }
    out = s_bus;
    return HOST_OK;
}

/// Checks that the calling plugin may use I2C bus `bus` and opens it.
int open_i2c(uint8_t bus, cdc::hal::II2cTransfer*& out) {
    if (bus == HOST_I2C_BUS_GROVE) return open_grove_i2c(out);
    if (bus != HOST_I2C_BUS_EXPANSION) return HOST_ERR_INVALID_ARG;
    if (!manifest_allows_i2c(bus)) return HOST_ERR_NO_CAPABILITY;
    out = expansion_bus();
    return out ? HOST_OK : HOST_ERR_GENERIC;
}

/// Whether a write of `len` bytes to `addr` on `bus` sets registers of the DS3231 the
/// badge clock uses. One byte only selects the register to read.
bool writes_badge_clock(uint8_t bus, uint8_t addr, size_t len) {
    constexpr uint8_t DS3231_ADDRESS = 0x68;
    constexpr uint8_t ADDRESS_MASK = 0x7F;  // the bus sends seven address bits
    if (bus != HOST_I2C_BUS_EXPANSION || (addr & ADDRESS_MASK) != DS3231_ADDRESS || len <= 1) return false;
    const auto* rtc = cdc::hal::getRtcInstance();
    return rtc && rtc->externalClockInUse();
}

/// Host result of a SAO EEPROM access: a range outside the EEPROM is an invalid argument.
int sao_result(esp_err_t err) {
    if (err == ESP_OK) return HOST_OK;
    return err == ESP_ERR_INVALID_SIZE ? HOST_ERR_INVALID_ARG : HOST_ERR_GENERIC;
}

}  // namespace

extern "C" {

int host_gpio_set_direction(uint8_t pin, uint8_t direction)
{
    int rc = acquire_lock(pin);
    if (rc != HOST_OK) return rc;

    gpio_config_t cfg{};
    cfg.pin_bit_mask = 1ULL << pin;
    cfg.intr_type    = GPIO_INTR_DISABLE;
    cfg.pull_up_en   = GPIO_PULLUP_DISABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    switch (direction) {
        case GPIO_DIR_IN:     cfg.mode = GPIO_MODE_INPUT; break;
        case GPIO_DIR_OUT:    cfg.mode = GPIO_MODE_OUTPUT; break;
        case GPIO_DIR_OUT_OD: cfg.mode = GPIO_MODE_OUTPUT_OD; break;
        default:              return HOST_ERR_INVALID_ARG;
    }
    if (gpio_config(&cfg) != ESP_OK) return HOST_ERR_GENERIC;
    if (watched(pin) && !watch_arm(pin)) return HOST_ERR_GENERIC;
    return HOST_OK;
}

int host_gpio_set_pull(uint8_t pin, uint8_t pull)
{
    int rc = acquire_lock(pin, true);
    if (rc != HOST_OK) return rc;

    gpio_pull_mode_t mode = GPIO_FLOATING;
    switch (pull) {
        case GPIO_PULL_UP:   mode = GPIO_PULLUP_ONLY; break;
        case GPIO_PULL_DOWN: mode = GPIO_PULLDOWN_ONLY; break;
        case GPIO_PULL_NONE: mode = GPIO_FLOATING; break;
        default:             return HOST_ERR_INVALID_ARG;
    }
    return gpio_set_pull_mode(static_cast<gpio_num_t>(pin), mode) == ESP_OK
           ? HOST_OK : HOST_ERR_GENERIC;
}

int host_gpio_write(uint8_t pin, bool level)
{
    int rc = acquire_lock(pin);
    if (rc != HOST_OK) return rc;
    return gpio_set_level(static_cast<gpio_num_t>(pin), level ? 1 : 0) == ESP_OK
           ? HOST_OK : HOST_ERR_GENERIC;
}

int host_gpio_read(uint8_t pin, bool* level)
{
    if (!level) return HOST_ERR_INVALID_ARG;
    int rc = acquire_lock(pin, true);
    if (rc != HOST_OK) return rc;
    *level = gpio_get_level(static_cast<gpio_num_t>(pin)) != 0;
    return HOST_OK;
}

int host_gpio_release(uint8_t pin)
{
    if (pin >= MAX_GPIO_PINS) return HOST_ERR_INVALID_ARG;
    // Only the owner can release; silently ignore alien plugins.
    if (s_pin_locks[pin].owner != active()) return HOST_OK;
    if (s_pin_locks[pin].held && !s_pin_locks[pin].i2c) return HOST_ERR_BUSY;
    int ch = pwm_channel_for(pin);
    if (ch >= 0) pwm_channel_free(ch);
    pin_free(pin);
    return HOST_OK;
}

int host_gpio_watch(uint8_t pin, uint8_t edge, uint32_t action_id)
{
    int rc = acquire_lock(pin);
    if (rc != HOST_OK) return rc;

    gpio_int_type_t type = GPIO_INTR_DISABLE;
    switch (edge) {
        case HOST_GPIO_EDGE_NONE:    watch_stop(pin); return HOST_OK;
        case HOST_GPIO_EDGE_RISING:  type = GPIO_INTR_POSEDGE; break;
        case HOST_GPIO_EDGE_FALLING: type = GPIO_INTR_NEGEDGE; break;
        case HOST_GPIO_EDGE_ANY:     type = GPIO_INTR_ANYEDGE; break;
        default:                     return HOST_ERR_INVALID_ARG;
    }

    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return HOST_ERR_GENERIC;
    const auto io = static_cast<gpio_num_t>(pin);
    if (!watched(pin) &&
        gpio_isr_handler_add(io, watch_isr, reinterpret_cast<void*>(static_cast<uintptr_t>(pin))) != ESP_OK) {
        return HOST_ERR_GENERIC;
    }
    s_watches[pin] = PinWatch{ type, action_id, -1 };
    s_watch_pending[pin].store(false, std::memory_order_relaxed);
    if (!watch_arm(pin)) {
        watch_stop(pin);
        return HOST_ERR_GENERIC;
    }
    bool level = false;
    if (cdc::plugin_manager::GpioTrigger::instance().take(active()->id(), pin, level)) {
        s_watches[pin].started = level;
        s_watch_pending[pin].store(true, std::memory_order_relaxed);
    }
    return HOST_OK;
}

/// Plugin tick: fire the action of every watched pin that saw an edge, after
/// unmasking it so edges during the action are caught. Runs the GPIO trigger first.
void plg_gpio_pump(void)
{
    cdc::plugin_manager::GpioTrigger::instance().pump(true);
    for (uint8_t pin = 0; pin < MAX_GPIO_PINS; ++pin) {
        if (!watched(pin) || !s_watch_pending[pin].exchange(false, std::memory_order_relaxed)) continue;
        const auto io = static_cast<gpio_num_t>(pin);
        gpio_intr_enable(io);
        const int started = std::exchange(s_watches[pin].started, -1);
        const uint32_t level = started < 0 ? static_cast<uint32_t>(gpio_get_level(io))
                                           : static_cast<uint32_t>(started) | HOST_GPIO_WATCH_STARTED;
        cdc::plugin_manager::PluginManager::instance().dispatchActionTo(
            static_cast<cdc::plugin_manager::Plugin*>(s_pin_locks[pin].owner),
            s_watches[pin].action_id, pin, level);
    }
}

/// Take `pin` for the calling plugin under the same rules as the GPIO calls
/// (policy, manifest, lock owner). For other host API files (pixel strip).
int plg_gpio_acquire(uint8_t pin)
{
    const int rc = acquire_lock(pin);
    if (rc != HOST_OK) return rc;
    const int ch = pwm_channel_for(pin);
    if (ch >= 0) pwm_channel_free(ch);
    watch_stop(pin);
    s_pin_locks[pin].held = true;
    return HOST_OK;
}

/// True while a plugin or the serial shell holds `pin`.
bool plg_gpio_in_use(uint8_t pin)
{
    return pin < MAX_GPIO_PINS && s_pin_locks[pin].in_use;
}

/// Serial shell: hold a free pin for its UART or SPI, so no plugin can claim
/// it. The caller checks the pin policy. \return false when the pin is taken.
bool plg_gpio_shell_claim(uint8_t pin)
{
    if (pin >= MAX_GPIO_PINS) return false;
    bool ok = false;
    portENTER_CRITICAL(&s_lock_mux);
    PinLock& lock = s_pin_locks[pin];
    if (!lock.in_use) {
        lock = PinLock{ &s_shell_owner, true, true };
        ok = true;
    }
    portEXIT_CRITICAL(&s_lock_mux);
    if (ok) cdc::plugin_manager::PluginTrigger::yieldPin(pin);
    return ok;
}

/// Serial shell: give back and reset a pin plg_gpio_shell_claim took.
void plg_gpio_shell_release(uint8_t pin)
{
    if (pin >= MAX_GPIO_PINS || s_pin_locks[pin].owner != &s_shell_owner) return;
    pin_free(pin);
}

/// Give back a pin plg_gpio_acquire took and reset it.
void plg_gpio_release(uint8_t pin)
{
    if (pin >= MAX_GPIO_PINS || !s_pin_locks[pin].held) return;
    pin_free(pin);
}

void plg_gpio_on_unload(void* plugin)
{
    if (!plugin) return;
    for (uint8_t pin = 0; pin < MAX_GPIO_PINS; ++pin) {
        if (!s_pin_locks[pin].in_use || s_pin_locks[pin].owner != plugin) continue;
        int ch = pwm_channel_for(pin);
        if (ch >= 0) {
            pwm_channel_free(ch);
            LOG_W(TAG, "force-releasing leaked PWM on GPIO %u", pin);
        }
        if (!s_pin_locks[pin].i2c) LOG_W(TAG, "force-releasing leaked GPIO %u", pin);
        pin_free(pin);
    }
    // Sweep PWM channels too, in case one outlived its pin lock.
    for (size_t i = 0; i < s_pwm_channels.size(); ++i) {
        if (!s_pwm_channels[i].used || s_pwm_channels[i].owner != plugin) continue;
        pwm_channel_free(static_cast<int>(i));
        LOG_W(TAG, "force-releasing leaked PWM channel %u", static_cast<unsigned>(i));
    }
}

int host_gpio_pwm_start(uint8_t pin, uint32_t freq_hz, uint16_t duty_per_mille)
{
    int rc = acquire_lock(pin);
    if (rc != HOST_OK) return rc;
    if (duty_per_mille > PER_MILLE_MAX) return HOST_ERR_INVALID_ARG;

    int ch = pwm_channel_for(pin);
    const uint32_t freq = freq_hz ? freq_hz : PWM_DEFAULT_HZ;
    if (freq != s_pwm_freq_hz) {
        if (pwm_timer_shared(ch)) return HOST_ERR_BUSY;
        ledc_timer_config_t timer{};
        timer.speed_mode      = PWM_MODE;
        timer.duty_resolution = PWM_RESOLUTION;
        timer.timer_num       = PWM_TIMER;
        timer.freq_hz         = freq;
        timer.clk_cfg         = LEDC_USE_XTAL_CLK;
        if (ledc_timer_config(&timer) != ESP_OK) {
            s_pwm_freq_hz = 0;
            return HOST_ERR_INVALID_ARG;
        }
        s_pwm_freq_hz = freq;
    }

    const bool fresh = (ch < 0);
    if (fresh) ch = pwm_channel_alloc(pin);
    if (ch < 0) return HOST_ERR_NO_MEMORY;

    ledc_channel_config_t cfg{};
    cfg.channel    = static_cast<ledc_channel_t>(ch);
    cfg.duty       = pwm_duty(duty_per_mille);
    cfg.gpio_num   = pin;
    cfg.speed_mode = PWM_MODE;
    cfg.hpoint     = 0;
    cfg.timer_sel  = PWM_TIMER;
    if (ledc_channel_config(&cfg) != ESP_OK) {
        if (fresh) s_pwm_channels[ch] = PwmChannel{};
        return HOST_ERR_GENERIC;
    }
    return HOST_OK;
}

int host_gpio_pwm_set_duty(uint8_t pin, uint16_t duty_per_mille)
{
    if (duty_per_mille > PER_MILLE_MAX) return HOST_ERR_INVALID_ARG;
    int ch = pwm_channel_owned(pin);
    if (ch < 0) return HOST_ERR_INVALID_ARG;
    auto channel  = static_cast<ledc_channel_t>(ch);
    if (ledc_set_duty(PWM_MODE, channel, pwm_duty(duty_per_mille)) != ESP_OK) return HOST_ERR_GENERIC;
    if (ledc_update_duty(PWM_MODE, channel) != ESP_OK)                        return HOST_ERR_GENERIC;
    return HOST_OK;
}

int host_gpio_pwm_stop(uint8_t pin)
{
    int ch = pwm_channel_owned(pin);
    if (ch < 0) return HOST_ERR_INVALID_ARG;
    return pwm_channel_free(ch) ? HOST_OK : HOST_ERR_GENERIC;
}

int host_adc_read(uint8_t pin, uint16_t* raw, uint16_t* millivolt)
{
    if (!raw && !millivolt) return HOST_ERR_INVALID_ARG;
    int rc = acquire_lock(pin);
    if (rc != HOST_OK) return rc;

    // ADC1 channel mapping for user pins (ADC2 conflicts with WiFi).
    struct AdcMap { uint8_t pin; adc_channel_t ch; };
    constexpr AdcMap PINS[] = {
        { 2, ADC_CHANNEL_1 }, { 3, ADC_CHANNEL_2 },
        { 4, ADC_CHANNEL_3 }, { 5, ADC_CHANNEL_4 },
        { 6, ADC_CHANNEL_5 }, { 7, ADC_CHANNEL_6 },
        { 9, ADC_CHANNEL_8 },
    };
    adc_channel_t ch = static_cast<adc_channel_t>(-1);
    for (const auto& m : PINS) if (m.pin == pin) ch = m.ch;
    if (static_cast<int>(ch) < 0) return HOST_ERR_NOT_SUPPORTED;

    adc_oneshot_unit_handle_t unit;
    adc_oneshot_unit_init_cfg_t unit_cfg{};
    unit_cfg.unit_id  = ADC_UNIT_1;
    unit_cfg.ulp_mode = ADC_ULP_MODE_DISABLE;
    if (adc_oneshot_new_unit(&unit_cfg, &unit) != ESP_OK) return HOST_ERR_GENERIC;

    adc_oneshot_chan_cfg_t chan_cfg{};
    chan_cfg.atten    = ADC_ATTEN_DB_12;
    chan_cfg.bitwidth = ADC_BITWIDTH_DEFAULT;
    if (adc_oneshot_config_channel(unit, ch, &chan_cfg) != ESP_OK) {
        adc_oneshot_del_unit(unit);
        return HOST_ERR_GENERIC;
    }

    int reading = 0;
    esp_err_t err = adc_oneshot_read(unit, ch, &reading);
    adc_oneshot_del_unit(unit);
    if (err != ESP_OK) return HOST_ERR_GENERIC;

    if (raw) *raw = static_cast<uint16_t>(reading);
    if (millivolt) {
        // Rough conversion without calibration; ATTEN_DB_12 gives ~3300 mV full-scale on 12-bit.
        *millivolt = static_cast<uint16_t>(reading * 3300 / 4095);
    }
    return HOST_OK;
}

// I2C and SAO EEPROM are thin capability gates over the I2cBus HAL and the SAO
// module; the raw transaction logic lives in cdc_hal/I2cBus and mod_sao, not here.

int host_i2c_write(uint8_t bus, uint8_t addr, const uint8_t* data, size_t len)
{
    if (!data && len) return HOST_ERR_INVALID_ARG;
    cdc::hal::II2cTransfer* b = nullptr;
    const int rc = open_i2c(bus, b);
    if (rc != HOST_OK) return rc;
    if (writes_badge_clock(bus, addr, len)) return HOST_ERR_BUSY;
    return b->writeRaw(addr, data, len) == ESP_OK ? HOST_OK : HOST_ERR_GENERIC;
}

int host_i2c_read(uint8_t bus, uint8_t addr, uint8_t* data, size_t len)
{
    if (!data || len == 0) return HOST_ERR_INVALID_ARG;
    cdc::hal::II2cTransfer* b = nullptr;
    const int rc = open_i2c(bus, b);
    if (rc != HOST_OK) return rc;
    return b->readRaw(addr, data, len) == ESP_OK ? HOST_OK : HOST_ERR_GENERIC;
}

int host_i2c_write_read(uint8_t bus, uint8_t addr,
                        const uint8_t* wr, size_t wr_len,
                        uint8_t* rd, size_t rd_len)
{
    if ((!wr && wr_len) || !rd || rd_len == 0) return HOST_ERR_INVALID_ARG;
    cdc::hal::II2cTransfer* b = nullptr;
    const int rc = open_i2c(bus, b);
    if (rc != HOST_OK) return rc;
    if (writes_badge_clock(bus, addr, wr_len)) return HOST_ERR_BUSY;
    return b->writeReadRaw(addr, wr, wr_len, rd, rd_len) == ESP_OK ? HOST_OK : HOST_ERR_GENERIC;
}

int host_i2c_scan(uint8_t bus, uint8_t* found_addrs, size_t* count)
{
    if (!found_addrs || !count) return HOST_ERR_INVALID_ARG;
    cdc::hal::II2cTransfer* b = nullptr;
    const int rc = open_i2c(bus, b);
    if (rc != HOST_OK) return rc;
    return b->scan(found_addrs, count) == ESP_OK ? HOST_OK : HOST_ERR_GENERIC;
}

int host_sao_eeprom_read(uint16_t off, uint8_t* buf, size_t len)
{
    if (!buf || len == 0) return HOST_ERR_INVALID_ARG;
    auto* p = active();
    if (!p || !p->manifest().capabilities.sao) return HOST_ERR_NO_CAPABILITY;
    return sao_result(sao_eeprom_read(off, buf, len));
}

int host_sao_eeprom_write(uint16_t off, const uint8_t* buf, size_t len)
{
    if (!buf || len == 0) return HOST_ERR_INVALID_ARG;
    auto* p = active();
    if (!p || !p->manifest().capabilities.sao) return HOST_ERR_NO_CAPABILITY;
    return sao_result(sao_eeprom_write(off, buf, len));
}

}  // extern "C"
