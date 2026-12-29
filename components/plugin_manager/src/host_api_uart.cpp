/**
 * \file host_api_uart.cpp
 * \brief Plugin UART host API: one hardware UART on pins the manifest grants.
 *
 * The plugin UART is UART1; UART0 stays free for an IDF console build. One
 * plugin owns it at a time, and its pins are taken through the GPIO pin lock,
 * so the pin policy and the manifest grant apply as for every GPIO call. The
 * driver keeps a receive buffer only: host_uart_write fills the hardware FIFO
 * directly and waits for it to drain, so a write never waits longer than its
 * timeout. The UART trigger (UartTrigger.h) uses the UART while no plugin has
 * it; its waiting frame precedes the bytes of the line when its owner reads.
 * Host calls, the pump and the unload hook run under the plugin call
 * lock.
 */

#include "plugin_manager/host_api.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/UartTrigger.h"
#include "cdc_log.h"

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_private/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#include <algorithm>

namespace pm = cdc::plugin_manager;

extern "C" void* plg_get_active_plugin(void);
extern "C" int   plg_gpio_acquire(uint8_t pin);
extern "C" void  plg_gpio_release(uint8_t pin);

namespace {

constexpr const char* TAG  = "plg_uart";
constexpr uart_port_t PORT = UART_NUM_1;
constexpr int64_t US_PER_MS = 1000;
#if defined(CONFIG_ESP_CONSOLE_UART_NUM)
static_assert(CONFIG_ESP_CONSOLE_UART_NUM != PORT, "the plugin UART must not be the console UART");
#endif

struct UartState {
    void*    owner        = nullptr;
    uint8_t  tx_pin       = HOST_PIN_NONE;
    uint8_t  rx_pin       = HOST_PIN_NONE;
    uint32_t rx_action_id = 0;
    bool     from_trigger = false;  // reads take the waiting frame of the trigger first
};
UartState s_uart;

bool manifest_allows()
{
    auto* p = static_cast<pm::Plugin*>(plg_get_active_plugin());
    return p && p->manifest().capabilities.uart;
}

bool caller_owns()
{
    return s_uart.owner && s_uart.owner == plg_get_active_plugin();
}

TickType_t wait_ticks(uint32_t timeout_ms)
{
    return pdMS_TO_TICKS(std::min<uint32_t>(timeout_ms, HOST_UART_TIMEOUT_MAX_MS));
}

void release_pins()
{
    if (s_uart.tx_pin != HOST_PIN_NONE) plg_gpio_release(s_uart.tx_pin);
    if (s_uart.rx_pin != HOST_PIN_NONE && s_uart.rx_pin != s_uart.tx_pin) plg_gpio_release(s_uart.rx_pin);
}

void close_uart()
{
    if (!s_uart.owner) return;
    uart_driver_delete(PORT);
    release_pins();
    s_uart = UartState{};
}

bool map_config(uint8_t data_bits, uint8_t parity, uint8_t stop_bits, uart_config_t& cfg)
{
    switch (data_bits) {
        case 5: cfg.data_bits = UART_DATA_5_BITS; break;
        case 6: cfg.data_bits = UART_DATA_6_BITS; break;
        case 7: cfg.data_bits = UART_DATA_7_BITS; break;
        case 8: cfg.data_bits = UART_DATA_8_BITS; break;
        default: return false;
    }
    switch (parity) {
        case HOST_UART_PARITY_NONE: cfg.parity = UART_PARITY_DISABLE; break;
        case HOST_UART_PARITY_EVEN: cfg.parity = UART_PARITY_EVEN; break;
        case HOST_UART_PARITY_ODD:  cfg.parity = UART_PARITY_ODD; break;
        default: return false;
    }
    switch (stop_bits) {
        case 1: cfg.stop_bits = UART_STOP_BITS_1; break;
        case 2: cfg.stop_bits = UART_STOP_BITS_2; break;
        default: return false;
    }
    return true;
}

// Claims both pins for the caller. On failure nothing stays claimed.
int acquire_pins(uint8_t tx_pin, uint8_t rx_pin)
{
    if (tx_pin != HOST_PIN_NONE) {
        const int rc = plg_gpio_acquire(tx_pin);
        if (rc != HOST_OK) return rc;
    }
    if (rx_pin != HOST_PIN_NONE && rx_pin != tx_pin) {
        const int rc = plg_gpio_acquire(rx_pin);
        if (rc != HOST_OK) {
            if (tx_pin != HOST_PIN_NONE) plg_gpio_release(tx_pin);
            return rc;
        }
    }
    return HOST_OK;
}

int to_pin(uint8_t pin)
{
    return pin == HOST_PIN_NONE ? UART_PIN_NO_CHANGE : pin;
}

}  // namespace

extern "C" {

int host_uart_open(uint8_t tx_pin, uint8_t rx_pin, uint32_t baud, uint8_t data_bits,
                   uint8_t parity, uint8_t stop_bits, uint32_t rx_action_id)
{
    if (!manifest_allows()) return HOST_ERR_NO_CAPABILITY;
    if (s_uart.owner && !caller_owns()) return HOST_ERR_BUSY;
    if (tx_pin == HOST_PIN_NONE && rx_pin == HOST_PIN_NONE) return HOST_ERR_INVALID_ARG;
    if (baud < HOST_UART_BAUD_MIN || baud > HOST_UART_BAUD_MAX) return HOST_ERR_INVALID_ARG;

    uart_config_t cfg{};
    cfg.baud_rate  = static_cast<int>(baud);
    cfg.flow_ctrl  = UART_HW_FLOWCTRL_DISABLE;
    cfg.source_clk = UART_SCLK_XTAL;  // unaffected by frequency scaling, which halves the APB clock
    if (!map_config(data_bits, parity, stop_bits, cfg)) return HOST_ERR_INVALID_ARG;

    close_uart();
    pm::UartTrigger::instance().yieldUart();
    int rc = acquire_pins(tx_pin, rx_pin);
    if (rc != HOST_OK) return rc;

    esp_err_t err = uart_driver_install(PORT, HOST_UART_RX_BUFFER, 0, 0, nullptr, 0);
    if (err != ESP_OK) {
        LOG_W(TAG, "driver install failed: %s", esp_err_to_name(err));
        release_pins();
        return HOST_ERR_GENERIC;
    }
    auto* plugin = static_cast<pm::Plugin*>(plg_get_active_plugin());
    s_uart = UartState{ plugin, tx_pin, rx_pin, rx_action_id,
                        pm::UartTrigger::instance().isOwner(plugin->id(), rx_pin) };

    err = uart_param_config(PORT, &cfg);
    if (err == ESP_OK) {
        err = uart_set_pin(PORT, to_pin(tx_pin), to_pin(rx_pin), UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (err == ESP_OK && tx_pin == rx_pin) {
        const auto io = static_cast<gpio_num_t>(tx_pin);
        err = gpio_od_enable(io);
        if (err == ESP_OK) err = gpio_pullup_en(io);
    }
    if (err != ESP_OK) {
        LOG_W(TAG, "configuration failed: %s", esp_err_to_name(err));
        close_uart();
        return HOST_ERR_GENERIC;
    }
    return HOST_OK;
}

/// Sends `data` on `port`, a UART installed without a transmit buffer, by
/// filling the hardware FIFO and waiting for it to drain, for at most
/// `timeout_ms` (cut to HOST_UART_TIMEOUT_MAX_MS). Shared with the serial shell.
/// \return Bytes sent, or HOST_ERR_GENERIC on a driver error.
int plg_uart_send(int port, const uint8_t* data, size_t len, uint32_t timeout_ms)
{
    const auto uart = static_cast<uart_port_t>(port);
    const int64_t deadline_us =
        esp_timer_get_time() + static_cast<int64_t>(std::min<uint32_t>(timeout_ms, HOST_UART_TIMEOUT_MAX_MS)) * US_PER_MS;
    size_t sent = 0;
    while (sent < len) {
        const int n = uart_tx_chars(uart, reinterpret_cast<const char*>(data + sent), len - sent);
        if (n < 0) return HOST_ERR_GENERIC;
        sent += static_cast<size_t>(n);
        if (sent == len) break;
        const int64_t left_us = deadline_us - esp_timer_get_time();
        if (left_us <= 0) break;
        if (uart_wait_tx_done(uart, pdMS_TO_TICKS(left_us / US_PER_MS) + 1) != ESP_OK) break;
    }
    return static_cast<int>(sent);
}

int host_uart_write(const uint8_t* data, size_t len, uint32_t timeout_ms)
{
    if (!manifest_allows()) return HOST_ERR_NO_CAPABILITY;
    if (!caller_owns()) return HOST_ERR_NOT_FOUND;
    if (s_uart.tx_pin == HOST_PIN_NONE) return HOST_ERR_NOT_SUPPORTED;
    if (!data && len) return HOST_ERR_INVALID_ARG;
    return plg_uart_send(PORT, data, len, timeout_ms);
}

int host_uart_read(uint8_t* buf, size_t len, uint32_t timeout_ms)
{
    if (!manifest_allows()) return HOST_ERR_NO_CAPABILITY;
    if (!caller_owns()) return HOST_ERR_NOT_FOUND;
    if (s_uart.rx_pin == HOST_PIN_NONE) return HOST_ERR_NOT_SUPPORTED;
    if (!buf && len) return HOST_ERR_INVALID_ARG;
    if (len == 0) return 0;
    auto& trigger = pm::UartTrigger::instance();
    int n = s_uart.from_trigger ? static_cast<int>(trigger.read(buf, len)) : 0;
    if (n == 0) {
        s_uart.from_trigger = false;
        n = uart_read_bytes(PORT, buf, len, wait_ticks(timeout_ms));
    }
    if (n >= 0) {
        trigger.noteTaken(static_cast<pm::Plugin*>(s_uart.owner)->id(), s_uart.rx_pin, buf, static_cast<size_t>(n));
    }
    return n < 0 ? HOST_ERR_GENERIC : n;
}

int host_uart_close(void)
{
    if (!manifest_allows()) return HOST_ERR_NO_CAPABILITY;
    if (!caller_owns()) return HOST_ERR_NOT_FOUND;
    close_uart();
    return HOST_OK;
}

/// Plugin tick: run the UART trigger, then fire the owner's receive action
/// while bytes wait.
void plg_uart_pump(void)
{
    pm::UartTrigger::instance().pump(s_uart.owner == nullptr);
    if (!s_uart.owner || !s_uart.rx_action_id || s_uart.rx_pin == HOST_PIN_NONE) return;
    size_t waiting = 0;
    if (uart_get_buffered_data_len(PORT, &waiting) != ESP_OK) return;
    if (s_uart.from_trigger) waiting += pm::UartTrigger::instance().available();
    if (waiting == 0) return;
    pm::PluginManager::instance().dispatchActionTo(static_cast<pm::Plugin*>(s_uart.owner),
                                                   s_uart.rx_action_id, 0,
                                                   static_cast<uint32_t>(waiting));
}

/// Close the UART of a plugin that is being unloaded.
void plg_uart_on_unload(void* plugin)
{
    if (s_uart.owner == plugin) close_uart();
}

}  // extern "C"
