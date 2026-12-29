/*
 * Touch confirmation: a worker task asks the badge user to confirm an
 * operation with a key press and waits for the answer; the main task shows
 * the prompt (TouchPrompt.h) and reports the answer.
 *
 * The smart-card applets use it for the PIV touch policy and the OpenPGP
 * user interaction flag (UIF). The CCID worker waits from inside a command
 * while the CCID driver keeps the host waiting with time extension requests.
 * The wait gives up on timeout and whenever the abort hook asks for it, so the
 * worker never waits for a main task that is itself waiting for a lock the
 * worker holds.
 *
 * Every applet owns one instance; a confirmed touch caches only within it.
 */

#pragma once
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace cdc::ui {

class TouchConfirm {
public:
    // A prompt not answered within this time refuses the operation, unless the caller sets its own.
    static constexpr int64_t kTimeoutMs = 15000;
    // Cached policies: a touch covers later operations of the same key within this time.
    static constexpr int64_t kCacheMs = 15000;
    // How often the waiting worker checks the abort hook and the timeout.
    static constexpr int64_t kPollMs = 100;

    using NowMsFn = int64_t (*)();
    // True when the waiting worker must give up.
    using AbortFn = bool (*)();

    TouchConfirm(NowMsFn nowMs, AbortFn abort) : nowMs_(nowMs), abort_(abort) {}

    /**
     * \brief A prompt for the main task: what to confirm and its id.
     *        `reason` and `keyRef` are defined by the applet that asks.
     */
    struct Request {
        uint32_t id;
        uint8_t reason;
        uint8_t keyRef;
    };

    /**
     * \brief Worker: asks for a touch and waits for the answer.
     * \param cached A touch confirmed for the same `keyRef` with `cached` set
     *        less than kCacheMs ago answers without a prompt.
     * \param timeoutMs Time the user has to answer.
     * \return true when the user confirmed.
     */
    bool confirm(uint8_t reason, uint8_t keyRef, bool cached, int64_t timeoutMs = kTimeoutMs);

    /** \brief Any task: ends the cache window of the last touch (badge lock). */
    void forgetTouch();

    /** \brief Main task: the waiting request not shown yet. False when none. */
    bool takeRequest(Request* out);

    /** \brief Main task: true while the request `id` is still waited for. */
    bool isWaiting(uint32_t id) const;
    /** \brief Any task: true while a worker waits for a touch. */
    bool waiting() const;

    /** \brief Main task: the user's answer; ignored once `id` no longer waits. */
    void answer(uint32_t id, bool confirmed);

private:
    enum class State : uint8_t { IDLE, WAITING, CONFIRMED, DECLINED };

    NowMsFn nowMs_;
    AbortFn abort_;
    mutable std::mutex mutex_;
    std::condition_variable answered_;
    State state_ = State::IDLE;
    bool shown_ = false;
    Request request_ = {};
    bool touched_ = false;
    uint8_t lastTouchKey_ = 0;
    int64_t lastTouchMs_ = 0;
};

} // namespace cdc::ui
