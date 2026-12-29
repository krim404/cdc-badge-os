/**
 * \file TriggerCore.h
 * \brief Hardware-free parts of the plugin triggers (PluginTrigger.h): the
 *        manifest entries, the choice of the owners, the limit of the locked
 *        badge, the frames of the UART trigger and the pulses of the GPIO
 *        trigger.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace cdc::plugin_manager {

/// Time a frame or a pin event waits for the start of its plugin.
inline constexpr uint32_t TRIGGER_LIFETIME_MS = 2 * 60 * 1000;

/// Manifest entry `uart_trigger`: a device that sends framed data without
/// being asked. A frame is one of the bytes `heads`, a 16-bit length (high
/// byte first) and that many data bytes, sent 8N1.
struct UartTriggerSpec {
    static constexpr uint32_t BAUD_MIN  = 9600;
    static constexpr uint32_t BAUD_MAX  = 115200;
    static constexpr size_t   HEADS_MAX = 4;

    uint8_t              rx_pin = 0;
    uint32_t             baud   = 0;
    std::vector<uint8_t> heads;

    bool operator==(const UartTriggerSpec& o) const
    {
        return rx_pin == o.rx_pin && baud == o.baud && heads == o.heads;
    }
};

/// Manifest entry `gpio_trigger`: a button, motion sensor or similar on a pin.
struct GpioTriggerSpec {
    enum class Pull : uint8_t { None, Up, Down };
    static constexpr uint16_t DEBOUNCE_DEFAULT_MS = 20;
    static constexpr uint16_t DEBOUNCE_MAX_MS     = 1000;

    uint8_t  pin         = 0;
    bool     rising      = false;  ///< the edge that starts the plugin; it leads to the active level
    Pull     pull        = Pull::None;
    uint16_t debounce_ms = DEBOUNCE_DEFAULT_MS;

    bool operator==(const GpioTriggerSpec& o) const
    {
        return pin == o.pin && rising == o.rising && pull == o.pull && debounce_ms == o.debounce_ms;
    }
};

/// An installed plugin that declares a trigger.
struct TriggerCandidate {
    std::string                    id;
    bool                           confirmed = false;  ///< permissions confirmed for the files on disk
    bool                           enabled   = false;  ///< switch in the plugin menu
    std::optional<UartTriggerSpec> uart;
    std::optional<GpioTriggerSpec> gpio;
};

/// Index of the plugin that gets the UART trigger: the first one that
/// declares it, that the user allowed and left switched on, or -1.
inline int uartTriggerOwner(const std::vector<TriggerCandidate>& candidates)
{
    const auto it = std::find_if(candidates.begin(), candidates.end(), [](const TriggerCandidate& c) {
        return c.uart && c.confirmed && c.enabled;
    });
    return it == candidates.end() ? -1 : static_cast<int>(it - candidates.begin());
}

/// As uartTriggerOwner() for the GPIO trigger. A pin the owner of the UART
/// trigger receives on is no pin for it.
inline int gpioTriggerOwner(const std::vector<TriggerCandidate>& candidates)
{
    const int uart = uartTriggerOwner(candidates);
    const auto it = std::find_if(candidates.begin(), candidates.end(), [&](const TriggerCandidate& c) {
        return c.gpio && c.confirmed && c.enabled &&
               (uart < 0 || candidates[uart].uart->rx_pin != c.gpio->pin);
    });
    return it == candidates.end() ? -1 : static_cast<int>(it - candidates.begin());
}

/**
 * \brief Limit of what a trigger may do to a locked badge: after LIMIT events
 *        without an unlock it rests until the next unlock.
 */
class TriggerLimit {
public:
    static constexpr uint8_t LIMIT = 3;

    /// Bytes woke the badge, or a frame or pin event keeps the locked badge awake.
    void noteEvent() { if (!reached()) ++events_; }
    /// A pin woke the badge but nothing followed.
    void noteSilentWake() { if (!reached()) ++silent_; }
    /// The timer woke the badge: silent wakeups count only in a row.
    void noteTimerWake() { if (!reached()) silent_ = 0; }
    /// The badge is unlocked.
    void reset() { events_ = silent_ = 0; }

    [[nodiscard]] bool reached() const { return events_ >= LIMIT || silent_ >= LIMIT; }

private:
    uint8_t events_ = 0;
    uint8_t silent_ = 0;
};

/// Length and hash of a frame, enough to recognise it without its content.
struct UartFrameId {
    size_t   size = 0;
    uint32_t hash = HASH_START;

    void add(uint8_t b)
    {
        ++size;
        hash = (hash ^ b) * HASH_PRIME;  // FNV-1a
    }
    bool operator==(const UartFrameId& o) const { return size == o.size && hash == o.hash; }

private:
    static constexpr uint32_t HASH_START = 2166136261u;
    static constexpr uint32_t HASH_PRIME = 16777619u;
};

/**
 * \brief The frame its plugin took or the user dismissed last. The same code
 *        still in front of a scanner is no new one.
 */
class UartLastFrame {
public:
    /// Time without the frame after which it counts as a new one: longer than
    /// the time after which a scanner repeats a code.
    static constexpr uint32_t AWAY_MS = 2000;

    void set(const UartFrameId& id, uint32_t seen_ms)
    {
        id_ = id;
        seen_ms_ = seen_ms;
    }
    void forget() { id_.reset(); }

    /// True when `id` is that frame and was not away since; it is seen at `now_ms`.
    bool repeats(const UartFrameId& id, uint32_t now_ms)
    {
        if (!id_ || !(*id_ == id) || now_ms - seen_ms_ >= AWAY_MS) return false;
        seen_ms_ = now_ms;
        return true;
    }

    /// The port changed hands, which can cost one repeat.
    void portReopened(uint32_t now_ms)
    {
        if (id_ && now_ms - seen_ms_ < 2 * AWAY_MS) seen_ms_ = now_ms;
    }

private:
    std::optional<UartFrameId> id_;
    uint32_t                   seen_ms_ = 0;
};

/**
 * \brief Finds the frames in a byte stream. Silence counts from the first poll
 *        without bytes, so a late poll never looks like a pause on the line.
 */
class UartFrameReader {
public:
    static constexpr size_t   HEADER_BYTES = 3;
    /// Digits of the largest QR code (version 40, level L).
    static constexpr size_t   DATA_MAX   = 7089;
    static constexpr size_t   FRAME_MAX  = HEADER_BYTES + DATA_MAX;
    /// Silence that ends a broken frame.
    static constexpr uint32_t SILENCE_MS = 100;

    enum class Step : uint8_t {
        Outside,   ///< the byte belongs to no frame; bytes taken before it are void
        Inside,
        Complete,  ///< last byte of a frame
    };

    void setHeads(std::vector<uint8_t> heads) { heads_ = std::move(heads); }

    /// The next byte starts a frame, or with `skip` the first one after a silence.
    void restart(bool skip)
    {
        id_       = {};
        skipping_ = skip;
        quiet_    = false;
    }

    Step push(uint8_t b)
    {
        quiet_ = false;
        if (skipping_) return Step::Outside;
        if (id_.size == 0 && std::find(heads_.begin(), heads_.end(), b) == heads_.end()) {
            restart(true);
            return Step::Outside;
        }
        id_.add(b);
        if (id_.size == 2) data_ = static_cast<size_t>(b) << 8;
        if (id_.size == HEADER_BYTES) {
            data_ |= b;
            if (data_ == 0 || data_ > DATA_MAX) {
                restart(true);
                return Step::Outside;
            }
        }
        if (id_.size <= HEADER_BYTES || id_.size < HEADER_BYTES + data_) return Step::Inside;
        last_ = std::exchange(id_, {});
        return Step::Complete;
    }

    /// A poll without bytes. \return true when a silence ended the frame in progress.
    bool quiet(uint32_t now_ms)
    {
        if (!quiet_) {
            quiet_ = true;
            quiet_since_ms_ = now_ms;
            return false;
        }
        if (now_ms - quiet_since_ms_ < SILENCE_MS) return false;
        id_       = {};
        skipping_ = false;
        return true;
    }

    /// The frame push() completed last.
    [[nodiscard]] const UartFrameId& last() const { return last_; }

private:
    std::vector<uint8_t> heads_;
    UartFrameId          id_;    // of the frame in progress
    UartFrameId          last_;
    size_t               data_ = 0;
    uint32_t             quiet_since_ms_ = 0;
    bool                 quiet_    = false;
    bool                 skipping_ = false;
};

/**
 * \brief Keeps the newest complete frame until it is read, dropped or
 *        TRIGGER_LIFETIME_MS old. Not thread-safe.
 */
class UartTriggerMailbox {
public:
    /// Bytes of the storage setStorage() takes: the waiting frame and the one being received.
    static constexpr size_t STORAGE_BYTES = 2 * UartFrameReader::FRAME_MAX;

    enum class Fed : uint8_t {
        Nothing,
        Frame,   ///< a new frame waits
        Repeat,  ///< the waiting frame was received again, its age stays
    };

    /// Wipes and forgets everything, lets go of the storage and sets the bytes
    /// a frame starts with.
    void reset(const std::vector<uint8_t>& heads)
    {
        discard();
        last_.forget();
        waiting_ = receiving_ = nullptr;
        reader_.setHeads(heads);
        taken_reader_.setHeads(heads);
        taken_reader_.restart(false);
    }

    /// Sets the storage of STORAGE_BYTES bytes; without one no frame is kept.
    void setStorage(uint8_t* storage)
    {
        waiting_   = storage;
        receiving_ = storage + UartFrameReader::FRAME_MAX;
    }

    /// The port is open again.
    void portOpened(uint32_t now_ms)
    {
        dropPartial();
        reader_.restart(false);
        last_.portReopened(now_ms);
    }

    /// Drops the frame in progress and every byte up to the next silence.
    void skipUntilSilence()
    {
        dropPartial();
        reader_.restart(true);
    }

    /// Takes the bytes of one poll at `now_ms`; no bytes when the line was quiet.
    Fed feed(const uint8_t* bytes, size_t len, uint32_t now_ms)
    {
        if (!receiving_) return Fed::Nothing;
        if (len == 0) {
            if (reader_.quiet(now_ms)) dropPartial();
            return Fed::Nothing;
        }
        Fed result = Fed::Nothing;
        for (size_t i = 0; i < len; ++i) {
            const auto step = reader_.push(bytes[i]);
            if (step == UartFrameReader::Step::Outside) {
                dropPartial();
                continue;
            }
            receiving_[received_++] = bytes[i];
            if (step != UartFrameReader::Step::Complete) continue;
            const Fed fed = complete(now_ms);
            if (result != Fed::Frame) result = fed;
        }
        return result;
    }

    /// The owner read these bytes from its UART, from here or from the line;
    /// no bytes when the line was quiet.
    void noteTaken(const uint8_t* bytes, size_t len, uint32_t now_ms)
    {
        if (len == 0) taken_reader_.quiet(now_ms);
        for (size_t i = 0; i < len; ++i) {
            if (taken_reader_.push(bytes[i]) == UartFrameReader::Step::Complete) {
                last_.set(taken_reader_.last(), now_ms);
            }
        }
    }

    /// Unread bytes of the waiting frame.
    [[nodiscard]] size_t available() const { return id_.size - read_; }
    /// Whole length of the waiting frame, header included.
    [[nodiscard]] size_t frameBytes() const { return id_.size; }

    /// Moves up to `len` bytes of the waiting frame to `out`; the frame is
    /// wiped with its last byte.
    size_t read(uint8_t* out, size_t len)
    {
        const size_t n = std::min(len, available());
        if (n == 0) return 0;
        std::memcpy(out, waiting_ + read_, n);
        read_ += n;
        if (available() == 0) discardWaiting();
        return n;
    }

    /// Drops a waiting frame that is TRIGGER_LIFETIME_MS old.
    void expire(uint32_t now_ms)
    {
        if (id_.size && now_ms - arrived_ms_ >= TRIGGER_LIFETIME_MS) discardWaiting();
    }

    /// Wipes the waiting frame and the one in progress.
    void discard()
    {
        discardWaiting();
        dropPartial();
        reader_.restart(true);
    }

private:
    static void wipe(uint8_t* p, size_t n)
    {
        for (volatile uint8_t* v = p; n > 0; --n) *v++ = 0;
    }

    void dropPartial()
    {
        wipe(receiving_, received_);
        received_ = 0;
    }

    void discardWaiting()
    {
        if (id_.size == 0) return;
        wipe(waiting_, id_.size);
        last_.set(id_, seen_ms_);
        id_   = {};
        read_ = 0;
    }

    Fed complete(uint32_t now_ms)
    {
        const UartFrameId id = reader_.last();
        if (read_ == 0 && id_ == id && std::memcmp(waiting_, receiving_, id.size) == 0) {
            seen_ms_ = now_ms;
            dropPartial();
            return Fed::Repeat;
        }
        if (last_.repeats(id, now_ms)) {
            dropPartial();
            return Fed::Nothing;
        }
        if (id_.size) discardWaiting();
        std::swap(waiting_, receiving_);
        id_         = id;
        received_   = 0;
        arrived_ms_ = seen_ms_ = now_ms;
        return Fed::Frame;
    }

    uint8_t*        waiting_   = nullptr;
    uint8_t*        receiving_ = nullptr;
    UartFrameReader reader_;
    UartFrameReader taken_reader_;
    UartLastFrame   last_;
    UartFrameId     id_;             // of the waiting frame, size 0 for none
    size_t          read_     = 0;   // of the waiting frame
    size_t          received_ = 0;   // of the frame in progress
    uint32_t        arrived_ms_ = 0;
    uint32_t        seen_ms_    = 0;
};

/**
 * \brief Finds the pulses of a GPIO trigger: an active level that lasts at
 *        least the debounce time, once per pulse. The pin interrupt reports
 *        edges, a slower poll the level. Not thread-safe.
 */
class GpioPulseDetector {
public:
    /// Edges taken between two polls.
    static constexpr uint8_t EDGES_MAX = 16;

    /// Starts over. A level that is active already belongs to no pulse.
    void begin(bool active, uint16_t debounce_ms)
    {
        debounce_us_ = debounce_ms * 1000;
        active_ = reported_ = active;
        due_    = false;
        edges_  = 0;
    }

    /// An edge led to this level. \return false when the interrupt should
    /// stay off until the next poll.
    bool edge(bool active, int64_t now_us)
    {
        update(active, now_us);
        return ++edges_ < EDGES_MAX;
    }

    /// \return true once per pulse.
    bool poll(bool active, int64_t now_us)
    {
        update(active, now_us);
        if (active_) report(now_us);
        edges_ = 0;
        return std::exchange(due_, false);
    }

    [[nodiscard]] bool active() const { return active_; }

private:
    void update(bool active, int64_t now_us)
    {
        if (active == active_) return;
        if (active) {
            since_us_ = now_us;
            reported_ = false;
        } else {
            report(now_us);
        }
        active_ = active;
    }

    void report(int64_t now_us)
    {
        if (reported_ || now_us - since_us_ < debounce_us_) return;
        due_ = reported_ = true;
    }

    int64_t  since_us_    = 0;
    int32_t  debounce_us_ = 0;
    uint8_t  edges_       = 0;
    bool     active_      = false;
    bool     reported_    = false;
    bool     due_         = false;
};

}  // namespace cdc::plugin_manager
