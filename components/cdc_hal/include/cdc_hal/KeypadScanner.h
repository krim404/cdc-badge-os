#pragma once

#include "cdc_hal/IKeypad.h"
#include <cstdint>

namespace cdc::hal {

/** \brief Number of keys; each key has its own expander input (P0.0 to P1.3). */
inline constexpr uint8_t KEYPAD_KEY_COUNT = 12;

/** \brief Mask of the key bits, active high. */
inline constexpr uint16_t KEYPAD_KEY_MASK = (1u << KEYPAD_KEY_COUNT) - 1;

/** \brief Key wired to each expander input bit. */
inline constexpr Key KEYPAD_KEY_AT_BIT[KEYPAD_KEY_COUNT] = {
    Key::KEY_0, Key::KEY_1, Key::KEY_2, Key::KEY_3, Key::KEY_4, Key::KEY_5,
    Key::KEY_6, Key::KEY_7, Key::KEY_8, Key::KEY_9, Key::KEY_YES, Key::KEY_NO,
};

/**
 * \brief Returns the input bit of a key.
 * \param key Key to look up.
 * \return Active-high bit of the key, 0 for `KEY_NONE`.
 */
constexpr uint16_t keypadBit(Key key) {
    for (uint8_t i = 0; i < KEYPAD_KEY_COUNT; ++i) {
        if (KEYPAD_KEY_AT_BIT[i] == key) return static_cast<uint16_t>(1u << i);
    }
    return 0;
}

/**
 * \brief Returns the key held alone.
 * \param pressed Held keys, active high.
 * \return The key when exactly one key is held, `KEY_NONE` otherwise.
 */
constexpr Key keypadKeyAlone(uint16_t pressed) {
    for (uint8_t i = 0; i < KEYPAD_KEY_COUNT; ++i) {
        if (pressed == (1u << i)) return KEYPAD_KEY_AT_BIT[i];
    }
    return Key::KEY_NONE;
}

/** \brief Reserved rescue chord: N and Y held together. */
inline constexpr uint16_t KEYPAD_RESCUE_CHORD = keypadBit(Key::KEY_NO) | keypadBit(Key::KEY_YES);

/**
 * Key event state machine of the keypad, fed with one sample of the held keys
 * per scan. Free of driver and RTOS types.
 *
 * - A single key queues its short press at key-down. N and Y wait for the next
 *   scan, so that the rescue chord can claim them, and are queued at the next
 *   scan that still sees them alone or at their release. With deferShortPress
 *   (taken at key-down) the short press is queued at the release instead, and
 *   not at all once the long press fired.
 * - While long press is enabled, N always behaves as deferred and never
 *   repeats: its long press is the system cancel, so a held N yields only the
 *   long press and a short N only its short press.
 * - A key held alone repeats its short press (repeatPeriodMs > 0) or fires the
 *   long press once.
 * - Two or more keys queue nothing and end the repeat and long press of the
 *   tracked key. Moving from one key to another releases the first and presses
 *   the second.
 * - N and Y alone together fire the rescue chord once, drop the pending short
 *   press of N or Y and suppress every key event until all keys are released.
 *
 * The sink receives the events:
 *   press(Key)           queue a short press
 *   edge(Key, bool down) key-down and release of the tracked key
 *   longPress(Key)       long press
 *   panicChord()         rescue chord
 */
class KeypadScanner {
public:
    /** \brief Behaviour settings read at every scan. */
    struct Config {
        bool deferShortPress = false;  ///< short press on release, dropped after a long press
        bool longPressEnabled = false;
        uint32_t longPressMs = 0;
        uint16_t repeatInitialMs = 0;  ///< delay before the first repeat
        uint16_t repeatPeriodMs = 0;   ///< 0 disables repeat
    };

    /**
     * \brief Processes one scan.
     * \param pressed Held keys, active high; bits outside KEYPAD_KEY_MASK are ignored.
     * \param nowMs Scan time in milliseconds.
     * \param cfg Current settings.
     * \param sink Event receiver.
     */
    template <typename Sink>
    void sample(uint16_t pressed, uint32_t nowMs, const Config& cfg, Sink& sink) {
        pressed &= KEYPAD_KEY_MASK;
        if (pressed == held_) {
            if (trackedAlone()) {
                queuePendingPress(sink);
                hold(nowMs, cfg, sink);
            }
            return;
        }

        if (pressed == 0) {
            endKey(true, sink);
            blocked_ = false;
            chordFired_ = false;
            held_ = 0;
            return;
        }
        held_ = pressed;

        const Key key = keypadKeyAlone(pressed);
        if (key == Key::KEY_NONE) {
            holdDone_ = true;
            if (pressed == KEYPAD_RESCUE_CHORD) {
                endKey(false, sink);
                blocked_ = true;
                if (!chordFired_) {
                    chordFired_ = true;
                    sink.panicChord();
                }
            }
            return;
        }

        if (blocked_) return;
        if (key == key_) {
            queuePendingPress(sink);
            return;
        }
        endKey(true, sink);
        startKey(key, nowMs, cfg, sink);
    }

    /**
     * \brief Drops the tracked key without its short press and suppresses every
     *        key event until all keys are released. The next scan is compared
     *        against an unknown state.
     * \param sink Event receiver.
     */
    template <typename Sink>
    void ignoreHeldKeys(Sink& sink) {
        endKey(false, sink);
        blocked_ = true;
        held_ = HELD_UNKNOWN;
    }

    /** \return `true` while the last scan saw a key down or no scan followed ignoreHeldKeys().
     *          Turns `false` only after the sink got the short press of the release. */
    bool anyHeld() const { return held_ != 0; }

private:
    static constexpr uint16_t HELD_UNKNOWN = 0xFFFF;

    bool trackedAlone() const { return key_ != Key::KEY_NONE && held_ == keypadBit(key_); }

    static bool isSystemCancel(Key key, const Config& cfg) { return key == Key::KEY_NO && cfg.longPressEnabled; }

    template <typename Sink>
    void startKey(Key key, uint32_t nowMs, const Config& cfg, Sink& sink) {
        key_ = key;
        startMs_ = nowMs;
        lastRepeatMs_ = nowMs;
        holdDone_ = false;
        onRelease_ = cfg.deferShortPress || isSystemCancel(key, cfg);
        pressPending_ = onRelease_ || (keypadBit(key) & KEYPAD_RESCUE_CHORD) != 0;
        if (!pressPending_) sink.press(key);
        sink.edge(key, true);
    }

    template <typename Sink>
    void queuePendingPress(Sink& sink) {
        if (pressPending_ && !onRelease_) {
            pressPending_ = false;
            sink.press(key_);
        }
    }

    template <typename Sink>
    void hold(uint32_t nowMs, const Config& cfg, Sink& sink) {
        if (holdDone_) return;
        const uint32_t heldMs = nowMs - startMs_;
        if (cfg.repeatPeriodMs > 0 && !isSystemCancel(key_, cfg)) {
            if (heldMs >= cfg.repeatInitialMs && nowMs - lastRepeatMs_ >= cfg.repeatPeriodMs) {
                lastRepeatMs_ = nowMs;
                sink.press(key_);
            }
        } else if (cfg.longPressEnabled && heldMs >= cfg.longPressMs) {
            holdDone_ = true;
            pressPending_ = false;
            sink.longPress(key_);
        }
    }

    template <typename Sink>
    void endKey(bool queuePress, Sink& sink) {
        if (key_ == Key::KEY_NONE) return;
        if (queuePress && pressPending_) sink.press(key_);
        sink.edge(key_, false);
        key_ = Key::KEY_NONE;
        pressPending_ = false;
    }

    uint16_t held_ = 0;          ///< keys down at the last scan, active high
    bool blocked_ = false;       ///< no key events until all keys are released
    bool chordFired_ = false;    ///< rescue chord fired since all keys were last released
    Key key_ = Key::KEY_NONE;    ///< single key being tracked
    uint32_t startMs_ = 0;
    uint32_t lastRepeatMs_ = 0;
    bool pressPending_ = false;  ///< short press of key_ not queued yet
    bool onRelease_ = false;     ///< pending short press waits for the release
    bool holdDone_ = false;      ///< long press fired or a chord ended repeat and long press
};

} // namespace cdc::hal
