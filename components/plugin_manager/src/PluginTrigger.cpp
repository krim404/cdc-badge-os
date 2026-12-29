#include "plugin_manager/PluginTrigger.h"
#include "plugin_manager/GpioTrigger.h"
#include "plugin_manager/UartTrigger.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_log.h"

#include "driver/gpio.h"
#include "esp_timer.h"

#include <algorithm>
#include <utility>

extern "C" bool plg_gpio_in_use(uint8_t pin);

namespace cdc::plugin_manager {

namespace {

constexpr const char* TAG = "plg_trig";
constexpr uint32_t OPEN_RETRY_MS = 10000;

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

bool badgeLocked()
{
    return cdc::core::ModuleRegistry::instance().isLocked();
}

}  // namespace

const std::array<PluginTrigger*, 2>& PluginTrigger::all()
{
    static const std::array<PluginTrigger*, 2> s_all = {&UartTrigger::instance(), &GpioTrigger::instance()};
    return s_all;
}

PluginTrigger::PluginTrigger() : mutex_(xSemaphoreCreateMutex()) {}

void PluginTrigger::yieldPin(uint8_t pin)
{
    for (PluginTrigger* t : all()) {
        if (t->listen_pin_ != pin) continue;
        const auto lock = t->guard();
        if (t->pin_ == pin) t->closePort();
    }
}

void PluginTrigger::discardAll()
{
    for (PluginTrigger* t : all()) t->discard();
}

bool PluginTrigger::anyPending()
{
    return std::any_of(all().begin(), all().end(), [](const PluginTrigger* t) { return t->pending(); });
}

void PluginTrigger::armForSleep(cdc::hal::ISleepController& sleep)
{
    const cdc::hal::ExtraWakePin pins[] = {UartTrigger::instance().armPin(), GpioTrigger::instance().armPin()};
    static_assert(std::size(pins) == cdc::hal::EXTRA_WAKE_PINS);
    sleep.setExtraWakePins(pins);
}

bool PluginTrigger::afterSleep(cdc::hal::ISleepController& sleep, bool pin_wake, bool wait)
{
    auto& gpio = GpioTrigger::instance();
    const bool pulse = gpio.resume(sleep);
    if (!wait || pulse) return anyPending();
    const bool bytes = UartTrigger::instance().runWakeWindow(pin_wake);
    gpio.noteWake(pin_wake, bytes);
    return anyPending();
}

void PluginTrigger::setOwner(const std::string& id, uint8_t pin)
{
    closePort();
    dropEvent();
    owner_       = id;
    pin_         = pin;
    retry_at_ms_ = nowMs();
    owned_       = !id.empty();
}

void PluginTrigger::closePort()
{
    if (listening_) {
        close();
        gpio_reset_pin(static_cast<gpio_num_t>(pin_));
        listening_ = false;
    }
    listen_pin_ = NO_PIN;
}

void PluginTrigger::dropEvent()
{
    wipeEvent();
    start_due_ = notice_due_ = false;
    publish();
}

void PluginTrigger::publish()
{
    if (!holdsEvent()) start_due_ = notice_due_ = false;
    pending_ = start_due_;
}

void PluginTrigger::noteEvent(bool was_waiting)
{
    if (badgeLocked() && !was_waiting) {
        if (limit_.reached()) {
            dropEvent();
            return;
        }
        limit_.noteEvent();
    }
    ++event_number_;
    start_due_ = notice_due_ = true;
    publish();
}

void PluginTrigger::pump(bool port_free)
{
    if (!owned_) return;
    const auto lock = guard();
    if (owner_.empty()) return;
    const uint32_t now = nowMs();
    if (!badgeLocked()) limit_.reset();
    expire(now);
    if (port_free && !listening_ && static_cast<int32_t>(now - retry_at_ms_) >= 0) {
        // Published before the lock table is read: whoever claims the pin
        // afterwards sees it and closes the port (yieldPin()).
        listen_pin_ = pin_;
        if (plg_gpio_in_use(pin_)) {
            listen_pin_ = NO_PIN;
        } else if (open(now)) {
            listening_ = true;
        } else {
            LOG_W(TAG, "port on GPIO %u not opened", static_cast<unsigned>(pin_));
            gpio_reset_pin(static_cast<gpio_num_t>(pin_));
            listen_pin_ = NO_PIN;
            retry_at_ms_ = now + OPEN_RETRY_MS;
        }
    }
    if (listening_) poll(now);
    publish();
}

std::string PluginTrigger::pendingStart()
{
    const auto lock = guard();
    return start_due_ ? owner_ : std::string();
}

void PluginTrigger::startDone()
{
    const auto lock = guard();
    start_due_ = notice_due_ = false;
    publish();
}

bool PluginTrigger::takeNotice()
{
    const auto lock = guard();
    return std::exchange(notice_due_, false);
}

void PluginTrigger::discard()
{
    const auto lock = guard();
    dropEvent();
}

#if FEATURE_AGENT_DEBUG
PluginTrigger::DebugState PluginTrigger::debugState()
{
    const auto lock = guard();
    return {owner_, owner_.empty() ? NO_PIN : pin_, listening_, limit_.reached(), holdsEvent(),
            event_number_.load(), debug_wakes_};
}
#endif

}  // namespace cdc::plugin_manager
