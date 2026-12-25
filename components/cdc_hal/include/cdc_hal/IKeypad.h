#pragma once

#include "cdc_core/IService.h"
#include <cstdint>

namespace cdc::hal {

/**
 * Key codes for the 12-button keypad
 * Physical layout:
 *   [1] [2] [3]
 *   [4] [5] [6]
 *   [7] [8] [9]
 *   [N] [0] [Y]   (N=Cancel, Y=OK)
 */
enum class Key : char {
    KEY_1 = '1', KEY_2 = '2', KEY_3 = '3',
    KEY_4 = '4', KEY_5 = '5', KEY_6 = '6',
    KEY_7 = '7', KEY_8 = '8', KEY_9 = '9',
    KEY_NO = 'N', KEY_0 = '0', KEY_YES = 'Y',
    KEY_NONE = 0
};

/**
 * Keypad event callback
 */
using KeyCallback = void(*)(Key key, bool pressed);

/**
 * \brief Buffered key event: a short press or a long press.
 */
struct KeyEvent {
    Key key = Key::KEY_NONE;  ///< KEY_NONE when the buffer is empty
    bool longPress = false;   ///< true for a long press, false for a short press
};

/**
 * Keypad interface for button input
 */
class IKeypad : public core::IService {
public:
    virtual ~IKeypad() = default;

    /**
     * Poll for key state changes
     * Should be called periodically from main loop
     */
    virtual void poll() = 0;

    /**
     * Check if a specific key is currently pressed
     */
    virtual bool isKeyPressed(Key key) const = 0;

    /**
     * Get the next short press from the buffer (consumes it)
     * @return Key code, or KEY_NONE if the buffer is empty or its next event
     *         is a long press; a long press stays buffered for getNextEvent()
     */
    virtual Key getNextKey() = 0;

    /**
     * \brief Takes the next short or long press from the buffer, in the order
     *        the keypad detected them.
     * \return The event; its key is KEY_NONE if the buffer is empty.
     */
    virtual KeyEvent getNextEvent() = 0;

    /**
     * Check if there are key events in the buffer
     */
    virtual bool hasKey() const = 0;

    /**
     * Check if any key is currently pressed. While awake, a released key
     * counts as pressed until its short press is in the buffer.
     */
    virtual bool anyKeyDown() const = 0;

    /**
     * Set callback for key events
     * @param callback Function to call on key press/release
     */
    virtual void setCallback(KeyCallback callback) = 0;

    /**
     * Enable/disable long-press detection. A long press is buffered as a
     * KeyEvent with longPress set, behind the presses detected before it.
     * @param enabled Enable long-press
     * @param thresholdMs Time in ms to trigger long-press
     */
    virtual void setLongPressEnabled(bool enabled, uint32_t thresholdMs = 800) = 0;

    /**
     * Set callback for the reserved rescue chord (N + Y held together).
     * Fired once per chord hold; used for the anti-block instant lock.
     */
    using PanicChordCallback = void(*)();
    virtual void setPanicChordCallback(PanicChordCallback callback) = 0;

    /**
     * \brief Arms the key lock: 1 + 9 pressed together engage it, 1 + 9 held
     *        alone for 2 s in a later press release it. While engaged and armed
     *        it suppresses every key event, long press and the rescue chord.
     *        Disarming keeps its state and lets all keys pass.
     * \param armed true while the lock screen takes the keys.
     */
    virtual void setKeyLockArmed(bool armed) = 0;

    /** \brief Whether the key lock is engaged, armed or not. */
    virtual bool isKeyLocked() const = 0;

    /** \brief Whether the chord that releases the engaged key lock is held. */
    virtual bool isKeyUnlockHeld() const = 0;

    /** Independent requesters of deferred short-press mode (OR-combined). */
    static constexpr uint32_t DEFER_SRC_VIEW  = 1u << 0;  ///< active view (e.g. canvas long-press)
    static constexpr uint32_t DEFER_SRC_EVENT = 1u << 1;  ///< plugin KEY_LONG_PRESS subscription
    static constexpr uint32_t DEFER_SRC_MENU  = 1u << 2;  ///< context menu shown as a modal

    /**
     * Defer the short-press event until key release and suppress it when a
     * long-press already fired. When no source requests it (default) the short
     * press is emitted on key-down, except for N: while long-press is enabled,
     * N is always deferred because its long press is the system cancel. Each source is tracked independently and
     * OR-combined, so a view and an event subscription cannot clobber each
     * other.
     * @param source  One of the DEFER_SRC_* bits identifying the requester.
     * @param enabled Whether that source requests deferred short-press.
     */
    virtual void setDeferShortPress(uint32_t source, bool enabled) {
        (void)source;
        (void)enabled;
    }

    /**
     * Re-emit a held key on a repeat schedule, for every view. While a single
     * key is held, the key is re-buffered every period_ms after an initial
     * delay. Mutually exclusive with long-press: a non-zero period suppresses
     * the long-press for held keys. N never repeats while long-press is
     * enabled. Pass 0/0 to disable (default).
     * @param initial_ms Delay before the first repeat.
     * @param period_ms  Interval between subsequent repeats; 0 disables.
     */
    virtual void setKeyRepeat(uint16_t initial_ms, uint16_t period_ms) {
        (void)initial_ms;
        (void)period_ms;
    }

    /**
     * Prepare keypad for sleep mode
     * Disables ISR and interrupt to prevent spurious wakeups
     */
    virtual void prepareForSleep() = 0;

    /**
     * Recover keypad after sleep wakeup
     * Re-enables the ISR; the keypad task clears the buffer and ignores the
     * keys held at wakeup until they are released
     */
    virtual void recoverFromSleep() = 0;

    /**
     * Clear key buffer (consume all pending keys)
     */
    virtual void clearBuffer() = 0;

#if FEATURE_AGENT_DEBUG
    /**
     * \brief Holds the given keys as if physically pressed for holdMs.
     * \param keys Keys to press together.
     * \param count Number of entries in keys.
     * \param holdMs Hold time in milliseconds.
     * \return false if a previous injection is still active or a key is invalid.
     */
    virtual bool debugPress(const Key* keys, uint8_t count, uint32_t holdMs) {
        (void)keys;
        (void)count;
        (void)holdMs;
        return false;
    }

    /**
     * \brief Returns whether an injected press is held or its release is
     *        not yet processed by the driver.
     */
    virtual bool debugInjectActive() const { return false; }

    /**
     * \brief Allows or refuses injected presses; debugPress() returns false
     *        while they are refused. A press held already goes on.
     */
    virtual void debugAllowInject(bool allowed) { (void)allowed; }
#endif
};

// Factory function to get keypad instance
IKeypad* getKeypadInstance();

} // namespace cdc::hal
