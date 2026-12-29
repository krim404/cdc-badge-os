/**
 * \file UartTrigger.h
 * \brief Trigger by a device on a UART pin, for example a QR scanner.
 *
 * Listens with the plugin UART while no plugin has it and keeps the newest
 * complete frame in PSRAM. The owner reads it through host_uart_read() as if it
 * came over the line at that moment.
 */

#pragma once

#include "plugin_manager/PluginTrigger.h"

namespace cdc::plugin_manager {

class UartTrigger final : public PluginTrigger {
public:
    static UartTrigger& instance() noexcept;

    /// Sets the owner, an empty `id` for none. A change wipes the waiting frame.
    void configure(const std::string& id, const UartTriggerSpec& spec);

    /// Closes the port because a plugin opens the plugin UART.
    void yieldUart();
    /// True when plugin `id`, which opens the UART with `rx_pin`, is the owner.
    [[nodiscard]] bool isOwner(const std::string& id, uint8_t rx_pin);
    /// Unread bytes of the waiting frame.
    [[nodiscard]] size_t available();
    /// Moves up to `len` bytes of the waiting frame to `out`.
    size_t read(uint8_t* out, size_t len);
    /// Plugin `id` read these bytes from `rx_pin`; none when the line was quiet.
    /// A frame of the owner that the device sends again is no new event.
    void noteTaken(const std::string& id, uint8_t rx_pin, const uint8_t* bytes, size_t len);

    /// Pin for the light sleep that begins now.
    [[nodiscard]] cdc::hal::ExtraWakePin armPin();
    /// After that sleep: waits for the device to repeat the cut frame.
    /// \return true when bytes came.
    bool runWakeWindow(bool pin_wake);

    [[nodiscard]] const char* waitingKey() const override { return "core.trigger_scanned"; }
    [[nodiscard]] bool alertNamesPlugin() const override { return false; }

#if FEATURE_AGENT_DEBUG
    /// Length of the last frame, header included.
    [[nodiscard]] size_t debugLastFrameBytes();
#endif

private:
    UartTrigger() = default;

    bool open(uint32_t now_ms) override;
    void close() override;
    void poll(uint32_t now_ms) override;
    bool holdsEvent() const override { return mailbox_.available() > 0; }
    void wipeEvent() override { mailbox_.discard(); }
    void expire(uint32_t now_ms) override { mailbox_.expire(now_ms); }

    UartTriggerSpec                    spec_;
    cdc::core::PsramUniquePtr<uint8_t> storage_;
    UartTriggerMailbox                 mailbox_;
    uint32_t                           sleep_rx_bytes_ = 0;
    bool                               sleep_armed_    = false;
    std::atomic<uint32_t>              rx_bytes_{0};
#if FEATURE_AGENT_DEBUG
    size_t                             debug_last_frame_bytes_ = 0;
#endif
};

}  // namespace cdc::plugin_manager
