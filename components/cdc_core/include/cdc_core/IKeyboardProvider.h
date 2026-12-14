#pragma once

#include <cstdint>

namespace cdc::core {

/**
 * Keyboard Provider Interface
 *
 * Allows modules (TOTP, Password, etc.) to type text without knowing
 * the implementation details (BLE HID, USB HID, etc.).
 *
 * Usage pattern:
 *   // Consumer (e.g., TOTP module):
 *   auto* kb = getKeyboard();
 *   if (kb && kb->isConnected()) {
 *       kb->typeString(totpCode);
 *   }
 *
 *   // Provider: provide in start(), withdraw in stop(). BLE HID uses
 *   // ServiceType::KEYBOARD, USB HID ServiceType::WIRED_KEYBOARD.
 *   ServiceRegistry::instance().provide<IKeyboardProvider>(ServiceType::KEYBOARD, this);
 *   ServiceRegistry::instance().withdraw<IKeyboardProvider>(ServiceType::KEYBOARD, this);
 */
class IKeyboardProvider {
public:
    virtual ~IKeyboardProvider() = default;

    /**
     * Check if keyboard is connected and ready to type
     * \return true if connected and ready
     */
    virtual bool isConnected() const = 0;

    /**
     * Type a string (UTF-8 encoded)
     * \param text Text to type (null-terminated)
     * \param delayMs Delay between keystrokes in milliseconds (default 50ms)
     * \return true if the whole text reached the host; false if it was
     *         refused before typing or typing stopped early
     */
    virtual bool typeString(const char* text, uint16_t delayMs = 50) = 0;

    /**
     * Type a single character
     * \param c Character to type
     * \return true if successful
     */
    virtual bool typeChar(char c) = 0;

    /**
     * Check if typing operation is in progress
     * \return true if busy typing
     */
    virtual bool isBusy() const = 0;

    /**
     * Cancel current typing operation
     */
    virtual void cancel() = 0;

    /**
     * Get human-readable connection status for UI
     * \return Status string (e.g., "Connected to MacBook Pro")
     */
    virtual const char* getStatusText() const { return isConnected() ? "Connected" : "Disconnected"; }

    /**
     * Enter or leave a discoverable/pairable state so a host can bond.
     * For BLE providers this enables the stack and starts advertising the
     * input-device profile; for USB providers it is a no-op.
     * \param on true to become discoverable, false to stop
     * \return true if the requested state was applied
     */
    virtual bool setDiscoverable(bool on) { (void)on; return false; }
};

/**
 * Returns the keyboard used for typing: the wired provider while one is
 * provided, otherwise the wireless one.
 * \return Pointer to keyboard provider or nullptr if none is provided
 */
IKeyboardProvider* getKeyboard();

} // namespace cdc::core
