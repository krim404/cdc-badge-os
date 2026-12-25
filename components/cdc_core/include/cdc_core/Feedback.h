#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "cdc_core/FeedbackQueue.h"
#include "cdc_core/feature_flags.h"

namespace cdc::core {

#if FEATURE_AGENT_DEBUG
/** \brief Life of one report, for the agent trace `DBG TOASTS`. No secrets. */
struct FeedbackTraceEntry {
    enum class State : uint8_t {
        QUEUED,      // waits for display
        TAKEN,       // handed to the main task
        DRAWN,       // drawn into the framebuffer
        REFRESHED,   // the panel refresh that shows it completed
        DONE,        // shown for its full duration
        COALESCED,   // merged into report refSeq
        DROPPED,     // dropped (info overflow)
        SUMMARIZED,  // part of the summary refSeq
        SILENT,      // within a host session, not shown (seq 0)
    };

    static constexpr size_t kTaskMax = 12;

    uint32_t seq;
    uint8_t service;
    uint8_t op;
    uint8_t result;
    int8_t remaining;
    bool critical;
    bool beforeRestart;
    State state;
    uint32_t refSeq;
    char task[kTaskMax];
    uint32_t reportMs;
    uint32_t takenMs;
    uint32_t drawnMs;
    uint32_t refreshedMs;
    uint32_t doneMs;
};
#endif

/**
 * \brief Process-wide feedback queue behind feedback_report.h.
 *
 * Reports come from any task on either core (CCID worker, fido2 task, NimBLE
 * host, plugin task, main task). post() holds a mutex for a bounded queue
 * update only and never waits for the UI. The main task takes one report at
 * a time, shows it and reports drawn(), refreshed() and done(). Critical
 * reports also go to a record in RTC memory until done(), so a software
 * reset or crash before they were shown in full does not lose them: the
 * next boot queues them again, marked as from before the restart.
 */
class Feedback : private FeedbackQueue::Observer {
public:
#if FEATURE_AGENT_DEBUG
    static constexpr size_t kTraceMax = 32;
#endif

    static Feedback& instance();

    /** \brief Queues a report. Safe from any task. */
    void post(const FeedbackItem& item);

    /**
     * \brief Queues a report the host session of its service lets through
     *        (FeedbackSession::shows()); the others reach only the agent
     *        trace. Safe from any task.
     */
    void postSession(const FeedbackItem& item);

    /** \brief Main task: the next report due for display. */
    bool take(FeedbackItem* out);

    /** \brief Whether a report waits in the queue, due or not yet due. */
    bool waiting();

    /** \brief Main task: report \p seq was drawn into the framebuffer. */
    void drawn(uint32_t seq);

    /** \brief Main task: the panel refresh that shows report \p seq completed. */
    void refreshed(uint32_t seq);

    /** \brief Main task: \p item was shown for its full duration. */
    void done(const FeedbackItem& item);

    /** \brief Drops the critical reports kept for the next start. */
    void discardStored();

    /** \brief MSC write activity. */
    MscWriteIndicator& mscWrites() { return msc_; }

    /**
     * \brief Records the USB enumeration state. The change to enumerated
     *        ends every host session.
     * \return true on the change to enumerated.
     */
    bool setUsbData(bool enumerated);

    /** \brief Whether a USB host has the badge enumerated. */
    bool usbData() const { return usbData_.load(); }

#if FEATURE_AGENT_DEBUG
    /**
     * \brief Copies the trace, oldest entry first.
     * \param out Destination, kTraceMax entries.
     * \return Number of entries copied.
     */
    size_t trace(FeedbackTraceEntry* out);

    /** \brief Critical reports the RTC record could not keep (oldest overwritten). */
    uint32_t rtcLost();

    /** \brief Successes not shown because they were within a host session. */
    uint32_t silent();
#endif

private:
    Feedback();

    void postLocked(const FeedbackItem& item, uint32_t nowMs);

    void queued(const FeedbackItem& item) override;
    void coalesced(uint32_t seq, uint32_t intoSeq) override;
    void dropped(uint32_t seq, FeedbackQueue::DropReason reason) override;
    void summarized(uint32_t seq, uint32_t summarySeq) override;

#if FEATURE_AGENT_DEBUG
    FeedbackTraceEntry* traceFind(uint32_t seq);
    FeedbackTraceEntry& traceAdd(const FeedbackItem& item, uint32_t nowMs);
    void traceMark(uint32_t seq, FeedbackTraceEntry::State state, uint32_t refSeq);

    FeedbackTraceEntry trace_[kTraceMax] = {};
    size_t traceNext_ = 0;
    size_t traceCount_ = 0;
    uint32_t silent_ = 0;
#endif

    std::atomic<bool> usbData_{false};
    std::mutex mutex_;
    FeedbackQueue queue_;
    MscWriteIndicator msc_;
    FeedbackSession sessions_[FEEDBACK_SVC_COUNT];
};

} // namespace cdc::core
