#include "plugin_manager/GpioTrigger.h"
#include "cdc_log.h"

#include "driver/gpio.h"
#include "esp_private/gpio.h"
#include "esp_timer.h"
#include "hal/gpio_ll.h"

#include <utility>

namespace cdc::plugin_manager {

namespace {

constexpr const char* TAG = "plg_trig";

}  // namespace

GpioTrigger& GpioTrigger::instance() noexcept
{
    static GpioTrigger s;
    return s;
}

void GpioTrigger::configure(const std::string& id, const GpioTriggerSpec& spec)
{
    const auto lock = guard();
    if (id == owner_ && (id.empty() || spec == spec_)) return;
    setOwner(id, spec.pin);
    spec_ = spec;
    LOG_I(TAG, "GPIO trigger: %s", id.empty() ? "off" : id.c_str());
}

bool GpioTrigger::levelActive() const
{
    return (gpio_get_level(static_cast<gpio_num_t>(pin_)) != 0) == spec_.rising;
}

void GpioTrigger::onEdge(void* arg)
{
    auto* self = static_cast<GpioTrigger*>(arg);
    portENTER_CRITICAL_ISR(&self->detector_mux_);
    if (!self->detector_.edge(self->levelActive(), esp_timer_get_time())) {
        gpio_ll_intr_disable(&GPIO, self->pin_);
    }
    portEXIT_CRITICAL_ISR(&self->detector_mux_);
}

bool GpioTrigger::open(uint32_t)
{
    const auto io = static_cast<gpio_num_t>(pin_);
    gpio_config_t cfg{};
    cfg.pin_bit_mask = 1ULL << pin_;
    cfg.mode         = GPIO_MODE_INPUT;
    cfg.pull_up_en   = spec_.pull == GpioTriggerSpec::Pull::Up ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE;
    cfg.pull_down_en = spec_.pull == GpioTriggerSpec::Pull::Down ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE;
    cfg.intr_type    = GPIO_INTR_DISABLE;
    if (gpio_config(&cfg) != ESP_OK) return false;
    const esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return false;
    if (gpio_isr_handler_add(io, &GpioTrigger::onEdge, this) != ESP_OK) return false;
    gpio_intr_disable(io);
    settled_ = sleep_armed_ = false;
    return true;
}

void GpioTrigger::close()
{
    const auto io = static_cast<gpio_num_t>(pin_);
    gpio_intr_disable(io);
    gpio_isr_handler_remove(io);
    sleep_armed_ = false;
}

void GpioTrigger::poll(uint32_t now_ms)
{
    if (sleep_armed_) return;
    if (!settled_) {
        // The pull has had no time yet: the level counts from the next poll on.
        settled_ = true;
        detector_.begin(true, spec_.debounce_ms);
        return;
    }
    const auto io = static_cast<gpio_num_t>(pin_);
    portENTER_CRITICAL(&detector_mux_);
    const bool pulse = detector_.poll(levelActive(), esp_timer_get_time());
    portEXIT_CRITICAL(&detector_mux_);
    // A light sleep leaves another interrupt type behind.
    gpio_set_intr_type(io, GPIO_INTR_ANYEDGE);
    gpio_intr_enable(io);
    if (pulse) event(now_ms);
}

void GpioTrigger::event(uint32_t now_ms)
{
    // An event that still waits for its start keeps its age.
    if (pending()) return;
    waiting_    = true;
    arrived_ms_ = now_ms;
    noteEvent(false);
}

void GpioTrigger::expire(uint32_t now_ms)
{
    if (waiting_ && now_ms - arrived_ms_ >= TRIGGER_LIFETIME_MS) waiting_ = false;
}

bool GpioTrigger::take(const std::string& id, uint8_t pin, bool& active_level)
{
    const auto lock = guard();
    if (!waiting_ || id != owner_ || pin != pin_) return false;
    active_level = spec_.rising;
    dropEvent();
    return true;
}

cdc::hal::ExtraWakePin GpioTrigger::armPin()
{
    const auto lock = guard();
    if (!listening_ || !settled_ || limit_.reached() || levelActive()) return {};
    gpio_intr_disable(static_cast<gpio_num_t>(pin_));
    sleep_armed_ = true;
    return {pin_, spec_.rising};
}

bool GpioTrigger::resume(const cdc::hal::ISleepController& sleep)
{
    const auto lock = guard();
    if (!sleep_armed_) return false;
    sleep_armed_ = false;
    const bool pulse = sleep.extraPinWoke(pin_);
    portENTER_CRITICAL(&detector_mux_);
    detector_.begin(pulse, spec_.debounce_ms);
    portEXIT_CRITICAL(&detector_mux_);
    if (!pulse) return false;
#if FEATURE_AGENT_DEBUG
    ++debug_wakes_;
#endif
    event(static_cast<uint32_t>(esp_timer_get_time() / 1000));
    return true;
}

void GpioTrigger::noteWake(bool pin_wake, bool bytes)
{
    const auto lock = guard();
    if (!listening_) return;
    if (!pin_wake) {
        limit_.noteTimerWake();
    } else if (!bytes) {
        limit_.noteSilentWake();
    }
}

}  // namespace cdc::plugin_manager
