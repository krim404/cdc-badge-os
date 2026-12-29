/**
 * \file
 * \brief Renders critical-operation feedback: localized toasts and the
 *        persistent USB drive write indicator.
 */

#include "cdc_os_ui/FeedbackPresenter.h"
#include "cdc_os_ui/AppUi.h"

#include "cdc_core/Cp437.h"
#include "cdc_core/Feedback.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/FrameSequencer.h"
#include "cdc_views/ToastView.h"

#include <cstdio>
#include <iterator>

namespace cdc::ui {

namespace {

constexpr I18nEntry kStrings[] = {
    {"feedback.svc.badge",        "Badge"},
    {"feedback.svc.gpg",          "GPG"},
    {"feedback.svc.piv",          "PIV"},
    {"feedback.svc.fido2",        "FIDO2"},
    {"feedback.svc.oath",         "OATH"},
    {"feedback.svc.hmac",         "HMAC"},
    {"feedback.svc.password",     "Passwords"},
    {"feedback.svc.shell",        "Shell"},
    {"feedback.svc.backup",       "Backup"},
    {"feedback.svc.transfer",     "Transfer"},
    {"feedback.svc.plugin",       "Plugin"},
    {"feedback.svc.usb",          "USB"},
    {"feedback.svc.hsmauth",      "HSM Auth"},
    {"feedback.svc.otp",          "OTP"},
    {"feedback.sign.ok",          "signed"},
    {"feedback.sign.fail",        "signing failed"},
    {"feedback.decrypt.ok",       "decrypted"},
    {"feedback.decrypt.fail",     "decryption failed"},
    {"feedback.auth.ok",          "authenticated"},
    {"feedback.auth.fail",        "authentication failed"},
    {"feedback.code.ok",          "code sent"},
    {"feedback.code.fail",        "code refused"},
    {"feedback.register.ok",      "registered"},
    {"feedback.register.fail",    "registration failed"},
    {"feedback.verify.ok",        "PIN accepted"},
    {"feedback.verify.wrong",     "wrong PIN"},
    {"feedback.verify.wrong_n",   "wrong PIN, %d left"},
    {"feedback.verify.blocked",   "PIN blocked"},
    {"feedback.change_pin.ok",    "PIN changed"},
    {"feedback.change_pin.fail",  "PIN change failed"},
    {"feedback.key_create.ok",    "created"},
    {"feedback.key_create.fail",  "creation failed"},
    {"feedback.key_import.ok",    "imported"},
    {"feedback.key_import.fail",  "import failed"},
    {"feedback.key_delete.ok",    "deleted"},
    {"feedback.key_delete.fail",  "delete failed"},
    {"feedback.reset.ok",         "reset done"},
    {"feedback.reset.fail",       "reset failed"},
    {"feedback.settings.ok",      "changed"},
    {"feedback.settings.fail",    "change failed"},
    {"feedback.export.ok",        "exported"},
    {"feedback.export.fail",      "export failed"},
    {"feedback.import.ok",        "imported"},
    {"feedback.import.fail",      "import failed"},
    {"feedback.receive.ok",       "received"},
    {"feedback.receive.fail",     "not stored"},
    {"feedback.lock_refused",     "locked, request refused"},
    {"feedback.connect",          "data connection"},
    {"feedback.policy.ok",        "policy changed"},
    {"feedback.policy.fail",      "policy change failed"},
    {"feedback.key_update.ok",    "updated"},
    {"feedback.key_update.fail",  "update failed"},
    {"feedback.key_software",     "Key stored in software on the ESP32, not in the secure element"},
    {"feedback.run.fail",         "stopped: error or no response"},
    {"feedback.declined",         "declined"},
    {"feedback.cancelled",        "cancelled"},
    {"feedback.no_answer",        "no answer"},
    {"feedback.msc_writing",      "USB drive: host writing"},
    {"feedback.before_restart",   "Before restart:"},
    {"feedback.summary",          "%u critical operations:"},
};

constexpr size_t kMessageMax = 128;

// Service label keys, indexed by feedback_service_t.
constexpr const char* kServiceKeys[] = {
    "feedback.svc.badge",  "feedback.svc.gpg",      "feedback.svc.piv",
    "feedback.svc.fido2",  "feedback.svc.oath",     "feedback.svc.hmac",
    "feedback.svc.password", "feedback.svc.shell",  "feedback.svc.backup",
    "feedback.svc.transfer", "feedback.svc.plugin", "feedback.svc.usb",
    "feedback.svc.hsmauth", "feedback.svc.otp",
};
static_assert(std::size(kServiceKeys) == FEEDBACK_SVC_COUNT, "one label per service");

// Success and failure text keys, indexed by feedback_op_t. Credential checks,
// lock refusals and connections have texts of their own (resultText()).
struct OpKeys {
    const char* ok;
    const char* fail;
};
constexpr OpKeys kOpKeys[] = {
    {"feedback.sign.ok",       "feedback.sign.fail"},
    {"feedback.decrypt.ok",    "feedback.decrypt.fail"},
    {"feedback.auth.ok",       "feedback.auth.fail"},
    {"feedback.code.ok",       "feedback.code.fail"},
    {"feedback.register.ok",   "feedback.register.fail"},
    {"feedback.verify.ok",     "feedback.verify.wrong"},
    {"feedback.change_pin.ok", "feedback.change_pin.fail"},
    {"feedback.key_create.ok", "feedback.key_create.fail"},
    {"feedback.key_import.ok", "feedback.key_import.fail"},
    {"feedback.key_delete.ok", "feedback.key_delete.fail"},
    {"feedback.reset.ok",      "feedback.reset.fail"},
    {"feedback.settings.ok",   "feedback.settings.fail"},
    {"feedback.export.ok",     "feedback.export.fail"},
    {"feedback.import.ok",     "feedback.import.fail"},
    {"feedback.receive.ok",    "feedback.receive.fail"},
    {"feedback.lock_refused",  "feedback.lock_refused"},
    {"feedback.connect",       "feedback.connect"},
    {"feedback.policy.ok",     "feedback.policy.fail"},
    {"feedback.key_update.ok", "feedback.key_update.fail"},
    {"feedback.key_software",  "feedback.key_import.fail"},
    {"feedback.run.fail",      "feedback.run.fail"},
};
static_assert(std::size(kOpKeys) == FEEDBACK_OP_COUNT, "one text pair per operation");

// A report stays on screen this long after the panel refresh that shows it.
constexpr uint32_t kShowMs = 2500;
// The same for a FEEDBACK_OP_KEY_SOFTWARE warning.
constexpr uint32_t kWarningShowMs = 5000;

enum class Phase : uint8_t { IDLE, WAIT_REFRESH, HOLD };

// Toast of the current report; nothing but the presenter closes it.
ToastView s_toast;
core::FeedbackItem s_current;
Phase s_phase = Phase::IDLE;
// The current report lost its toast (closed by a lock, a language change)
// before its time was up and waits to be shown again.
bool s_reshow = false;
// Another modal lies above the toast of the current report.
bool s_covered = false;
FeedbackPacer s_pacer;
// The input pause of s_pacer runs, as of the last tick.
bool s_paused = false;
uint32_t s_refreshTarget = 0;
uint32_t s_holdStartMs = 0;

ToastView s_mscIndicator;
// Host writes run: STARTED seen, STOPPED not yet.
bool s_mscWriting = false;

/** \brief Text key of an operation the user declined, cancelled or left unanswered, else nullptr. */
const char* unansweredKey(feedback_result_t result) {
    switch (result) {
        case FEEDBACK_DECLINED:  return "feedback.declined";
        case FEEDBACK_CANCELLED: return "feedback.cancelled";
        case FEEDBACK_NO_ANSWER: return "feedback.no_answer";
        default:                 return nullptr;
    }
}

/** \brief Writes the result text of \p item into \p out. */
void resultText(const core::FeedbackItem& item, char* out, size_t outSize) {
    if (const char* key = unansweredKey(item.result)) {
        snprintf(out, outSize, "%s", tr(key));
    } else if (item.op == FEEDBACK_OP_VERIFY && item.result == FEEDBACK_BLOCKED) {
        snprintf(out, outSize, "%s", tr("feedback.verify.blocked"));
    } else if (item.op == FEEDBACK_OP_VERIFY && item.result == FEEDBACK_WRONG &&
               item.remaining != FEEDBACK_REMAINING_UNKNOWN) {
        snprintf(out, outSize, tr("feedback.verify.wrong_n"), item.remaining);
    } else {
        const OpKeys& keys = kOpKeys[item.op];
        snprintf(out, outSize, "%s", tr(item.result == FEEDBACK_OK ? keys.ok : keys.fail));
    }
}

/** \brief Writes the services of a summary, comma separated, into \p out. */
void summaryServices(uint16_t services, char* out, size_t outSize) {
    size_t used = 0;
    out[0] = '\0';
    for (size_t svc = 0; svc < FEEDBACK_SVC_COUNT && used < outSize; svc++) {
        if ((services & (1u << svc)) == 0) continue;
        const int n = snprintf(out + used, outSize - used, "%s%s", used > 0 ? ", " : "",
                               tr(kServiceKeys[svc]));
        if (n < 0) break;
        used += static_cast<size_t>(n);
    }
}

/** \brief Writes the toast text of \p item: service and detail, then the result. */
void messageText(const core::FeedbackItem& item, char* out, size_t outSize) {
    const char* prefix = item.beforeRestart ? tr("feedback.before_restart") : "";
    const char* prefixBreak = item.beforeRestart ? "\n" : "";
    if (item.summaryCount > 0) {
        char services[kMessageMax];
        summaryServices(item.summaryServices, services, sizeof(services));
        char head[kMessageMax];
        snprintf(head, sizeof(head), tr("feedback.summary"), static_cast<unsigned>(item.summaryCount));
        snprintf(out, outSize, "%s%s%s\n%s", prefix, prefixBreak, head, services);
        return;
    }
    // A transfer names the received type by its i18n key, any other service
    // by text from outside.
    char detail[kMessageMax];
    if (item.service == FEEDBACK_SVC_TRANSFER && item.detail[0] != '\0') {
        snprintf(detail, sizeof(detail), "%s", tr(item.detail));
    } else {
        core::cp437::displaySafe(item.detail, detail, sizeof(detail));
    }
    char result[kMessageMax];
    resultText(item, result, sizeof(result));
    const char* label = tr(kServiceKeys[item.service]);
    if (item.service == FEEDBACK_SVC_PLUGIN && detail[0] != '\0') {
        snprintf(out, outSize, "%s%s%s:\n%s", prefix, prefixBreak, detail, result);
    } else if (item.service == FEEDBACK_SVC_TRANSFER && detail[0] != '\0') {
        // The type name of a transfer takes a line of its own.
        snprintf(out, outSize, "%s%s%s:\n%s\n%s", prefix, prefixBreak, label, detail, result);
    } else if (detail[0] != '\0') {
        snprintf(out, outSize, "%s%s%s %s:\n%s", prefix, prefixBreak, label, detail, result);
    } else {
        snprintf(out, outSize, "%s%s%s:\n%s", prefix, prefixBreak, label, result);
    }
}

ToastView::Icon iconFor(const core::FeedbackItem& item) {
    if (item.op == FEEDBACK_OP_CONNECT) return ToastView::Icon::INFO;
    if (item.summaryCount > 0 || item.op == FEEDBACK_OP_KEY_SOFTWARE) return ToastView::Icon::ALERT;
    if (unansweredKey(item.result)) return ToastView::Icon::INFO;
    return item.result == FEEDBACK_OK ? ToastView::Icon::SUCCESS : ToastView::Icon::ERROR;
}

/**
 * \brief Another view holds the screen: an exclusive prompt, a toast that ends
 *        by itself or a frame animation (FrameSequencer), such as the padlock
 *        animation.
 */
bool screenBusy() {
    return !feedbackScreenFree(ViewStack::instance().exclusiveOwner() != nullptr,
                               FrameSequencer::anyRunning(), isTimedToastShown());
}

/** \brief Whether a report waits for display, also while it is held back. */
bool reportPending() {
    if (s_phase != Phase::IDLE && !ViewStack::instance().isTopModal(&s_toast)) return false;
    return s_reshow || core::Feedback::instance().waiting();
}

/** \brief Shows the current report; its time starts once the panel shows it. */
void showCurrent(uint32_t nowMs) {
    s_pacer.shown(nowMs);
    char message[kMessageMax];
    messageText(s_current, message, sizeof(message));
    s_toast.init(message, iconFor(s_current), 0, false);
    auto& stack = ViewStack::instance();
    stack.showModal(&s_toast);
    stack.render();
    core::Feedback::instance().drawn(s_current.seq);
    hal::IDisplay* display = hal::getDisplayInstance();
    s_refreshTarget = display ? display->refreshesRequested() : 0;
    s_reshow = false;
    s_covered = false;
    s_phase = Phase::WAIT_REFRESH;
}

/** \brief Advances the current report: refresh seen, time up, covered or lost. */
void advanceCurrent(uint32_t nowMs) {
    auto& stack = ViewStack::instance();
    if (stack.isPinEntryOpen() && stack.isModalShown(&s_toast)) {
        stack.removeModal(&s_toast);
        stack.render();
    }
    if (!stack.isModalShown(&s_toast)) {
        s_pacer.ended(nowMs);
        s_reshow = true;
        s_phase = Phase::IDLE;
        return;
    }
    if (!stack.isTopModal(&s_toast)) {
        s_covered = true;
        return;
    }
    if (s_covered) {
        // Another modal covered the toast: its time starts again once the
        // panel shows it uncovered.
        s_covered = false;
        hal::IDisplay* display = hal::getDisplayInstance();
        s_refreshTarget = display ? display->refreshesRequested() : 0;
        s_phase = Phase::WAIT_REFRESH;
    }
    if (s_phase == Phase::WAIT_REFRESH) {
        hal::IDisplay* display = hal::getDisplayInstance();
        const uint32_t completed = display ? display->refreshesCompleted() : s_refreshTarget;
        if (static_cast<int32_t>(completed - s_refreshTarget) < 0) return;
        core::Feedback::instance().refreshed(s_current.seq);
        s_holdStartMs = nowMs;
        s_phase = Phase::HOLD;
        return;
    }
    if (nowMs - s_holdStartMs < (s_current.op == FEEDBACK_OP_KEY_SOFTWARE ? kWarningShowMs : kShowMs)) return;
    stack.removeModal(&s_toast);
    stack.render();
    core::Feedback::instance().done(s_current);
    s_pacer.ended(nowMs);
    s_phase = Phase::IDLE;
}

/** \brief Shows the USB drive write indicator. */
void showMscIndicator() {
    auto& stack = ViewStack::instance();
    s_mscIndicator.init(tr("feedback.msc_writing"), ToastView::Icon::TASK, 0);
    stack.showModal(&s_mscIndicator);
    // A report on screen stays above the indicator.
    if (s_phase != Phase::IDLE && stack.isModalShown(&s_toast)) stack.showModal(&s_toast);
    stack.render();
}

/**
 * \brief Shows or hides the USB drive write indicator. An indicator closed by
 *        anything but a Y or N press (a lock, a language change) is shown
 *        again while the writes run and the badge is unlocked; a locked badge
 *        presents no USB drive medium.
 */
void updateMscIndicator(uint32_t nowMs) {
    auto& stack = ViewStack::instance();
    switch (core::Feedback::instance().mscWrites().poll(nowMs)) {
        case core::MscWriteIndicator::Change::STARTED:
            s_mscWriting = true;
            showMscIndicator();
            break;
        case core::MscWriteIndicator::Change::STOPPED:
            s_mscWriting = false;
            stack.removeModal(&s_mscIndicator);
            stack.render();
            break;
        case core::MscWriteIndicator::Change::NONE:
            if (s_mscWriting && !stack.isModalShown(&s_mscIndicator) && !s_mscIndicator.isExpired() &&
                !core::ModuleRegistry::instance().isLocked()) {
                showMscIndicator();
            }
            break;
    }
}

} // namespace

void feedbackPresenterInit() {
    I18n::instance().registerEnglishTable(kStrings, std::size(kStrings));
}

void feedbackPresenterTick(uint32_t nowMs) {
    s_paused = !s_pacer.mayShow(nowMs);
    if (ViewStack::instance().exclusiveOwner() == nullptr) updateMscIndicator(nowMs);
    if (s_phase != Phase::IDLE) {
        advanceCurrent(nowMs);
        return;
    }
    if (s_paused || screenBusy() || ViewStack::instance().isPinEntryOpen()) return;
    if (s_reshow || core::Feedback::instance().take(&s_current)) showCurrent(nowMs);
}

bool feedbackReportWaiting() {
    return !s_paused && !ViewStack::instance().isPinEntryOpen() && reportPending();
}

bool noticeScreenFree() {
    auto& stack = ViewStack::instance();
    return !stack.hasModal() && stack.exclusiveOwner() == nullptr &&
           !FrameSequencer::anyRunning() && !reportPending();
}

bool feedbackUsbDataActive() {
    return core::Feedback::instance().usbData();
}

} // namespace cdc::ui
