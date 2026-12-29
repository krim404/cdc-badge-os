#include "plugin_manager/UartTrigger.h"
#include "cdc_hal/IKeypad.h"  // before host_api.h, whose KEY_* macros clash with the Key enum
#include "plugin_manager/host_api.h"
#include "cdc_log.h"

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"

namespace cdc::plugin_manager {

namespace {

constexpr const char* TAG  = "plg_trig";
/// The plugin UART; host_uart_open() closes the trigger first.
constexpr uart_port_t PORT = UART_NUM_1;
/// Received bytes the driver collects before it hands them out, so that a
/// running frame shows up in every poll.
constexpr int RX_CHUNK_BYTES = 16;
/// Wait for the first byte after a wakeup.
constexpr uint32_t WAKE_FIRST_BYTE_MS = 150;
/// Wait for more bytes once some came: longer than the repeat time of a scanner.
constexpr uint32_t WAKE_REPEAT_MS = 3000;
/// Longest wait after a wakeup, within the margin of the sleep backstop.
constexpr uint32_t WAKE_WINDOW_MAX_MS = 15000;
constexpr uint32_t WAKE_POLL_MS = 20;

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

}  // namespace

UartTrigger& UartTrigger::instance() noexcept
{
    static UartTrigger s;
    return s;
}

void UartTrigger::configure(const std::string& id, const UartTriggerSpec& spec)
{
    const auto lock = guard();
    if (id == owner_ && (id.empty() || spec == spec_)) return;
    setOwner(id, spec.rx_pin);
    mailbox_.reset(spec.heads);
    storage_.reset();
    spec_ = spec;
    LOG_I(TAG, "UART trigger: %s", id.empty() ? "off" : id.c_str());
}

bool UartTrigger::open(uint32_t now_ms)
{
    if (!storage_) {
        storage_ = cdc::core::psramAlloc<uint8_t>(UartTriggerMailbox::STORAGE_BYTES);
        if (!storage_) return false;
        mailbox_.setStorage(storage_.get());
    }
    uart_config_t cfg{};
    cfg.baud_rate  = static_cast<int>(spec_.baud);
    cfg.data_bits  = UART_DATA_8_BITS;
    cfg.parity     = UART_PARITY_DISABLE;
    cfg.stop_bits  = UART_STOP_BITS_1;
    cfg.flow_ctrl  = UART_HW_FLOWCTRL_DISABLE;
    cfg.source_clk = UART_SCLK_XTAL;
    if (uart_driver_install(PORT, HOST_UART_RX_BUFFER, 0, 0, nullptr, 0) != ESP_OK) return false;
    esp_err_t err = uart_param_config(PORT, &cfg);
    if (err == ESP_OK) {
        err = uart_set_pin(PORT, UART_PIN_NO_CHANGE, pin_, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (err == ESP_OK) err = gpio_pullup_en(static_cast<gpio_num_t>(pin_));
    if (err == ESP_OK) err = uart_set_rx_full_threshold(PORT, RX_CHUNK_BYTES);
    if (err != ESP_OK) {
        uart_driver_delete(PORT);
        return false;
    }
    mailbox_.portOpened(now_ms);
    return true;
}

void UartTrigger::close()
{
    uart_driver_delete(PORT);
}

void UartTrigger::poll(uint32_t now_ms)
{
    uint8_t chunk[128];
    int n = 0;
    do {
        n = uart_read_bytes(PORT, chunk, sizeof(chunk), 0);
        const size_t len = n > 0 ? static_cast<size_t>(n) : 0;
        rx_bytes_ += len;
        const bool was_waiting = pending();
        if (mailbox_.feed(chunk, len, now_ms) == UartTriggerMailbox::Fed::Frame) {
#if FEATURE_AGENT_DEBUG
            debug_last_frame_bytes_ = mailbox_.frameBytes();
#endif
            noteEvent(was_waiting);
        }
    } while (n == static_cast<int>(sizeof(chunk)));
    mbedtls_platform_zeroize(chunk, sizeof(chunk));
}

void UartTrigger::yieldUart()
{
    const auto lock = guard();
    closePort();
}

bool UartTrigger::isOwner(const std::string& id, uint8_t rx_pin)
{
    const auto lock = guard();
    return id == owner_ && rx_pin == pin_;
}

size_t UartTrigger::available()
{
    const auto lock = guard();
    return mailbox_.available();
}

size_t UartTrigger::read(uint8_t* out, size_t len)
{
    const auto lock = guard();
    const size_t n = mailbox_.read(out, len);
    if (!holdsEvent()) dropEvent();
    return n;
}

void UartTrigger::noteTaken(const std::string& id, uint8_t rx_pin, const uint8_t* bytes, size_t len)
{
    const auto lock = guard();
    if (id == owner_ && rx_pin == pin_) mailbox_.noteTaken(bytes, len, nowMs());
}

cdc::hal::ExtraWakePin UartTrigger::armPin()
{
    const auto lock = guard();
    sleep_armed_ = listening_ && !limit_.reached();
    if (!sleep_armed_) return {};
    mailbox_.skipUntilSilence();
    sleep_rx_bytes_ = rx_bytes_;
    return {pin_, false};
}

bool UartTrigger::runWakeWindow(bool pin_wake)
{
    if (!sleep_armed_) return false;
    if (!pin_wake) {
        const auto lock = guard();
        limit_.noteTimerWake();
        return false;
    }
    const auto* keypad = cdc::hal::getKeypadInstance();
    const uint32_t start = nowMs();
    uint32_t last_rx_ms = start;
    uint32_t seen = sleep_rx_bytes_;
    while (!pending() && !(keypad && keypad->anyKeyDown())) {
        const uint32_t now = nowMs();
        if (const uint32_t bytes = rx_bytes_; bytes != seen) {
            seen = bytes;
            last_rx_ms = now;
        }
        const uint32_t wait = seen == sleep_rx_bytes_ ? WAKE_FIRST_BYTE_MS : WAKE_REPEAT_MS;
        if (now - last_rx_ms >= wait || now - start >= WAKE_WINDOW_MAX_MS) break;
        vTaskDelay(pdMS_TO_TICKS(WAKE_POLL_MS));
    }
    const auto lock = guard();
    const bool bytes_came = rx_bytes_ != sleep_rx_bytes_;
#if FEATURE_AGENT_DEBUG
    if (bytes_came) ++debug_wakes_;
#endif
    if (pending()) return bytes_came;  // counted when it arrived
    if (bytes_came) {
        limit_.noteEvent();
    } else {
        limit_.noteSilentWake();
    }
    return bytes_came;
}

#if FEATURE_AGENT_DEBUG
size_t UartTrigger::debugLastFrameBytes()
{
    const auto lock = guard();
    return debug_last_frame_bytes_;
}
#endif

}  // namespace cdc::plugin_manager
