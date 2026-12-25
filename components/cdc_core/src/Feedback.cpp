#include "cdc_core/Feedback.h"

#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <cstring>

namespace cdc::core {

namespace {

constexpr int64_t kUsPerMs = 1000;

uint32_t nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / kUsPerMs);
}

// Survives software resets and crashes; validated by magic and CRC at boot.
RTC_NOINIT_ATTR FeedbackRtcRecord s_rtc;

} // namespace

Feedback& Feedback::instance() {
    static Feedback inst;
    return inst;
}

Feedback::Feedback() {
    queue_.setObserver(this);
    const FeedbackRtcRecord restored = s_rtc;
    s_rtc.clear();
    if (!restored.valid()) return;
    for (size_t i = 0; i < restored.count; i++) {
        if (restored.entryValid(i)) post(restored.item(i));
    }
}

void Feedback::post(const FeedbackItem& item) {
    std::lock_guard<std::mutex> lock(mutex_);
    postLocked(item, nowMs());
}

void Feedback::postSession(const FeedbackItem& item) {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t now = nowMs();
    if (sessions_[item.service].shows(item.result, now)) {
        postLocked(item, now);
        return;
    }
#if FEATURE_AGENT_DEBUG
    silent_++;
    traceAdd(item, now).state = FeedbackTraceEntry::State::SILENT;
#endif
}

void Feedback::postLocked(const FeedbackItem& item, uint32_t now) {
#if FEATURE_AGENT_DEBUG
    FeedbackItem traced = item;
    traced.seq = queue_.nextSeq();
    traceAdd(traced, now);
#endif
    queue_.post(item, now);
}

bool Feedback::setUsbData(bool enumerated) {
    if (usbData_.exchange(enumerated) || !enumerated) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    for (FeedbackSession& session : sessions_) session.reset();
    return true;
}

bool Feedback::take(FeedbackItem* out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!queue_.take(nowMs(), out)) return false;
#if FEATURE_AGENT_DEBUG
    traceMark(out->seq, FeedbackTraceEntry::State::TAKEN, 0);
#endif
    return true;
}

bool Feedback::waiting() {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.pending() > 0;
}

void Feedback::drawn(uint32_t seq) {
#if FEATURE_AGENT_DEBUG
    std::lock_guard<std::mutex> lock(mutex_);
    traceMark(seq, FeedbackTraceEntry::State::DRAWN, 0);
#else
    (void)seq;
#endif
}

void Feedback::refreshed(uint32_t seq) {
#if FEATURE_AGENT_DEBUG
    std::lock_guard<std::mutex> lock(mutex_);
    traceMark(seq, FeedbackTraceEntry::State::REFRESHED, 0);
#else
    (void)seq;
#endif
}

void Feedback::done(const FeedbackItem& item) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (feedbackIsCritical(item)) s_rtc.acknowledge(item.lastSeq);
#if FEATURE_AGENT_DEBUG
    traceMark(item.seq, FeedbackTraceEntry::State::DONE, 0);
#endif
}

void Feedback::discardStored() {
    std::lock_guard<std::mutex> lock(mutex_);
    s_rtc.clear();
}

void Feedback::queued(const FeedbackItem& item) {
    if (feedbackIsCritical(item)) s_rtc.add(item);
}

void Feedback::coalesced(uint32_t seq, uint32_t intoSeq) {
#if FEATURE_AGENT_DEBUG
    traceMark(seq, FeedbackTraceEntry::State::COALESCED, intoSeq);
#else
    (void)seq;
    (void)intoSeq;
#endif
}

void Feedback::dropped(uint32_t seq, FeedbackQueue::DropReason reason) {
    (void)reason;
#if FEATURE_AGENT_DEBUG
    traceMark(seq, FeedbackTraceEntry::State::DROPPED, 0);
#else
    (void)seq;
#endif
}

void Feedback::summarized(uint32_t seq, uint32_t summarySeq) {
#if FEATURE_AGENT_DEBUG
    if (seq != summarySeq) traceMark(seq, FeedbackTraceEntry::State::SUMMARIZED, summarySeq);
#else
    (void)seq;
    (void)summarySeq;
#endif
}

#if FEATURE_AGENT_DEBUG
FeedbackTraceEntry* Feedback::traceFind(uint32_t seq) {
    for (size_t i = 0; i < traceCount_; i++) {
        if (trace_[i].seq == seq) return &trace_[i];
    }
    return nullptr;
}

FeedbackTraceEntry& Feedback::traceAdd(const FeedbackItem& item, uint32_t now) {
    FeedbackTraceEntry& e = trace_[traceNext_];
    traceNext_ = (traceNext_ + 1) % kTraceMax;
    if (traceCount_ < kTraceMax) traceCount_++;
    memset(&e, 0, sizeof(e));
    e.seq = item.seq;
    e.service = static_cast<uint8_t>(item.service);
    e.op = static_cast<uint8_t>(item.op);
    e.result = static_cast<uint8_t>(item.result);
    e.remaining = item.remaining;
    e.critical = feedbackIsCritical(item);
    e.beforeRestart = item.beforeRestart;
    e.state = FeedbackTraceEntry::State::QUEUED;
    const char* task = pcTaskGetName(nullptr);
    strncpy(e.task, task ? task : "?", sizeof(e.task) - 1);
    e.reportMs = now;
    return e;
}

void Feedback::traceMark(uint32_t seq, FeedbackTraceEntry::State state, uint32_t refSeq) {
    FeedbackTraceEntry* e = traceFind(seq);
    if (!e) return;
    const uint32_t now = nowMs();
    e->state = state;
    e->refSeq = refSeq;
    switch (state) {
        case FeedbackTraceEntry::State::TAKEN:     e->takenMs = now; break;
        case FeedbackTraceEntry::State::DRAWN:     e->drawnMs = now; break;
        case FeedbackTraceEntry::State::REFRESHED: e->refreshedMs = now; break;
        case FeedbackTraceEntry::State::DONE:      e->doneMs = now; break;
        default: break;
    }
}

size_t Feedback::trace(FeedbackTraceEntry* out) {
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t first = (traceNext_ + kTraceMax - traceCount_) % kTraceMax;
    for (size_t i = 0; i < traceCount_; i++) out[i] = trace_[(first + i) % kTraceMax];
    return traceCount_;
}

uint32_t Feedback::rtcLost() {
    std::lock_guard<std::mutex> lock(mutex_);
    return s_rtc.lost;
}

uint32_t Feedback::silent() {
    std::lock_guard<std::mutex> lock(mutex_);
    return silent_;
}
#endif

} // namespace cdc::core

using cdc::core::Feedback;
using cdc::core::FeedbackItem;

extern "C" void feedback_report(feedback_service_t service, feedback_op_t op,
                                feedback_result_t result) {
    Feedback::instance().post(
        FeedbackItem::make(service, op, result, FEEDBACK_REMAINING_UNKNOWN, nullptr));
}

extern "C" void feedback_report_verify_detail(feedback_service_t service, bool accepted,
                                              int remaining, const char* detail) {
    const feedback_result_t result = accepted         ? FEEDBACK_OK
                                     : remaining == 0 ? FEEDBACK_BLOCKED
                                                      : FEEDBACK_WRONG;
    const int shownRemaining = accepted ? FEEDBACK_REMAINING_UNKNOWN : remaining;
    Feedback::instance().post(
        FeedbackItem::make(service, FEEDBACK_OP_VERIFY, result, shownRemaining, detail));
}

extern "C" void feedback_report_verify(feedback_service_t service, bool accepted, int remaining) {
    feedback_report_verify_detail(service, accepted, remaining, nullptr);
}

extern "C" void feedback_report_detail(feedback_service_t service, feedback_op_t op,
                                       feedback_result_t result, const char* detail) {
    Feedback::instance().post(
        FeedbackItem::make(service, op, result, FEEDBACK_REMAINING_UNKNOWN, detail));
}

extern "C" void feedback_report_session(feedback_service_t service, feedback_op_t op,
                                        feedback_result_t result) {
    Feedback::instance().postSession(
        FeedbackItem::make(service, op, result, FEEDBACK_REMAINING_UNKNOWN, nullptr));
}

extern "C" void feedback_discard_stored(void) {
    Feedback::instance().discardStored();
}

extern "C" void feedback_msc_write(void) {
    Feedback::instance().mscWrites().onWrite(cdc::core::nowMs());
}

extern "C" void feedback_usb_data(bool enumerated) {
    if (Feedback::instance().setUsbData(enumerated)) {
        feedback_report(FEEDBACK_SVC_USB, FEEDBACK_OP_CONNECT, FEEDBACK_OK);
    }
}
