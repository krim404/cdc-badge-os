#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

namespace cdc::ui {

/**
 * \brief One key of an external keyboard as the views see it: a character or
 *        an editing or navigation key, after the keyboard layout was applied.
 */
struct KeyboardEvent {
    enum class Kind : uint8_t {
        TEXT,       ///< One character in `text`
        ENTER,
        ESCAPE,     ///< Short Escape
        CANCEL,     ///< Long Escape: the system cancel, like a long N
        BACKSPACE,
        DELETE,
        LEFT,
        RIGHT,
        UP,
        DOWN,
        HOME,
        END,
    };

    /// Longest UTF-8 character plus its terminator.
    static constexpr uint8_t TEXT_SIZE = 5;

    Kind kind = Kind::TEXT;
    bool shift = false;             ///< Shift was held
    char text[TEXT_SIZE] = {};      ///< UTF-8 character of a TEXT event, NUL-terminated
};

/// Keypad keys (hal::Key values) the keyboard stands in for.
namespace keypad_key {
constexpr char YES = 'Y';
constexpr char NO = 'N';
constexpr char UP = '2';
constexpr char DOWN = '8';
constexpr char LEFT = '4';
constexpr char RIGHT = '6';
}  // namespace keypad_key

/**
 * \brief Keypad key a keyboard event stands for in a view that does not take
 *        keyboard events: a digit for itself, Enter for Y, Escape and
 *        Backspace for N, the arrows for the navigation keys 2, 8, 4 and 6.
 * \return The keypad key, or 0 for an event without a keypad equivalent.
 */
inline char keypadKeyFor(const KeyboardEvent& ev) {
    using Kind = KeyboardEvent::Kind;
    switch (ev.kind) {
        case Kind::TEXT:
            return (ev.text[0] >= '0' && ev.text[0] <= '9' && ev.text[1] == '\0') ? ev.text[0] : 0;
        case Kind::ENTER:     return keypad_key::YES;
        case Kind::ESCAPE:
        case Kind::CANCEL:
        case Kind::BACKSPACE: return keypad_key::NO;
        case Kind::UP:        return keypad_key::UP;
        case Kind::DOWN:      return keypad_key::DOWN;
        case Kind::LEFT:      return keypad_key::LEFT;
        case Kind::RIGHT:     return keypad_key::RIGHT;
        default:              return 0;
    }
}

/**
 * \brief Hand-over of external keyboard input to the main task.
 *
 * A keyboard driver posts events from any task (the NimBLE host task); the
 * main task takes them in order and dispatches them through the view stack.
 * The connected flag tells text views to offer their keyboard editor.
 */
class KeyboardInput {
public:
    /// Events kept until the main task takes them; further ones are dropped.
    static constexpr uint8_t QUEUE_DEPTH = 32;

    static KeyboardInput& instance();

    /**
     * \brief Queues an event. Any task.
     * \return false if the queue is full and the event was dropped.
     */
    bool post(const KeyboardEvent& ev);

    /**
     * \brief Takes the oldest queued event. Main task.
     * \return false if none is queued.
     */
    bool take(KeyboardEvent* ev);

    /// \brief Drops every queued event.
    void clear();

    /// \brief Sets whether a keyboard is connected and delivers keys. Any task.
    void setConnected(bool connected) { connected_.store(connected); }

    /// \brief Whether a keyboard is connected and delivers keys.
    bool isConnected() const { return connected_.load(); }

private:
    KeyboardInput() = default;

    std::mutex mutex_;
    KeyboardEvent queue_[QUEUE_DEPTH];
    uint8_t head_ = 0;
    uint8_t count_ = 0;
    std::atomic<bool> connected_{false};
};

} // namespace cdc::ui
