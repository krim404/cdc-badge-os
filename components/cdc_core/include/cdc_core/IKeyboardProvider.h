#pragma once

#include <cstddef>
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

    /// A connected host that can receive typed text.
    struct TypingHost {
        uint8_t addr[6];   ///< Bluetooth identity address, least significant byte first
        uint8_t addrType;  ///< 0=public, 1=random
    };

    /**
     * Hosts a text could go to: the host that receives it, or every connected
     * one while the user has to choose with chooseTypingHost(). A provider
     * with one fixed host (USB) reports none.
     * \param out Receives at most \p max hosts
     * \return Number of hosts, which may exceed \p max
     */
    virtual uint8_t typingHosts(TypingHost* out, uint8_t max) const {
        (void)out; (void)max;
        return 0;
    }

    /**
     * Types into \p host until it disconnects or the badge locks.
     * \return false if it is no longer connected
     */
    virtual bool chooseTypingHost(const TypingHost& host) { (void)host; return false; }

    /// Delay between keystrokes of typeString() in milliseconds.
    static constexpr uint16_t DEFAULT_KEY_DELAY_MS = 50;

    /**
     * Types text the user asked for (auto-type of a password or code): stops
     * the background typing of the speech output and waits until it ended
     * (setBackgroundTypingStop()), then types like typeStringUntil() without
     * a stop check. Refused while the user has to choose the host
     * (typingHosts()).
     * \param text Text to type (UTF-8, null-terminated)
     * \param delayMs Delay between keystrokes in milliseconds
     * \return true if the whole text reached the host; false if it was
     *         refused before typing or typing stopped early
     */
    bool typeString(const char* text, uint16_t delayMs = DEFAULT_KEY_DELAY_MS);

    /// One key of typeKeys(): a character, a HID key as it is, or a pause.
    struct TypedKey {
        char character;  ///< ASCII character typed with its key under the host layout; 0 for none
        uint8_t usage;   ///< HID keyboard usage, sent whatever the host layout is; 0 for none
        bool shift;      ///< Shift with \ref usage
        /// Neither character nor usage: wait KEY_PAUSE_MS.
        static constexpr TypedKey text(char c) { return {c, 0, false}; }
        static constexpr TypedKey key(uint8_t usage, bool shift = false) { return {0, usage, shift}; }
        static constexpr TypedKey pause() { return {0, 0, false}; }
    };
    static constexpr uint16_t KEY_PAUSE_MS = 500;

    /**
     * Types a key sequence the user asked for, under the same conditions as
     * typeString().
     * \param keys Keys in order; not all can be sent when a character has no
     *        key under the host layout, then none is
     * \param count Number of keys
     * \param delayMs Delay between keystrokes in milliseconds
     * \return true if the whole sequence reached the host
     */
    bool typeKeys(const TypedKey* keys, size_t count, uint16_t delayMs = DEFAULT_KEY_DELAY_MS);

    /// Returns true when typing started by typeStringUntil() must stop.
    using TypingStop = bool (*)(void* ctx);

    /**
     * Type a string (UTF-8 encoded), stopping at the next character boundary
     * once \p stop returns true; \p stop is checked before the first
     * character too.
     * \param text Text to type (UTF-8, null-terminated)
     * \param delayMs Delay between keystrokes in milliseconds
     * \param stop Stop check, called from the typing task; nullptr for none
     * \param ctx Passed to \p stop
     * \return true if the whole text reached the host; false if it was
     *         refused before typing or typing stopped early
     */
    virtual bool typeStringUntil(const char* text, uint16_t delayMs, TypingStop stop, void* ctx) = 0;

    /** Transport side of typeKeys(). */
    virtual bool typeKeySequence(const TypedKey* keys, size_t count, uint16_t delayMs) {
        (void)keys; (void)count; (void)delayMs;
        return false;
    }

    /**
     * Check whether the selected input method has a key sequence for a character
     * \param codepoint Unicode code point
     * \return true if typeString() can type it
     */
    virtual bool canTypeCodepoint(uint32_t codepoint) const = 0;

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

    /**
     * Keeps the keyboard reachable for its host while it is not connected.
     * A BLE provider with a bonded host advertises only so bonded hosts
     * reconnect and does not present itself as a keyboard; a new host pairs
     * after setDiscoverable(true). Without a bonded host it presents itself
     * like setDiscoverable(true). A state set by setDiscoverable(true) stays
     * until a new host is bonded or the badge locks.
     * USB providers do nothing.
     * \return true if the provider advertises as requested
     */
    virtual bool keepReachable() { return false; }
};

/**
 * Returns the keyboard used for typing: the wired provider while one is
 * provided, otherwise the wireless one.
 * \return Pointer to keyboard provider or nullptr if none is provided
 */
IKeyboardProvider* getKeyboard();

/// Most bytes typeableText() writes per input byte: an ASCII byte can become "U+XXXX".
inline constexpr size_t TYPEABLE_GROWTH = 6;

/**
 * Copies UTF-8 text for typing on \p kb: a character the keyboard cannot type
 * becomes its code point as "U+XXXX", so the keyboard never refuses the text.
 * A byte that does not start a valid UTF-8 character is left out.
 * \param kb Keyboard the text is typed on.
 * \param text UTF-8 input; \p len bytes of it are copied, ending on a character boundary.
 * \param out Output, always terminated when \p cap is not 0.
 * \param cap Size of \p out; len * TYPEABLE_GROWTH + 1 takes any input.
 * \return Bytes written without the terminator.
 */
size_t typeableText(const IKeyboardProvider& kb, const char* text, size_t len, char* out, size_t cap);

/**
 * Registers the function IKeyboardProvider::typeString() calls to stop the
 * background typing.
 * \param stop Stops the background typing and returns once it ended; nullptr for none.
 */
void setBackgroundTypingStop(void (*stop)());

} // namespace cdc::core
