#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace cdc::core {

/** \brief Request state of one HostOperation source. */
struct HostOperationSlot {
    std::atomic<bool> running{false};
    std::atomic<uint32_t> startMs{0};
};

/**
 * \brief Host requests that worker tasks execute, for the inactivity auto-lock.
 *
 * Each source runs one request at a time: the CCID worker one CCID message,
 * the FIDO2 task one CTAPHID message. An auto-lock that falls due while a
 * request runs waits until that request has ended. A request that begins
 * after the due time does not hold the lock, so host requests never extend
 * the unlocked time beyond the request already running.
 *
 * begin() and end() run on the task of the source; runningSince() is safe
 * from any task. Times are monotonic milliseconds that may wrap.
 */
class HostOperation {
public:
    /** \brief Task that executes host requests. */
    enum class Source : uint8_t { Ccid, Fido2, Count };

    /**
     * \brief Marks the start of a request.
     * \param source Executing task.
     * \param nowMs Current monotonic time in milliseconds.
     */
    static void begin(Source source, uint32_t nowMs) {
        HostOperationSlot& slot = slots_[index(source)];
        slot.startMs.store(nowMs);
        slot.running.store(true);
    }

    /** \brief Marks the end of the request of \p source. */
    static void end(Source source) { slots_[index(source)].running.store(false); }

    /**
     * \brief Returns whether a request that began at or before \p dueMs is
     *        still running.
     * \param dueMs Time the auto-lock fell due.
     */
    static bool runningSince(uint32_t dueMs) {
        for (const HostOperationSlot& slot : slots_) {
            if (slot.running.load() && static_cast<int32_t>(slot.startMs.load() - dueMs) <= 0) {
                return true;
            }
        }
        return false;
    }

private:
    static constexpr size_t index(Source source) { return static_cast<size_t>(source); }

    static inline HostOperationSlot slots_[static_cast<size_t>(Source::Count)];
};

} // namespace cdc::core
