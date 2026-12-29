/**
 * \file GpioTrigger.h
 * \brief Trigger by the level of a pin, for example a button or a motion sensor.
 *
 * An active level that lasts the debounce time is one event; further ones
 * while it waits change nothing. The owner takes it by watching the pin
 * (host_gpio_watch()): the watch then fires once with HOST_GPIO_WATCH_STARTED.
 */

#pragma once

#include "plugin_manager/PluginTrigger.h"

#include "freertos/FreeRTOS.h"

namespace cdc::plugin_manager {

class GpioTrigger final : public PluginTrigger {
public:
    static GpioTrigger& instance() noexcept;

    /// Sets the owner, an empty `id` for none. A change drops the waiting event.
    void configure(const std::string& id, const GpioTriggerSpec& spec);

    /// Takes the waiting event for plugin `id`, which watches `pin`.
    /// \param active_level receives the level that caused it.
    /// \return false when none waits for it.
    bool take(const std::string& id, uint8_t pin, bool& active_level);

    /// Pin for the light sleep that begins now.
    [[nodiscard]] cdc::hal::ExtraWakePin armPin();
    /// After that sleep. A level still active at the wakeup is an event.
    /// \return true for such an event.
    bool resume(const cdc::hal::ISleepController& sleep);
    /// Counts a wakeup without an event for the limit. \param bytes the UART trigger caused it.
    void noteWake(bool pin_wake, bool bytes);

    [[nodiscard]] const char* waitingKey() const override { return "core.trigger_pin"; }
    [[nodiscard]] bool alertNamesPlugin() const override { return true; }

private:
    GpioTrigger() = default;

    bool open(uint32_t now_ms) override;
    void close() override;
    void poll(uint32_t now_ms) override;
    bool holdsEvent() const override { return waiting_; }
    void wipeEvent() override { waiting_ = false; }
    void expire(uint32_t now_ms) override;

    static void onEdge(void* self);
    [[nodiscard]] bool levelActive() const;
    void event(uint32_t now_ms);

    GpioTriggerSpec   spec_;
    // Guards detector_ between the pin interrupt and the plugin tick.
    portMUX_TYPE      detector_mux_ = portMUX_INITIALIZER_UNLOCKED;
    GpioPulseDetector detector_;
    bool              settled_     = false;  // detector_ has seen the level of the open port
    bool              sleep_armed_ = false;
    bool              waiting_     = false;
    uint32_t          arrived_ms_  = 0;
};

}  // namespace cdc::plugin_manager
