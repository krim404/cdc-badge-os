/**
 * \file
 * \brief Host unit test for the critical-operation feedback queue.
 *
 * Covers `FeedbackQueue` (merging of one operation's reports, priority of
 * critical over info reports, no loss of critical reports, concurrent
 * reporters), `MscWriteIndicator` (start and idle transitions) and
 * `FeedbackRtcRecord` (the reset-surviving record: add, acknowledge, CRC) and
 * `FeedbackSession` (one report per host session), and the main-task rules of
 * FeedbackPresenter.h: a key is dropped while a report waits for display,
 * also before it is due, except a long press of N and keys for a prompt; a
 * toast that waits for a key never holds a report back.
 * Run with: pio test -e native
 */

#include <unity.h>

#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "cdc_core/FeedbackQueue.h"
#include "cdc_os_ui/FeedbackPresenter.h"

using cdc::core::FeedbackItem;
using cdc::core::FeedbackQueue;
using cdc::core::FeedbackRtcRecord;
using cdc::core::FeedbackSession;
using cdc::core::MscWriteIndicator;

static constexpr uint32_t T0 = 100000;
static constexpr uint32_t DUE = FeedbackQueue::kBurstMs;

static FeedbackItem report(feedback_service_t svc, feedback_op_t op,
                           feedback_result_t result = FEEDBACK_OK, const char* detail = nullptr) {
    return FeedbackItem::make(svc, op, result, FEEDBACK_REMAINING_UNKNOWN, detail);
}

// Records the fate of every sequence number.
struct Fates : FeedbackQueue::Observer {
    std::map<uint32_t, std::string> fate;
    void queued(const FeedbackItem& item) override { fate[item.seq] = "queued"; }
    void coalesced(uint32_t seq, uint32_t into) override { fate[seq] = "coalesced:" + std::to_string(into); }
    void dropped(uint32_t seq, FeedbackQueue::DropReason) override { fate[seq] = "dropped"; }
    void summarized(uint32_t seq, uint32_t into) override {
        if (seq != into) fate[seq] = "summarized:" + std::to_string(into);
    }
};

static std::vector<FeedbackItem> drain(FeedbackQueue& q, uint32_t nowMs) {
    std::vector<FeedbackItem> out;
    FeedbackItem item;
    while (q.take(nowMs, &item)) out.push_back(item);
    return out;
}

void setUp(void) {}
void tearDown(void) {}

static void test_report_waits_for_burst_window(void) {
    FeedbackQueue q;
    q.post(report(FEEDBACK_SVC_GPG, FEEDBACK_OP_SIGN), T0);
    FeedbackItem item;
    TEST_ASSERT_FALSE(q.take(T0 + DUE - 1, &item));
    TEST_ASSERT_TRUE(q.take(T0 + DUE, &item));
    TEST_ASSERT_EQUAL(FEEDBACK_OP_SIGN, item.op);
}

static void test_same_event_burst_coalesces_to_one(void) {
    FeedbackQueue q;
    Fates fates;
    q.setObserver(&fates);
    const uint32_t first = q.post(report(FEEDBACK_SVC_OATH, FEEDBACK_OP_CODE), T0);
    const uint32_t second = q.post(report(FEEDBACK_SVC_OATH, FEEDBACK_OP_CODE), T0 + 5);
    TEST_ASSERT_EQUAL_STRING(("coalesced:" + std::to_string(first)).c_str(), fates.fate[second].c_str());
    TEST_ASSERT_EQUAL(1, drain(q, T0 + DUE).size());
    // The same event again shortly after it was taken merges into the shown one.
    q.post(report(FEEDBACK_SVC_OATH, FEEDBACK_OP_CODE), T0 + DUE + 10);
    TEST_ASSERT_EQUAL(0, drain(q, T0 + 2 * DUE + 10).size());
    // Once the repeat window has passed it is a new report.
    q.post(report(FEEDBACK_SVC_OATH, FEEDBACK_OP_CODE), T0 + DUE + FeedbackQueue::kRepeatMs);
    TEST_ASSERT_EQUAL(1, drain(q, T0 + 2 * DUE + FeedbackQueue::kRepeatMs).size());
}

static void test_pin_check_merges_into_the_operation(void) {
    FeedbackQueue q;
    q.post(report(FEEDBACK_SVC_GPG, FEEDBACK_OP_VERIFY), T0);
    q.post(report(FEEDBACK_SVC_GPG, FEEDBACK_OP_SIGN), T0 + 20);
    std::vector<FeedbackItem> shown = drain(q, T0 + 20 + DUE);
    TEST_ASSERT_EQUAL(1, shown.size());
    TEST_ASSERT_EQUAL(FEEDBACK_OP_SIGN, shown[0].op);

    // Other order: the operation first, then a PIN check of the same service.
    q.post(report(FEEDBACK_SVC_PIV, FEEDBACK_OP_AUTHENTICATE), T0 + 5000);
    q.post(report(FEEDBACK_SVC_PIV, FEEDBACK_OP_VERIFY), T0 + 5010);
    shown = drain(q, T0 + 5010 + DUE);
    TEST_ASSERT_EQUAL(1, shown.size());
    TEST_ASSERT_EQUAL(FEEDBACK_OP_AUTHENTICATE, shown[0].op);
}

static void test_pin_check_merges_into_a_later_operation(void) {
    FeedbackQueue q;
    // gpg: PSO about 0.4 s after VERIFY, past the burst window.
    q.post(report(FEEDBACK_SVC_GPG, FEEDBACK_OP_VERIFY), T0);
    FeedbackItem item;
    TEST_ASSERT_FALSE(q.take(T0 + 410, &item));
    q.post(report(FEEDBACK_SVC_GPG, FEEDBACK_OP_SIGN), T0 + 410);
    std::vector<FeedbackItem> shown = drain(q, T0 + 410 + DUE);
    TEST_ASSERT_EQUAL(1, shown.size());
    TEST_ASSERT_EQUAL(FEEDBACK_OP_SIGN, shown[0].op);

    // FIDO2: the PIN token comes before the presence prompt; the check waits
    // (the presenter takes nothing during the prompt) and the assertion absorbs it.
    q.post(report(FEEDBACK_SVC_FIDO2, FEEDBACK_OP_VERIFY), T0 + 5000);
    q.post(report(FEEDBACK_SVC_FIDO2, FEEDBACK_OP_AUTHENTICATE), T0 + 9000);
    shown = drain(q, T0 + 9000 + DUE);
    TEST_ASSERT_EQUAL(1, shown.size());
    TEST_ASSERT_EQUAL(FEEDBACK_OP_AUTHENTICATE, shown[0].op);

    // A PIN check without an operation is shown after the hold time.
    q.post(report(FEEDBACK_SVC_PIV, FEEDBACK_OP_VERIFY), T0 + 20000);
    TEST_ASSERT_FALSE(q.take(T0 + 20000 + FeedbackQueue::kVerifyHoldMs - 1, &item));
    TEST_ASSERT_TRUE(q.take(T0 + 20000 + FeedbackQueue::kVerifyHoldMs, &item));
    TEST_ASSERT_EQUAL(FEEDBACK_OP_VERIFY, item.op);
}

static void test_wrong_pin_is_not_hidden_by_later_operation(void) {
    FeedbackQueue q;
    q.post(FeedbackItem::make(FEEDBACK_SVC_GPG, FEEDBACK_OP_VERIFY, FEEDBACK_WRONG, 2, nullptr), T0);
    q.post(report(FEEDBACK_SVC_GPG, FEEDBACK_OP_SIGN), T0 + 20);
    std::vector<FeedbackItem> shown = drain(q, T0 + 20 + DUE);
    TEST_ASSERT_EQUAL(2, shown.size());
    TEST_ASSERT_EQUAL(FEEDBACK_OP_VERIFY, shown[0].op);
    TEST_ASSERT_EQUAL(2, shown[0].remaining);
    TEST_ASSERT_EQUAL(FEEDBACK_OP_SIGN, shown[1].op);
}

static void test_critical_then_info_shows_both_critical_first(void) {
    FeedbackQueue q;
    q.post(report(FEEDBACK_SVC_BACKUP, FEEDBACK_OP_BACKUP_EXPORT), T0);
    q.post(report(FEEDBACK_SVC_BADGE, FEEDBACK_OP_SETTINGS), T0 + 1);
    // Same service: an info report never merges into a critical one.
    q.post(report(FEEDBACK_SVC_BACKUP, FEEDBACK_OP_SETTINGS), T0 + 1);
    FeedbackItem item;
    TEST_ASSERT_TRUE(q.take(T0 + 1 + DUE, &item));
    TEST_ASSERT_EQUAL(FEEDBACK_OP_BACKUP_EXPORT, item.op);
    std::vector<FeedbackItem> rest = drain(q, T0 + 1 + DUE);
    TEST_ASSERT_EQUAL(2, rest.size());
    TEST_ASSERT_EQUAL(FEEDBACK_OP_SETTINGS, rest[0].op);
    TEST_ASSERT_EQUAL(FEEDBACK_OP_SETTINGS, rest[1].op);
}

static void test_info_flood_does_not_delay_critical(void) {
    FeedbackQueue q;
    Fates fates;
    q.setObserver(&fates);
    uint32_t now = T0;
    for (int i = 0; i < 20; i++) {
        char detail[8];
        snprintf(detail, sizeof(detail), "s%d", i);
        q.post(report(FEEDBACK_SVC_BADGE, FEEDBACK_OP_SETTINGS, FEEDBACK_OK, detail), now++);
    }
    const uint32_t critical = q.post(report(FEEDBACK_SVC_PIV, FEEDBACK_OP_SIGN), now);
    // The critical report is the next one taken once its window passed,
    // before every waiting info report.
    FeedbackItem item;
    TEST_ASSERT_FALSE(q.take(now + DUE - 1, &item));
    TEST_ASSERT_TRUE(q.take(now + DUE, &item));
    TEST_ASSERT_EQUAL(critical, item.seq);
    TEST_ASSERT_EQUAL(FeedbackQueue::kInfoMax, q.pending());
    int dropped = 0;
    for (const auto& f : fates.fate) dropped += f.second == "dropped";
    TEST_ASSERT_EQUAL(20 - FeedbackQueue::kInfoMax, dropped);
}

static void test_many_criticals_are_summarized_not_lost(void) {
    FeedbackQueue q;
    constexpr int kReports = 10;
    for (int i = 0; i < kReports; i++) {
        q.post(report(i % 2 ? FEEDBACK_SVC_GPG : FEEDBACK_SVC_PIV, FEEDBACK_OP_SIGN, FEEDBACK_OK,
                      std::to_string(i).c_str()),
               T0 + static_cast<uint32_t>(i));
    }
    std::vector<FeedbackItem> shown = drain(q, T0 + kReports + DUE);
    int total = 0;
    for (const FeedbackItem& item : shown) total += item.summaryCount > 0 ? item.summaryCount : 1;
    TEST_ASSERT_EQUAL(kReports, total);
    TEST_ASSERT_EQUAL(1, shown.size());
    TEST_ASSERT_EQUAL_UINT16((1u << FEEDBACK_SVC_GPG) | (1u << FEEDBACK_SVC_PIV),
                             shown[0].summaryServices);
    TEST_ASSERT_EQUAL_UINT32(kReports, shown[0].lastSeq);
}

static void test_report_during_shown_toast_is_queued(void) {
    FeedbackQueue q;
    q.post(report(FEEDBACK_SVC_GPG, FEEDBACK_OP_SIGN), T0);
    FeedbackItem shown;
    TEST_ASSERT_TRUE(q.take(T0 + DUE, &shown));
    // While that toast is on screen another report arrives.
    q.post(report(FEEDBACK_SVC_GPG, FEEDBACK_OP_DECRYPT), T0 + DUE + 1);
    FeedbackItem next;
    TEST_ASSERT_TRUE(q.take(T0 + 2 * DUE + 1, &next));
    TEST_ASSERT_EQUAL(FEEDBACK_OP_DECRYPT, next.op);
}

static void test_concurrent_distinct_reports_come_out_once(void) {
    FeedbackQueue q;
    Fates fates;
    q.setObserver(&fates);
    std::mutex mutex;
    constexpr int kThreads = 6;
    constexpr int kPerThread = 50;
    std::vector<std::thread> threads;
    std::vector<FeedbackItem> shown;
    uint32_t clock = T0;
    for (int t = 0; t < kThreads; t++) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < kPerThread; i++) {
                char detail[16];
                snprintf(detail, sizeof(detail), "t%d-%d", t, i);
                std::lock_guard<std::mutex> lock(mutex);
                q.post(report(FEEDBACK_SVC_PLUGIN, FEEDBACK_OP_SIGN, FEEDBACK_OK, detail), clock++);
                FeedbackItem item;
                if (q.take(clock, &item)) shown.push_back(item);
            }
        });
    }
    for (std::thread& th : threads) th.join();
    std::vector<FeedbackItem> rest = drain(q, clock + DUE);
    shown.insert(shown.end(), rest.begin(), rest.end());

    int total = 0;
    std::map<uint32_t, int> taken;
    for (const FeedbackItem& item : shown) {
        total += item.summaryCount > 0 ? item.summaryCount : 1;
        taken[item.seq]++;
    }
    TEST_ASSERT_EQUAL(kThreads * kPerThread, total);
    for (const auto& t : taken) TEST_ASSERT_EQUAL(1, t.second);
    for (const auto& f : fates.fate) {
        const bool accounted = taken.count(f.first) == 1 || f.second.rfind("summarized:", 0) == 0;
        TEST_ASSERT_TRUE_MESSAGE(accounted, f.second.c_str());
    }
}

static void test_msc_indicator_start_and_idle(void) {
    MscWriteIndicator msc;
    TEST_ASSERT_EQUAL(MscWriteIndicator::Change::NONE, msc.poll(T0));
    msc.onWrite(T0);
    TEST_ASSERT_EQUAL(MscWriteIndicator::Change::STARTED, msc.poll(T0 + 1));
    msc.onWrite(T0 + 2000);
    TEST_ASSERT_EQUAL(MscWriteIndicator::Change::NONE, msc.poll(T0 + 2000 + MscWriteIndicator::kIdleMs - 1));
    TEST_ASSERT_EQUAL(MscWriteIndicator::Change::STOPPED, msc.poll(T0 + 2000 + MscWriteIndicator::kIdleMs));
    TEST_ASSERT_EQUAL(MscWriteIndicator::Change::NONE, msc.poll(T0 + 20000));
    msc.onWrite(T0 + 30000);
    TEST_ASSERT_EQUAL(MscWriteIndicator::Change::STARTED, msc.poll(T0 + 30000));
}

static void test_rtc_record_add_acknowledge_and_crc(void) {
    FeedbackRtcRecord rec;
    memset(&rec, 0xA5, sizeof(rec));
    TEST_ASSERT_FALSE(rec.valid());
    rec.clear();
    TEST_ASSERT_TRUE(rec.valid());

    for (uint32_t seq = 1; seq <= FeedbackRtcRecord::kMax + 2; seq++) {
        FeedbackItem item = report(FEEDBACK_SVC_BACKUP, FEEDBACK_OP_BACKUP_EXPORT, FEEDBACK_OK, "x");
        item.seq = seq;
        rec.add(item);
    }
    TEST_ASSERT_TRUE(rec.valid());
    TEST_ASSERT_EQUAL_UINT32(FeedbackRtcRecord::kMax, rec.count);
    TEST_ASSERT_EQUAL_UINT32(2, rec.lost);
    TEST_ASSERT_EQUAL_UINT32(3, rec.entries[0].seq);

    rec.acknowledge(5);
    TEST_ASSERT_EQUAL_UINT32(FeedbackRtcRecord::kMax - 3, rec.count);
    TEST_ASSERT_TRUE(rec.valid());
    TEST_ASSERT_TRUE(rec.entryValid(0));
    const FeedbackItem restored = rec.item(0);
    TEST_ASSERT_TRUE(restored.beforeRestart);
    TEST_ASSERT_EQUAL(FEEDBACK_OP_BACKUP_EXPORT, restored.op);
    TEST_ASSERT_EQUAL_STRING("x", restored.detail);

    rec.entries[0].detail[0] ^= 1;
    TEST_ASSERT_FALSE(rec.valid());
}

// One toast per host session: the first success after a new connection or
// after more than kIdleMs without one; every failure.
static void test_session_shows_first_success_and_every_failure(void) {
    constexpr uint32_t IDLE = FeedbackSession::kIdleMs;
    FeedbackSession s;
    TEST_ASSERT_TRUE(s.shows(FEEDBACK_OK, T0));
    TEST_ASSERT_FALSE(s.shows(FEEDBACK_OK, T0 + 30000));
    TEST_ASSERT_TRUE(s.shows(FEEDBACK_FAILED, T0 + 31000));
    // Polling every 30 s keeps the session alive past kIdleMs in total.
    uint32_t t = T0 + 30000;
    for (int i = 0; i < 20; i++) {
        t += 30000;
        TEST_ASSERT_FALSE(s.shows(FEEDBACK_OK, t));
    }
    TEST_ASSERT_FALSE(s.shows(FEEDBACK_OK, t + IDLE));
    TEST_ASSERT_TRUE(s.shows(FEEDBACK_OK, t + 2 * IDLE + 1));
    s.reset();
    TEST_ASSERT_TRUE(s.shows(FEEDBACK_OK, t + 2 * IDLE + 2));
    TEST_ASSERT_FALSE(s.shows(FEEDBACK_OK, t + 2 * IDLE + 3));
    // A failure does not end or start a session.
    FeedbackSession f;
    TEST_ASSERT_TRUE(f.shows(FEEDBACK_FAILED, T0));
    TEST_ASSERT_TRUE(f.shows(FEEDBACK_OK, T0 + 1));
    // Wrapping clock.
    FeedbackSession w;
    TEST_ASSERT_TRUE(w.shows(FEEDBACK_OK, 0xFFFFFF00u));
    TEST_ASSERT_FALSE(w.shows(FEEDBACK_OK, 0x00000100u));
}

static void test_rtc_entry_with_unknown_values_is_invalid(void) {
    FeedbackRtcRecord rec;
    rec.clear();
    FeedbackItem item = report(FEEDBACK_SVC_GPG, FEEDBACK_OP_SIGN);
    item.seq = 1;
    rec.add(item);
    rec.entries[0].op = FEEDBACK_OP_COUNT;
    TEST_ASSERT_FALSE(rec.entryValid(0));
    // The outcomes without an answer of the user are known ones; the next value is not.
    rec.entries[0].op = FEEDBACK_OP_AUTHENTICATE;
    rec.entries[0].result = FEEDBACK_NO_ANSWER;
    TEST_ASSERT_TRUE(rec.entryValid(0));
    rec.entries[0].result = FEEDBACK_NO_ANSWER + 1;
    TEST_ASSERT_FALSE(rec.entryValid(0));
}

static void test_key_dropped_while_report_waits_before_due(void) {
    using cdc::ui::feedbackDropsKey;
    FeedbackQueue q;
    q.post(report(FEEDBACK_SVC_PASSWORD, FEEDBACK_OP_KEY_CREATE), T0);
    FeedbackItem item;
    TEST_ASSERT_FALSE(q.take(T0 + 100, &item));
    const bool waiting = q.pending() > 0;
    TEST_ASSERT_TRUE(feedbackDropsKey(waiting, false, false, false, 'Y'));
    TEST_ASSERT_TRUE(feedbackDropsKey(waiting, false, false, false, 'N'));
    TEST_ASSERT_TRUE(feedbackDropsKey(waiting, false, false, false, '5'));
    TEST_ASSERT_TRUE(feedbackDropsKey(waiting, false, false, true, 'Y'));
    TEST_ASSERT_EQUAL(1, drain(q, T0 + DUE).size());
    TEST_ASSERT_FALSE(feedbackDropsKey(q.pending() > 0, false, false, false, 'Y'));
}

static void test_long_n_and_prompt_keys_pass_while_report_waits(void) {
    using cdc::ui::feedbackDropsKey;
    TEST_ASSERT_FALSE(feedbackDropsKey(true, false, false, true, 'N'));
    TEST_ASSERT_FALSE(feedbackDropsKey(true, true, false, false, 'Y'));
    TEST_ASSERT_FALSE(feedbackDropsKey(true, true, false, true, 'N'));
}

static void test_keys_pass_while_frame_animation_holds_report_back(void) {
    using cdc::ui::feedbackDropsKey;
    using cdc::ui::feedbackScreenFree;
    TEST_ASSERT_FALSE(feedbackScreenFree(false, true, false));
    TEST_ASSERT_FALSE(feedbackDropsKey(true, false, true, false, 'N'));
    TEST_ASSERT_FALSE(feedbackDropsKey(true, false, true, false, 'Y'));
    TEST_ASSERT_FALSE(feedbackDropsKey(true, false, true, true, 'Y'));
}

static void test_toast_waiting_for_key_never_holds_report_back(void) {
    using cdc::ui::feedbackScreenFree;
    TEST_ASSERT_TRUE(feedbackScreenFree(false, false, false));
    TEST_ASSERT_FALSE(feedbackScreenFree(false, false, true));
    TEST_ASSERT_FALSE(feedbackScreenFree(true, false, false));
    TEST_ASSERT_FALSE(feedbackScreenFree(false, true, false));
}

static void test_reports_in_a_row_leave_time_for_keys(void) {
    using Pacer = cdc::ui::FeedbackPacer;
    static constexpr uint32_t kShown = 2500;
    Pacer pacer;
    uint32_t now = T0;
    for (int round = 0; round < 2; ++round) {
        for (uint8_t i = 0; i < Pacer::MAX_RUN; ++i) {
            TEST_ASSERT_TRUE(pacer.mayShow(now));
            pacer.shown(now);
            now += kShown;
            pacer.ended(now);
        }
        TEST_ASSERT_FALSE(pacer.mayShow(now));
        TEST_ASSERT_FALSE(pacer.mayShow(now + Pacer::INPUT_PAUSE_MS - 1));
        now += Pacer::INPUT_PAUSE_MS;
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_report_waits_for_burst_window);
    RUN_TEST(test_same_event_burst_coalesces_to_one);
    RUN_TEST(test_pin_check_merges_into_the_operation);
    RUN_TEST(test_pin_check_merges_into_a_later_operation);
    RUN_TEST(test_wrong_pin_is_not_hidden_by_later_operation);
    RUN_TEST(test_critical_then_info_shows_both_critical_first);
    RUN_TEST(test_info_flood_does_not_delay_critical);
    RUN_TEST(test_many_criticals_are_summarized_not_lost);
    RUN_TEST(test_report_during_shown_toast_is_queued);
    RUN_TEST(test_concurrent_distinct_reports_come_out_once);
    RUN_TEST(test_msc_indicator_start_and_idle);
    RUN_TEST(test_rtc_record_add_acknowledge_and_crc);
    RUN_TEST(test_rtc_entry_with_unknown_values_is_invalid);
    RUN_TEST(test_session_shows_first_success_and_every_failure);
    RUN_TEST(test_key_dropped_while_report_waits_before_due);
    RUN_TEST(test_long_n_and_prompt_keys_pass_while_report_waits);
    RUN_TEST(test_keys_pass_while_frame_animation_holds_report_back);
    RUN_TEST(test_toast_waiting_for_key_never_holds_report_back);
    RUN_TEST(test_reports_in_a_row_leave_time_for_keys);
    return UNITY_END();
}
