#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "cdc_core/feedback_report.h"

namespace cdc::core {

/** \brief One reported outcome (see feedback_report.h). */
struct FeedbackItem {
    static constexpr size_t kDetailMax = 24;

    feedback_service_t service = FEEDBACK_SVC_BADGE;
    feedback_op_t op = FEEDBACK_OP_SIGN;
    feedback_result_t result = FEEDBACK_OK;
    int8_t remaining = FEEDBACK_REMAINING_UNKNOWN;
    char detail[kDetailMax] = {};
    // Reported before the last restart and restored from RTC memory.
    bool beforeRestart = false;
    // Sequence number of the report; a summary carries its first member's.
    uint32_t seq = 0;
    // Highest sequence number this item stands for (its own or a summary's last member).
    uint32_t lastSeq = 0;
    // Time the report arrived.
    uint32_t firstMs = 0;
    // Critical reports collapsed into this summary item; 0 for a single report.
    uint16_t summaryCount = 0;
    // Services of a summary, bit (1 << feedback_service_t).
    uint16_t summaryServices = 0;

    /** \brief Builds an item; \p detail is truncated, NULL for none. */
    static FeedbackItem make(feedback_service_t service, feedback_op_t op, feedback_result_t result,
                             int remaining, const char* detail) {
        FeedbackItem item;
        item.service = service;
        item.op = op;
        item.result = result;
        item.remaining = static_cast<int8_t>(remaining);
        if (detail) {
            strncpy(item.detail, detail, kDetailMax - 1);
        }
        return item;
    }

    /** \brief Same service and detail. */
    bool sameSubject(const FeedbackItem& other) const {
        return service == other.service && strcmp(detail, other.detail) == 0;
    }

    /** \brief Same subject, operation, outcome and remaining attempts, neither a summary. */
    bool sameEvent(const FeedbackItem& other) const {
        return sameSubject(other) && op == other.op && result == other.result &&
               remaining == other.remaining && summaryCount == 0 && other.summaryCount == 0 &&
               beforeRestart == other.beforeRestart;
    }

    /** \brief A PIN or credential check that succeeded. */
    bool isVerifyOk() const { return op == FEEDBACK_OP_VERIFY && result == FEEDBACK_OK; }
};

/**
 * \brief Critical reports are never dropped or hidden: private-key use, key
 *        creation, import, export and deletion, PIN or credential changes and
 *        failed checks, resets, backups, received keys, security policy and
 *        credential data changes, lock refusals, shell authentication and a
 *        USB data connection. Everything else (a
 *        successful PIN check of a service, a settings change, a stopped
 *        plugin) is info.
 */
inline bool feedbackIsCritical(const FeedbackItem& item) {
    switch (item.op) {
        case FEEDBACK_OP_VERIFY:
            return item.result != FEEDBACK_OK || item.service == FEEDBACK_SVC_SHELL;
        case FEEDBACK_OP_SETTINGS:
        case FEEDBACK_OP_RUN:
            return false;
        default:
            return true;
    }
}

/**
 * \brief Orders reports for display, one toast at a time.
 *
 * Rules:
 *  - A report becomes due kBurstMs after it arrived, so the reports of one
 *    operation can merge first. A successful PIN check that is an info
 *    report becomes due only kVerifyHoldMs after it arrived, so the
 *    operation it authorizes can still absorb it.
 *  - Critical reports are taken before any info report, oldest first. Info
 *    reports are only taken while no critical report waits.
 *  - A report equal to a waiting one, or to the one taken less than
 *    kRepeatMs ago, merges into it (coalesced).
 *  - A successful PIN check merges with a critical report of the same
 *    service, so a PIN check followed by the signature it authorizes shows
 *    the signature: a critical report absorbs a waiting one of any age, and
 *    a PIN check that follows a waiting critical report merges into it
 *    within kBurstMs.
 *  - An info report replaces a waiting info report of the same service.
 *  - No other report merges with, replaces or drops a critical report.
 *  - More than kCriticalMax waiting critical reports collapse into one
 *    summary that counts them and names their services; further critical
 *    reports join it while it waits. None is lost.
 *  - More than kInfoMax waiting info reports drop the oldest info report.
 *
 * The observer learns the fate of every report. Not thread-safe; Feedback
 * serializes access. Times are monotonic milliseconds that may wrap.
 */
class FeedbackQueue {
public:
    static constexpr uint32_t kBurstMs = 300;
    static constexpr uint32_t kVerifyHoldMs = 2000;
    static constexpr uint32_t kRepeatMs = 1000;
    static constexpr size_t kCriticalMax = 6;
    static constexpr size_t kInfoMax = 3;

    enum class DropReason : uint8_t { INFO_OVERFLOW };

    /** \brief Receives the fate of each report. */
    class Observer {
    public:
        virtual ~Observer() = default;
        /** \brief \p item waits in the queue (a new entry). */
        virtual void queued(const FeedbackItem& item) { (void)item; }
        /** \brief Report \p seq merged into the report \p intoSeq. */
        virtual void coalesced(uint32_t seq, uint32_t intoSeq) { (void)seq; (void)intoSeq; }
        /** \brief Report \p seq was dropped. */
        virtual void dropped(uint32_t seq, DropReason reason) { (void)seq; (void)reason; }
        /** \brief Report \p seq became part of the summary \p summarySeq. */
        virtual void summarized(uint32_t seq, uint32_t summarySeq) { (void)seq; (void)summarySeq; }
    };

    void setObserver(Observer* observer) { observer_ = observer; }

    /**
     * \brief Adds a report and assigns its sequence number.
     * \return The sequence number of the report.
     */
    uint32_t post(FeedbackItem item, uint32_t nowMs) {
        item.seq = ++nextSeq_;
        item.lastSeq = item.seq;
        item.firstMs = nowMs;
        const bool critical = feedbackIsCritical(item);

        if (FeedbackItem* same = findSame(item)) {
            notifyCoalesced(item.seq, same->seq);
            return item.seq;
        }
        if (hasTaken_ && item.sameEvent(taken_) && nowMs - takenMs_ < kRepeatMs) {
            notifyCoalesced(item.seq, taken_.seq);
            return item.seq;
        }
        if (item.isVerifyOk()) {
            for (size_t i = 0; i < criticalCount_; i++) {
                FeedbackItem& waiting = critical_[i];
                if (waiting.sameSubject(item) && nowMs - waiting.firstMs < kBurstMs) {
                    notifyCoalesced(item.seq, waiting.seq);
                    return item.seq;
                }
            }
        }
        if (critical) {
            for (size_t i = 0; i < infoCount_; i++) {
                if (info_[i].isVerifyOk() && info_[i].sameSubject(item)) {
                    notifyCoalesced(info_[i].seq, item.seq);
                    removeAt(info_, infoCount_, i);
                    break;
                }
            }
            addCritical(item);
            return item.seq;
        }
        for (size_t i = 0; i < infoCount_; i++) {
            if (info_[i].sameSubject(item)) {
                notifyCoalesced(info_[i].seq, item.seq);
                removeAt(info_, infoCount_, i);
                break;
            }
        }
        if (infoCount_ == kInfoMax) {
            if (observer_) observer_->dropped(info_[0].seq, DropReason::INFO_OVERFLOW);
            removeAt(info_, infoCount_, 0);
        }
        info_[infoCount_++] = item;
        if (observer_) observer_->queued(item);
        return item.seq;
    }

    /**
     * \brief Takes the next due report: the oldest critical one, or the
     *        oldest info one while no critical report waits.
     * \return false when none is due.
     */
    bool take(uint32_t nowMs, FeedbackItem* out) {
        FeedbackItem* list = criticalCount_ > 0 ? critical_ : info_;
        size_t& count = criticalCount_ > 0 ? criticalCount_ : infoCount_;
        if (count == 0 || nowMs - list[0].firstMs < dueAfterMs(list[0])) return false;
        *out = list[0];
        removeAt(list, count, 0);
        taken_ = *out;
        takenMs_ = nowMs;
        hasTaken_ = true;
        return true;
    }

    /** \brief Sequence number the next post() assigns. */
    uint32_t nextSeq() const { return nextSeq_ + 1; }

    /** \brief Number of waiting reports. */
    size_t pending() const { return criticalCount_ + infoCount_; }

private:
    static uint32_t dueAfterMs(const FeedbackItem& item) {
        return item.isVerifyOk() && !feedbackIsCritical(item) ? kVerifyHoldMs : kBurstMs;
    }

    void notifyCoalesced(uint32_t seq, uint32_t intoSeq) {
        if (observer_) observer_->coalesced(seq, intoSeq);
    }

    FeedbackItem* findSame(const FeedbackItem& item) {
        for (size_t i = 0; i < criticalCount_; i++) {
            if (critical_[i].sameEvent(item)) return &critical_[i];
        }
        for (size_t i = 0; i < infoCount_; i++) {
            if (info_[i].sameEvent(item)) return &info_[i];
        }
        return nullptr;
    }

    void addCritical(const FeedbackItem& item) {
        for (size_t i = 0; i < criticalCount_; i++) {
            if (critical_[i].summaryCount > 0) {
                absorb(critical_[i], item);
                return;
            }
        }
        if (criticalCount_ < kCriticalMax) {
            critical_[criticalCount_++] = item;
            if (observer_) observer_->queued(item);
            return;
        }
        FeedbackItem summary = critical_[0];
        if (summary.summaryCount == 0) {
            summary.summaryCount = 1;
            summary.summaryServices = static_cast<uint16_t>(1u << summary.service);
            if (observer_) observer_->summarized(summary.seq, summary.seq);
        }
        for (size_t i = 1; i < criticalCount_; i++) absorb(summary, critical_[i]);
        absorb(summary, item);
        critical_[0] = summary;
        criticalCount_ = 1;
    }

    void absorb(FeedbackItem& summary, const FeedbackItem& member) {
        const uint16_t members = member.summaryCount > 0 ? member.summaryCount : 1;
        const uint16_t services = member.summaryCount > 0
                                      ? member.summaryServices
                                      : static_cast<uint16_t>(1u << member.service);
        summary.summaryCount = static_cast<uint16_t>(summary.summaryCount + members);
        summary.summaryServices = static_cast<uint16_t>(summary.summaryServices | services);
        if (static_cast<int32_t>(member.lastSeq - summary.lastSeq) > 0) {
            summary.lastSeq = member.lastSeq;
        }
        if (observer_) observer_->summarized(member.seq, summary.seq);
    }

    static void removeAt(FeedbackItem* list, size_t& count, size_t index) {
        for (size_t i = index + 1; i < count; i++) list[i - 1] = list[i];
        count--;
    }

    FeedbackItem critical_[kCriticalMax];
    size_t criticalCount_ = 0;
    FeedbackItem info_[kInfoMax];
    size_t infoCount_ = 0;
    FeedbackItem taken_;
    uint32_t takenMs_ = 0;
    bool hasTaken_ = false;
    uint32_t nextSeq_ = 0;
    Observer* observer_ = nullptr;
};

/**
 * \brief Host session of a service whose operations a host repeats while it
 *        is connected, such as the OATH codes an authenticator app fetches
 *        every 30 seconds.
 *
 * A successful operation starts a session when it is the first since reset()
 * (a USB host enumerated the badge) or comes more than kIdleMs after the
 * previous one; only that one is shown. A failure is always shown and does
 * not count as an operation. Times are monotonic milliseconds that may wrap.
 */
class FeedbackSession {
public:
    static constexpr uint32_t kIdleMs = 5u * 60u * 1000u;

    /** \brief A new connection: the next success starts a session. */
    void reset() { active_ = false; }

    /**
     * \brief Records an operation with \p result at \p nowMs.
     * \return true when the report is to be shown.
     */
    bool shows(feedback_result_t result, uint32_t nowMs) {
        if (result != FEEDBACK_OK) return true;
        const bool starts = !active_ || nowMs - lastMs_ > kIdleMs;
        active_ = true;
        lastMs_ = nowMs;
        return starts;
    }

private:
    bool active_ = false;
    uint32_t lastMs_ = 0;
};

/**
 * \brief Host write activity on the USB drive, for a persistent indicator.
 *
 * onWrite() runs on the MSC path for every write; poll() runs on the main
 * task and reports the indicator changes: STARTED at the first write, STOPPED
 * once no write arrived for kIdleMs. A transfer changes the display twice.
 */
class MscWriteIndicator {
public:
    static constexpr uint32_t kIdleMs = 3000;

    enum class Change : uint8_t { NONE, STARTED, STOPPED };

    /** \brief Records a host write. Safe from any task. */
    void onWrite(uint32_t nowMs) {
        lastWriteMs_.store(nowMs, std::memory_order_relaxed);
        writing_.store(true, std::memory_order_release);
    }

    /** \brief Main task: the indicator change due at \p nowMs. */
    Change poll(uint32_t nowMs) {
        bool active = writing_.load(std::memory_order_acquire);
        if (active) {
            const int32_t quietMs =
                static_cast<int32_t>(nowMs - lastWriteMs_.load(std::memory_order_relaxed));
            if (quietMs >= static_cast<int32_t>(kIdleMs)) {
                writing_.store(false, std::memory_order_relaxed);
                active = false;
            }
        }
        if (active == shown_) return Change::NONE;
        shown_ = active;
        return active ? Change::STARTED : Change::STOPPED;
    }

private:
    std::atomic<uint32_t> lastWriteMs_{0};
    std::atomic<bool> writing_{false};
    bool shown_ = false;
};

/** \brief CRC-32 (IEEE 802.3, reflected, as esp_rom_crc32_le with seed 0). */
inline uint32_t feedbackCrc32(const uint8_t* data, size_t len) {
    constexpr uint32_t kPolynomial = 0xEDB88320u;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (kPolynomial & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

/**
 * \brief Critical reports not yet shown in full, kept in memory that survives
 *        a software reset or crash (RTC_NOINIT on the badge). Holds the
 *        newest kMax entries; older ones count in lost. No secrets: service,
 *        operation, outcome, attempts left and the display detail only.
 */
struct FeedbackRtcRecord {
    static constexpr uint32_t kMagic = 0x46424B31u;  // "FBK1"
    static constexpr size_t kMax = 6;

    struct Entry {
        uint32_t seq;
        uint8_t service;
        uint8_t op;
        uint8_t result;
        int8_t remaining;
        char detail[FeedbackItem::kDetailMax];
    };

    uint32_t magic;
    uint32_t count;
    uint32_t lost;
    Entry entries[kMax];
    uint32_t crc;

    /** \brief Empty record with a valid CRC. */
    void clear() {
        memset(this, 0, sizeof(*this));
        magic = kMagic;
        seal();
    }

    /** \brief Whether magic, count and CRC hold (false for uninitialized memory). */
    bool valid() const {
        return magic == kMagic && count <= kMax && crc == computeCrc();
    }

    /** \brief Adds a critical report, dropping the oldest entry when full. */
    void add(const FeedbackItem& item) {
        if (count == kMax) {
            memmove(&entries[0], &entries[1], sizeof(Entry) * (kMax - 1));
            count--;
            lost++;
        }
        Entry& e = entries[count++];
        memset(&e, 0, sizeof(e));
        e.seq = item.seq;
        e.service = static_cast<uint8_t>(item.service);
        e.op = static_cast<uint8_t>(item.op);
        e.result = static_cast<uint8_t>(item.result);
        e.remaining = item.remaining;
        memcpy(e.detail, item.detail, sizeof(e.detail));
        e.detail[sizeof(e.detail) - 1] = '\0';
        seal();
    }

    /** \brief Removes the entries up to and including \p lastSeq (shown in full). */
    void acknowledge(uint32_t lastSeq) {
        size_t kept = 0;
        for (size_t i = 0; i < count; i++) {
            if (static_cast<int32_t>(entries[i].seq - lastSeq) > 0) entries[kept++] = entries[i];
        }
        count = static_cast<uint32_t>(kept);
        seal();
    }

    /** \brief Whether entry \p index names a known service, operation and outcome. */
    bool entryValid(size_t index) const {
        const Entry& e = entries[index];
        return e.service < FEEDBACK_SVC_COUNT && e.op < FEEDBACK_OP_COUNT &&
               e.result <= FEEDBACK_NO_ANSWER;
    }

    /** \brief Entry \p index as a report marked as from before the restart. */
    FeedbackItem item(size_t index) const {
        const Entry& e = entries[index];
        FeedbackItem out = FeedbackItem::make(static_cast<feedback_service_t>(e.service),
                                              static_cast<feedback_op_t>(e.op),
                                              static_cast<feedback_result_t>(e.result),
                                              e.remaining, e.detail);
        out.beforeRestart = true;
        return out;
    }

private:
    uint32_t computeCrc() const {
        return feedbackCrc32(reinterpret_cast<const uint8_t*>(this), offsetof(FeedbackRtcRecord, crc));
    }
    void seal() { crc = computeCrc(); }
};

} // namespace cdc::core
