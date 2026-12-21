/**
 * \file host_api_key.cpp
 * \brief Key access host API: SSH login signatures with the badge's existing
 *        OpenPGP AUT key and FIDO2 "ssh:" resident credentials, and adding
 *        TOTP entries to the 2FA store.
 *
 * Both reach the secure element, so they share one consent flow: a request of
 * either kind is queued, confirmed with Y on a firmware screen and, where the
 * key asks for it (always for a TOTP entry), the PIN typed into a firmware
 * PIN view. One request of either kind runs at a time.
 *
 * The modules that own the keys provide them as cdc::core::ISshKeySource; this
 * file reaches them only through ServiceRegistry. A plugin gets public keys and
 * signatures over SSH publickey userauth requests that name the chosen key
 * (SshAuthBlob.h), nothing else. Every signature needs Y on a firmware screen
 * and, where the key asks for it, the PIN typed into a firmware PIN view; the
 * plugin never sees a PIN. One request runs at a time.
 *
 * Tasks: host_key_list, host_key_sign and host_key_sign_result run in a plugin
 * call (plugin call lock). host_key_sign only queues the request; the main
 * task opens and closes every screen (plg_key_main_pump, the view callbacks)
 * and also carries out an abort that plg_key_access_abort requested. The
 * screens hold the ViewStack's exclusive ownership while shown, so no other
 * view or modal covers them; the badge lock and a long N cancel them through
 * the exclusive cancel. `s_lock` guards the request's owner, phase, outcome
 * and the cooldown; the key and the message are written only while no
 * request runs.
 */

#include "plugin_manager/host_api.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginUiState.h"
#include "SshAuthBlob.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/ISshKeySource.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/PinManager.h"
#include "cdc_core/ServiceRegistry.h"
#include "cdc_core/feedback_report.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/InfoView.h"
#include "cdc_views/PasswordT9View.h"
#include "cdc_views/PinEntryView.h"
#include "cdc_views/ToastView.h"
#include "mod_2fa/OathStore.h"

#include <mbedtls/platform_util.h>
#include <esp_attr.h>
#include <esp_timer.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace pm = cdc::plugin_manager;
namespace core = cdc::core;
namespace ui = cdc::ui;
namespace ssh = cdc::plugin_manager::ssh;

extern "C" void* plg_get_active_plugin(void);

namespace {

/// Time the user has on each screen, and a queued request waits at most.
constexpr uint64_t STEP_TIMEOUT_MS = 90000;
/// After a request ended without a signature, the plugin waits this long.
constexpr uint64_t RETRY_COOLDOWN_MS = 10000;
/// host_key_list asks the key sources at most this often per plugin.
constexpr uint64_t LIST_MIN_INTERVAL_MS = 1000;
/// Longest OpenPGP PW1 (OPENPGP_PIN_MAX_LEN).
constexpr uint16_t GPG_PIN_MAX = 16;
constexpr size_t NAME_BYTES = 48;
constexpr size_t TITLE_BYTES = 48;
constexpr size_t TEXT_BYTES = 320;
/// Longest Base32 secret host_key_totp_add takes: 64 bytes need 103 digits, plus padding and spaces.
constexpr size_t TOTP_SECRET_CHARS = 128;


uint64_t nowMs()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000);
}

/// The keys of the last host_key_list; index = list position.
struct Snapshot {
    const void* plugin = nullptr;
    uint64_t takenMs = 0;
    size_t count = 0;
    uint8_t sources[HOST_KEY_LIST_MAX] = {};
    core::ISshKeySource* providers[HOST_KEY_LIST_MAX] = {};
};
EXT_RAM_BSS_ATTR core::SshKey s_keys[HOST_KEY_LIST_MAX];
Snapshot s_snap;

enum class Phase : uint8_t { IDLE, QUEUED, ASKING, DONE };
enum class Kind : uint8_t { SSH_SIGN, TOTP_ADD, TOTP_EDIT, TOTP_DELETE };

/// The TOTP entry of a TOTP_* request: the new fields for ADD and EDIT, the
/// current label and issuer for DELETE.
struct TotpRequest {
    uint16_t slot = 0;  ///< Entry of EDIT and DELETE
    char name[cdc::mod_2fa::OATH_NAME_LEN + 1] = {};
    char issuer[cdc::mod_2fa::OATH_ISSUER_LEN + 1] = {};
    char secret[TOTP_SECRET_CHARS + 1] = {};  ///< Base32, wiped when the request ends; empty keeps it (EDIT)
    uint8_t digits = 0;
    uint32_t period = 0;
    uint8_t algorithm = 0;
};

/// The one request, of either kind.
struct Flow {
    std::atomic<Phase> phase{Phase::IDLE};
    Kind kind = Kind::SSH_SIGN;
    const void* plugin = nullptr;  ///< Requester; nullptr once it stopped
    uint32_t actionId = 0;
    uint8_t source = 0;
    core::ISshKeySource* provider = nullptr;
    core::SshKey key;
    uint8_t msg[ssh::MSG_MAX] = {};
    size_t msgLen = 0;
    char user[ssh::USER_MAX + 1] = {};
    char name[NAME_BYTES] = {};  ///< Plugin name, UTF-8
    char id[NAME_BYTES] = {};    ///< Plugin id
    uint64_t queuedMs = 0;
    bool shown = false;
    uint8_t status = HOST_KEY_STATUS_FAILED;
    core::SshSignature sig;
    bool notified = false;
    char cooldownId[NAME_BYTES] = {};  ///< Plugin id refused until cooldownUntilMs
    uint64_t cooldownUntilMs = 0;
    TotpRequest totp;
    bool storeReported = false;  ///< The 2FA store reported the operation itself
};

Flow s_flow;
std::mutex s_lock;
std::atomic<bool> s_abort{false};

void onStepTimeout(ui::IView* view);
void onExclusiveCancel();

/// A firmware view that ends the request after STEP_TIMEOUT_MS on screen.
template <class View>
class TimedView : public View {
public:
    void arm() { armed_ = true; started_ = false; }
    void disarm() { armed_ = false; }

    void onTick(uint32_t now) override
    {
        View::onTick(now);
        if (!armed_) return;
        if (!started_) {
            started_ = true;
            startMs_ = now;
        } else if (now - startMs_ >= STEP_TIMEOUT_MS) {
            armed_ = false;
            onStepTimeout(this);
        }
    }

private:
    bool armed_ = false;
    bool started_ = false;
    uint32_t startMs_ = 0;
};

TimedView<ui::InfoView> s_confirmView;
TimedView<ui::PasswordT9View> s_gpgPinView;
TimedView<ui::PinEntryView> s_badgePinView;
/// The screen of the running request; main task only.
ui::IView* s_shown = nullptr;
char s_pinTitle[TITLE_BYTES];
/// Outcome of the sign, or of the PIN check of a TOTP_ADD, the badge PIN view's verify callback ran.
core::SshSignStatus s_badgeSignStatus = core::SshSignStatus::FAILED;
core::SshSignature s_badgeSig;

pm::Plugin* activePlugin()
{
    return static_cast<pm::Plugin*>(plg_get_active_plugin());
}

bool keyAccessAllowed()
{
    pm::Plugin* p = activePlugin();
    return p && p->manifest().capabilities.key_access;
}

uint8_t hostAlgo(core::SshKeyAlgo algo)
{
    switch (algo) {
        case core::SshKeyAlgo::ED25519:    return HOST_KEY_ALG_ED25519;
        case core::SshKeyAlgo::SK_ED25519: return HOST_KEY_ALG_SK_ED25519;
        case core::SshKeyAlgo::SK_P256:    return HOST_KEY_ALG_SK_P256;
    }
    return HOST_KEY_ALG_RSA;
}

struct Source {
    core::ServiceType type;
    uint8_t id;
};
constexpr Source SOURCES[] = {
    {core::ServiceType::SSH_KEY_GPG, HOST_KEY_SRC_GPG_AUT},
    {core::ServiceType::SSH_KEY_FIDO2, HOST_KEY_SRC_FIDO2},
};

core::ISshKeySource* provider(const Source& s)
{
    return core::ServiceRegistry::instance().request<core::ISshKeySource>(s.type);
}

/// True while a USB host request of a key source waits for the badge user.
bool usbRequestPending()
{
    for (const Source& s : SOURCES) {
        core::ISshKeySource* p = provider(s);
        if (p && p->usbRequestPending()) return true;
    }
    return false;
}

/// Refills the snapshot for `plugin` from the key sources. \return false while one is busy.
bool refreshSnapshot(const void* plugin)
{
    size_t n = 0;
    for (const Source& s : SOURCES) {
        core::ISshKeySource* p = provider(s);
        if (!p) continue;
        size_t got = 0;
        if (!p->sshKeys(s_keys + n, HOST_KEY_LIST_MAX - n, got)) return false;
        for (size_t i = n; i < n + got; ++i) {
            s_snap.sources[i] = s.id;
            s_snap.providers[i] = p;
        }
        n += got;
    }
    std::lock_guard<std::mutex> guard(s_lock);
    s_snap.count = n;
    s_snap.takenMs = nowMs();
    s_snap.plugin = plugin;
    return true;
}

/// Takes `view` off the stack and releases the stack if it holds it.
void dropView(ui::IView* view)
{
    if (!view) return;
    auto& vs = ui::ViewStack::instance();
    if (vs.current() == view) {
        vs.pop();
    } else {
        vs.remove(view);
    }
    if (vs.exclusiveOwner() == view) vs.releaseExclusive(view);
    // The key that closed the screen, and any key pressed while it was shown,
    // stay with the system: none reaches the plugin view below.
    vs.ignoreKeysUntilRelease();
    if (s_shown == view) s_shown = nullptr;
}

/// True when `view` is the screen of the running request; otherwise takes it off the stack.
bool stepIs(ui::IView* view)
{
    if (s_flow.phase.load() == Phase::ASKING && s_shown == view && !s_abort.load()) return true;
    dropView(view);
    return false;
}

/// Shows `view` as the request's screen: exclusive, freshly refreshed in full,
/// taking only keys pressed after the panel shows it.
bool showStep(ui::IView* view)
{
    auto& vs = ui::ViewStack::instance();
    if (!vs.acquireExclusive(view, onExclusiveCancel)) return false;
    // Held exclusively, the stack shows no new modal; one shown before must go first.
    if (vs.hasModal()) {
        vs.releaseExclusive(view);
        return false;
    }
    s_shown = view;
    vs.forceRefresh(cdc::hal::RefreshMode::FULL);
    if (!vs.pushPrompt(view)) {
        vs.releaseExclusive(view);
        s_shown = nullptr;
        return false;
    }
    return true;
}

/// Takes the request's screen off the stack and releases the stack.
void closeStep()
{
    s_confirmView.disarm();
    s_gpgPinView.disarm();
    s_badgePinView.disarm();
    dropView(s_shown);
}

feedback_result_t feedbackResult(uint8_t status)
{
    switch (status) {
        case HOST_KEY_STATUS_OK:          return FEEDBACK_OK;
        case HOST_KEY_STATUS_PIN_BLOCKED: return FEEDBACK_BLOCKED;
        case HOST_KEY_STATUS_DECLINED:    return FEEDBACK_DECLINED;
        case HOST_KEY_STATUS_CANCELLED:   return FEEDBACK_CANCELLED;
        case HOST_KEY_STATUS_TIMEOUT:     return FEEDBACK_NO_ANSWER;
        default:                        return FEEDBACK_FAILED;
    }
}

/// Ends the request (main task): its screen goes, one feedback report for a
/// request the user was asked, the outcome for the plugin, a cooldown after
/// an outcome without signature.
void finish(uint8_t status, const core::SshSignature* sig = nullptr)
{
    closeStep();
    mbedtls_platform_zeroize(s_flow.msg, sizeof(s_flow.msg));
    s_flow.msgLen = 0;
    mbedtls_platform_zeroize(&s_flow.totp, sizeof(s_flow.totp));
    if (s_flow.kind != Kind::SSH_SIGN) {
        if (s_flow.shown && !s_flow.storeReported) {
            const feedback_op_t op = s_flow.kind == Kind::TOTP_ADD    ? FEEDBACK_OP_KEY_CREATE
                                   : s_flow.kind == Kind::TOTP_DELETE ? FEEDBACK_OP_KEY_DELETE
                                                                      : FEEDBACK_OP_SETTINGS;
            feedback_report_detail(FEEDBACK_SVC_OATH, op, feedbackResult(status), s_flow.name);
        }
    } else if (s_flow.shown) {
        feedback_report_detail(s_flow.source == HOST_KEY_SRC_GPG_AUT ? FEEDBACK_SVC_GPG : FEEDBACK_SVC_FIDO2,
                               FEEDBACK_OP_AUTHENTICATE, feedbackResult(status), s_flow.name);
    }
    std::lock_guard<std::mutex> guard(s_lock);
    if (status != HOST_KEY_STATUS_OK) {
        std::memcpy(s_flow.cooldownId, s_flow.id, sizeof(s_flow.cooldownId));
        s_flow.cooldownUntilMs = nowMs() + RETRY_COOLDOWN_MS;
    }
    if (!s_flow.plugin) {
        s_flow.sig = {};
        s_flow.phase.store(Phase::IDLE);
        return;
    }
    s_flow.status = status;
    s_flow.sig = sig ? *sig : core::SshSignature{};
    s_flow.notified = false;
    s_flow.phase.store(Phase::DONE, std::memory_order_release);
}

void finishSigned(core::SshSignStatus st, const core::SshSignature& sig)
{
    switch (st) {
        case core::SshSignStatus::OK:          finish(HOST_KEY_STATUS_OK, &sig); break;
        case core::SshSignStatus::PIN_BLOCKED: finish(HOST_KEY_STATUS_PIN_BLOCKED); break;
        default:                               finish(HOST_KEY_STATUS_FAILED); break;
    }
}

core::SshSignStatus signWith(const char* pin, core::SshSignature& sig, uint8_t& retries)
{
    return s_flow.provider->sshSign(s_flow.key, pin, s_flow.msg, s_flow.msgLen, sig, retries);
}

void onStepTimeout(ui::IView* view)
{
    if (stepIs(view)) finish(HOST_KEY_STATUS_TIMEOUT);
}

/// Long N on a request screen, the badge lock, or another system path clearing the stack.
void onExclusiveCancel()
{
    auto* owner = static_cast<ui::IView*>(const_cast<void*>(ui::ViewStack::instance().exclusiveOwner()));
    if (stepIs(owner)) finish(HOST_KEY_STATUS_CANCELLED);
}

void askGpgPin(int retriesLeft);

// The view popped itself before this runs; it keeps the stack exclusively
// until closeStep(), so the plugin gets no focus while the PIN is checked.
void onGpgPinSave(const char* pin)
{
    if (!stepIs(&s_gpgPinView)) return;
    core::SshSignature sig;
    uint8_t retries = 0;
    const core::SshSignStatus st = signWith(pin, sig, retries);
    closeStep();
    if (st == core::SshSignStatus::WRONG_PIN) {
        askGpgPin(retries);
        return;
    }
    finishSigned(st, sig);
}

void onGpgPinCancel()
{
    if (stepIs(&s_gpgPinView)) finish(HOST_KEY_STATUS_CANCELLED);
}

/// Shows the OpenPGP PW1 entry; `retriesLeft` >= 0 after a wrong PW1.
void askGpgPin(int retriesLeft)
{
    if (retriesLeft < 0) {
        std::snprintf(s_pinTitle, sizeof(s_pinTitle), "%s", ui::tr("core.ssh_gpg_pin"));
    } else {
        std::snprintf(s_pinTitle, sizeof(s_pinTitle), "%s (%d)", ui::tr("core.wrong_pin"), retriesLeft);
    }
    s_gpgPinView.init(s_pinTitle, nullptr, GPG_PIN_MAX);
    s_gpgPinView.setOnSave(onGpgPinSave);
    s_gpgPinView.setOnCancel(onGpgPinCancel);
    s_gpgPinView.arm();
    if (!showStep(&s_gpgPinView)) finish(HOST_KEY_STATUS_CANCELLED);
}

bool onBadgePinVerify(const char* pin)
{
    if (!stepIs(&s_badgePinView)) {
        s_badgeSignStatus = core::SshSignStatus::FAILED;
        return true;
    }
    if (s_flow.kind != Kind::SSH_SIGN) {
        const bool ok = core::PinManager::instance().verifyBadgePin(pin, core::PinManager::PinInput::KEYPAD);
        s_badgeSignStatus = ok ? core::SshSignStatus::OK : core::SshSignStatus::WRONG_PIN;
        return ok;
    }
    uint8_t retries = 0;
    s_badgeSignStatus = signWith(pin, s_badgeSig, retries);
    return s_badgeSignStatus != core::SshSignStatus::WRONG_PIN &&
           s_badgeSignStatus != core::SshSignStatus::PIN_BLOCKED;
}

/// Carries out the TOTP_* request the user confirmed (main task). EDIT and
/// DELETE check the plugin's ownership again: the entry may have changed
/// since the request was queued.
void runTotp()
{
    namespace m2 = cdc::mod_2fa;
    auto& store = m2::OathStore::instance();
    const TotpRequest& t = s_flow.totp;
    const auto totp = static_cast<uint8_t>(m2::OathType::TOTP);
    const char* issuer = t.issuer[0] ? t.issuer : nullptr;
    bool ok = false;
    switch (s_flow.kind) {
        case Kind::TOTP_ADD: {
            uint16_t slot = 0;
            if (store.findOathAccount(t.name, issuer, &slot)) break;  // label and issuer taken
            s_flow.storeReported = true;
            ok = store.addAccount(totp, t.name, issuer, t.secret, t.digits, t.period, t.algorithm, 0) &&
                 store.findOathAccount(t.name, issuer, &slot) && store.setOwner(slot, s_flow.id);
            break;
        }
        case Kind::TOTP_EDIT: {
            uint16_t other = 0;
            if (!store.isOwnedBy(t.slot, s_flow.id)) break;
            if (store.findOathAccount(t.name, issuer, &other) && other != t.slot) break;  // label and issuer taken
            if (t.secret[0]) {
                ok = store.updateAccount(t.slot, totp, t.name, issuer, t.secret, t.digits, t.period, t.algorithm, 0);
            } else {
                m2::OathEntry current = {};
                ok = store.readAccount(t.slot, &current) &&
                     store.updateAccountRaw(t.slot, totp, t.name, issuer, current.secret, current.secretLen,
                                            t.digits, t.period, t.algorithm, 0);
                mbedtls_platform_zeroize(&current, sizeof(current));
            }
            ok = ok && store.setOwner(t.slot, s_flow.id);
            break;
        }
        case Kind::TOTP_DELETE:
            if (!store.isOwnedBy(t.slot, s_flow.id)) break;
            s_flow.storeReported = true;
            ok = store.deleteAccount(t.slot);
            break;
        case Kind::SSH_SIGN:
            break;
    }
    finish(ok ? HOST_KEY_STATUS_OK : HOST_KEY_STATUS_FAILED);
}

void onBadgePinSuccess()
{
    if (stepIs(&s_badgePinView)) {
        if (s_flow.kind != Kind::SSH_SIGN) {
            runTotp();
        } else {
            finishSigned(s_badgeSignStatus, s_badgeSig);
        }
    }
    s_badgeSig = {};
}

void onBadgePinFailure(bool lockedOut)
{
    if (stepIs(&s_badgePinView) && lockedOut) finish(HOST_KEY_STATUS_PIN_BLOCKED);
}

void onBadgePinCancel()
{
    if (stepIs(&s_badgePinView)) finish(HOST_KEY_STATUS_CANCELLED);
}

/// Shows the badge PIN entry for FIDO2 user verification.
void askBadgePin()
{
    using core::PinManager;
    std::snprintf(s_pinTitle, sizeof(s_pinTitle), "%s", ui::tr("core.ssh_badge_pin"));
    s_badgePinView.init(s_pinTitle, PinManager::BADGE_PIN_MAX, 0);
    s_badgePinView.setBadgePinBound(true);
    s_badgePinView.setMinLength(PinManager::BADGE_PIN_MIN);
    s_badgePinView.setOnVerify(onBadgePinVerify);
    s_badgePinView.setOnSuccess(onBadgePinSuccess);
    s_badgePinView.setOnCancel(onBadgePinCancel);
    s_badgePinView.setOnFailure(onBadgePinFailure);
    s_badgePinView.arm();
    if (!showStep(&s_badgePinView)) finish(HOST_KEY_STATUS_CANCELLED);
}

void onConfirmYes(void*)
{
    if (!stepIs(&s_confirmView)) return;
    if (s_flow.kind != Kind::SSH_SIGN) {
        closeStep();
        askBadgePin();
    } else if (!s_flow.key.pinRequired) {
        // The confirmation stays shown, exclusively, while the key signs.
        core::SshSignature sig;
        uint8_t retries = 0;
        finishSigned(signWith(nullptr, sig, retries), sig);
    } else if (s_flow.key.pinBlocked) {
        finish(HOST_KEY_STATUS_PIN_BLOCKED);
    } else {
        closeStep();
        if (s_flow.source == HOST_KEY_SRC_GPG_AUT) {
            askGpgPin(-1);
        } else {
            askBadgePin();
        }
    }
}

void onConfirmNo(void*)
{
    if (stepIs(&s_confirmView)) finish(HOST_KEY_STATUS_DECLINED);
}

/// Shows the confirmation of a TOTP_* request: the account, the issuer, then the plugin.
bool askTotpConfirm()
{
    char name[NAME_BYTES];
    char id[NAME_BYTES];
    char account[cdc::mod_2fa::OATH_NAME_LEN + 1];
    char issuer[cdc::mod_2fa::OATH_ISSUER_LEN + 1];
    core::cp437::displaySafe(s_flow.name, name, sizeof(name));
    core::cp437::displaySafe(s_flow.id, id, sizeof(id));
    core::cp437::displaySafe(s_flow.totp.name, account, sizeof(account));
    core::cp437::displaySafe(s_flow.totp.issuer[0] ? s_flow.totp.issuer : "-", issuer, sizeof(issuer));
    char text[TEXT_BYTES];
    ssh::buildPrompt({ui::tr("core.totp_account"), account, ui::tr("core.totp_issuer"), issuer,
                      ui::tr("core.ssh_plugin"), name, id},
                     text, sizeof(text));
    const char* title = s_flow.kind == Kind::TOTP_ADD    ? "core.totp_add_title"
                      : s_flow.kind == Kind::TOTP_DELETE ? "core.totp_delete_title"
                                                         : "core.totp_edit_title";
    s_confirmView.init(ui::tr(title), text);
    s_confirmView.setHint(ui::tr("core.hint_approve_deny"));
    s_confirmView.setYesNoCallbacks(onConfirmYes, onConfirmNo);
    s_confirmView.arm();
    return showStep(&s_confirmView);
}

/// Shows the confirmation: the key first, then the user, then the plugin.
bool askConfirm()
{
    char name[NAME_BYTES];
    char user[ssh::USER_MAX + 1];
    char app[core::SshKey::APP_MAX];
    char id[NAME_BYTES];
    core::cp437::displaySafe(s_flow.name, name, sizeof(name));
    core::cp437::displaySafe(s_flow.id, id, sizeof(id));
    core::cp437::displaySafe(s_flow.user, user, sizeof(user));
    core::cp437::displaySafe(s_flow.key.application, app, sizeof(app));
    char text[TEXT_BYTES];
    const bool gpg = s_flow.source == HOST_KEY_SRC_GPG_AUT;
    ssh::buildPrompt({ui::tr(gpg ? "core.ssh_key_gpg" : "core.ssh_key_fido2"), gpg ? "" : app,
                      ui::tr("core.ssh_login_as"), user, ui::tr("core.ssh_plugin"), name, id},
                     text, sizeof(text));
    s_confirmView.init(ui::tr("core.ssh_login_title"), text);
    s_confirmView.setHint(ui::tr("core.hint_approve_deny"));
    s_confirmView.setYesNoCallbacks(onConfirmYes, onConfirmNo);
    s_confirmView.arm();
    return showStep(&s_confirmView);
}

/// Carries out a requested abort (main task): the screens go, nothing is reported to the plugin.
void abortNow()
{
    closeStep();
    const Phase phase = s_flow.phase.load();
    if (phase == Phase::QUEUED || phase == Phase::ASKING) finish(HOST_KEY_STATUS_CANCELLED);
}

/// Opens the confirmation of a queued request once nothing covers it (main task).
void showQueued()
{
    const void* plugin;
    {
        std::lock_guard<std::mutex> guard(s_lock);
        plugin = s_flow.plugin;
    }
    if (core::ModuleRegistry::instance().isLocked() ||
        !pm::PluginManager::instance().isForeground(static_cast<const pm::Plugin*>(plugin))) {
        finish(HOST_KEY_STATUS_CANCELLED);
        return;
    }
    auto& vs = ui::ViewStack::instance();
    if (vs.hasModal() || vs.exclusiveOwner() || usbRequestPending()) {
        if (nowMs() - s_flow.queuedMs >= STEP_TIMEOUT_MS) finish(HOST_KEY_STATUS_TIMEOUT);
        return;
    }
    s_flow.phase.store(Phase::ASKING);
    if (!(s_flow.kind != Kind::SSH_SIGN ? askTotpConfirm() : askConfirm())) {
        finish(HOST_KEY_STATUS_CANCELLED);
        return;
    }
    s_flow.shown = true;
}

/// Name and id of the calling plugin, UTF-8.
void callerName(char* name, size_t nameSize, char* id, size_t idSize)
{
    if (host_i18n_tr_meta("name", name, nameSize) <= 0) name[0] = '\0';
    std::snprintf(id, idSize, "%s", activePlugin()->id().c_str());
}

/// HOST_OK when the calling plugin may start a request now (plugin call).
int requestGate()
{
    auto& vs = ui::ViewStack::instance();
    // A notice over the plugin's view only delays the prompt (showQueued()); a
    // toast that waits for a key does not end by itself.
    if (!pm::PluginUiState::callerMayUseUi() || !pm::PluginUiState::instance().ownsView(vs.pluginTopLayer()) ||
        (ui::isToastShown() && !ui::isTimedToastShown()) || vs.exclusiveOwner() || usbRequestPending()) {
        return HOST_ERR_BUSY;
    }
    return HOST_OK;
}

/// HOST_OK when no request runs and `plugin` is outside its cooldown.
int requestSlotFree(const pm::Plugin* plugin)
{
    std::lock_guard<std::mutex> guard(s_lock);
    const Phase phase = s_flow.phase.load();
    if (phase == Phase::QUEUED || phase == Phase::ASKING || s_abort.load()) return HOST_ERR_BUSY;
    if (nowMs() < s_flow.cooldownUntilMs && plugin->id() == s_flow.cooldownId) return HOST_ERR_COOLDOWN;
    return HOST_OK;
}

/// Queues a request whose kind-specific fields the caller filled. No request
/// runs: the main task reads the fields only once the phase is QUEUED.
void queueRequest(pm::Plugin* plugin, Kind kind, uint32_t actionId)
{
    s_flow.kind = kind;
    s_flow.actionId = actionId;
    s_flow.storeReported = false;
    callerName(s_flow.name, sizeof(s_flow.name), s_flow.id, sizeof(s_flow.id));
    s_flow.shown = false;
    s_flow.queuedMs = nowMs();
    std::lock_guard<std::mutex> guard(s_lock);
    s_flow.plugin = plugin;
    s_flow.sig = {};
    s_flow.phase.store(Phase::QUEUED, std::memory_order_release);
}

/// Checks the format of the fields of an ADD or EDIT (`secret` nullptr keeps
/// the stored one). Whether another entry has this label and issuer is
/// checked only after the user confirmed (runTotp), so a plugin cannot probe
/// the store for accounts.
int checkTotpFields(const char* name, const char* issuer, const char* secret, uint8_t digits,
                    uint32_t period, uint8_t algorithm)
{
    if (!name || !issuer) return HOST_ERR_INVALID_ARG;
    if (secret && std::strlen(secret) > TOTP_SECRET_CHARS) return HOST_ERR_INVALID_ARG;
    auto& store = cdc::mod_2fa::OathStore::instance();
    const char* issuerOrNull = issuer[0] ? issuer : nullptr;
    if (!store.validateAccount(static_cast<uint8_t>(cdc::mod_2fa::OathType::TOTP), name, issuerOrNull,
                               secret, digits, period, algorithm)) {
        return HOST_ERR_INVALID_ARG;
    }
    return HOST_OK;
}

/// Fills the request's TOTP fields.
void setTotpRequest(uint16_t slot, const char* name, const char* issuer, const char* secret,
                    uint8_t digits, uint32_t period, uint8_t algorithm)
{
    TotpRequest& t = s_flow.totp;
    t.slot = slot;
    std::snprintf(t.name, sizeof(t.name), "%s", name);
    std::snprintf(t.issuer, sizeof(t.issuer), "%s", issuer);
    std::snprintf(t.secret, sizeof(t.secret), "%s", secret);
    t.digits = digits;
    t.period = period;
    t.algorithm = algorithm;
}

}  // namespace

extern "C" {

int host_key_list(host_key_t* out, size_t* count)
{
    if (!count || (!out && *count > 0)) return HOST_ERR_INVALID_ARG;
    if (!keyAccessAllowed()) return HOST_ERR_NO_CAPABILITY;
    if (!pm::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    const void* plugin = activePlugin();
    if (s_snap.plugin != plugin || nowMs() - s_snap.takenMs >= LIST_MIN_INTERVAL_MS) {
        if (!refreshSnapshot(plugin)) return HOST_ERR_BUSY;
    }
    const size_t n = std::min(s_snap.count, *count);
    for (size_t i = 0; i < n; ++i) {
        host_key_t& k = out[i];
        k = {};
        k.source = s_snap.sources[i];
        k.algo = hostAlgo(s_keys[i].algo);
        k.pub_len = s_keys[i].pubLen;
        std::memcpy(k.pubkey, s_keys[i].pub, s_keys[i].pubLen);
        std::memcpy(k.application, s_keys[i].application, sizeof(k.application));
        k.application[sizeof(k.application) - 1] = '\0';
    }
    *count = n;
    return HOST_OK;
}

int host_key_sign(uint8_t source, uint32_t index, const uint8_t* msg, size_t len, uint32_t action_id)
{
    if (!keyAccessAllowed()) return HOST_ERR_NO_CAPABILITY;
    pm::Plugin* plugin = activePlugin();
    int rc = requestGate();
    if (rc != HOST_OK) return rc;
    ssh::UserauthRequest req;
    if (!ssh::parseUserauthRequest(msg, len, req)) return HOST_ERR_INVALID_ARG;
    if (s_snap.plugin != plugin || index >= s_snap.count || s_snap.sources[index] != source ||
        !ssh::requestMatchesKey(req, s_keys[index])) {
        return HOST_ERR_INVALID_ARG;
    }
    rc = requestSlotFree(plugin);
    if (rc != HOST_OK) return rc;
    s_flow.source = source;
    s_flow.provider = s_snap.providers[index];
    s_flow.key = s_keys[index];
    std::memcpy(s_flow.msg, msg, len);
    s_flow.msgLen = len;
    std::memcpy(s_flow.user, req.user.data, req.user.len);
    s_flow.user[req.user.len] = '\0';
    queueRequest(plugin, Kind::SSH_SIGN, action_id);
    return HOST_OK;
}

int host_key_totp_add(const char* name, const char* issuer, const char* secret_base32,
                      uint8_t digits, uint32_t period, uint8_t algorithm, uint32_t action_id)
{
    if (!keyAccessAllowed()) return HOST_ERR_NO_CAPABILITY;
    if (!secret_base32) return HOST_ERR_INVALID_ARG;
    pm::Plugin* plugin = activePlugin();
    int rc = requestGate();
    if (rc == HOST_OK) rc = requestSlotFree(plugin);
    if (rc == HOST_OK) rc = checkTotpFields(name, issuer, secret_base32, digits, period, algorithm);
    if (rc != HOST_OK) return rc;
    setTotpRequest(0, name, issuer, secret_base32, digits, period, algorithm);
    queueRequest(plugin, Kind::TOTP_ADD, action_id);
    return HOST_OK;
}

int host_key_totp_list(host_key_totp_t* out, size_t* count)
{
    if (!count || (!out && *count > 0)) return HOST_ERR_INVALID_ARG;
    if (!keyAccessAllowed()) return HOST_ERR_NO_CAPABILITY;
    if (!pm::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    auto& store = cdc::mod_2fa::OathStore::instance();
    const char* owner = activePlugin()->id().c_str();
    size_t n = 0;
    for (uint16_t slot = 0; slot < store.capacity() && n < *count; ++slot) {
        cdc::mod_2fa::OathMeta m = {};
        if (!store.isOwnedBy(slot, owner) || !store.readMeta(slot, &m)) continue;
        host_key_totp_t& e = out[n++];
        e = {};
        e.id = slot;
        e.period = m.period;
        e.digits = m.digits;
        e.algorithm = m.algorithm;
        std::snprintf(e.name, sizeof(e.name), "%s", m.name);
        std::snprintf(e.issuer, sizeof(e.issuer), "%s", m.issuer);
    }
    *count = n;
    return HOST_OK;
}

int host_key_totp_edit(uint32_t id, const char* name, const char* issuer, const char* secret_base32,
                       uint8_t digits, uint32_t period, uint8_t algorithm, uint32_t action_id)
{
    if (!keyAccessAllowed()) return HOST_ERR_NO_CAPABILITY;
    if (!secret_base32 || id > UINT16_MAX) return HOST_ERR_INVALID_ARG;
    pm::Plugin* plugin = activePlugin();
    const auto slot = static_cast<uint16_t>(id);
    int rc = requestGate();
    if (rc == HOST_OK) rc = requestSlotFree(plugin);
    if (rc != HOST_OK) return rc;
    if (!cdc::mod_2fa::OathStore::instance().isOwnedBy(slot, plugin->id().c_str())) return HOST_ERR_NOT_FOUND;
    const char* secret = secret_base32[0] ? secret_base32 : nullptr;
    rc = checkTotpFields(name, issuer, secret, digits, period, algorithm);
    if (rc != HOST_OK) return rc;
    setTotpRequest(slot, name, issuer, secret_base32, digits, period, algorithm);
    queueRequest(plugin, Kind::TOTP_EDIT, action_id);
    return HOST_OK;
}

int host_key_totp_delete(uint32_t id, uint32_t action_id)
{
    if (!keyAccessAllowed()) return HOST_ERR_NO_CAPABILITY;
    if (id > UINT16_MAX) return HOST_ERR_INVALID_ARG;
    pm::Plugin* plugin = activePlugin();
    const auto slot = static_cast<uint16_t>(id);
    int rc = requestGate();
    if (rc == HOST_OK) rc = requestSlotFree(plugin);
    if (rc != HOST_OK) return rc;
    auto& store = cdc::mod_2fa::OathStore::instance();
    cdc::mod_2fa::OathMeta m = {};
    if (!store.isOwnedBy(slot, plugin->id().c_str()) || !store.readMeta(slot, &m)) return HOST_ERR_NOT_FOUND;
    setTotpRequest(slot, m.name, m.issuer, "", m.digits, m.period, m.algorithm);
    queueRequest(plugin, Kind::TOTP_DELETE, action_id);
    return HOST_OK;
}

int host_key_sign_result(uint8_t sig[64], uint8_t* sk_flags, uint32_t* sk_counter)
{
    if (!keyAccessAllowed()) return HOST_ERR_NO_CAPABILITY;
    if (!sig || !sk_flags || !sk_counter) return HOST_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> guard(s_lock);
    if (!s_flow.plugin || s_flow.plugin != plg_get_active_plugin() || s_flow.kind != Kind::SSH_SIGN) {
        return HOST_ERR_NOT_FOUND;
    }
    switch (s_flow.phase.load()) {
        case Phase::QUEUED:
        case Phase::ASKING: return HOST_ERR_BUSY;
        case Phase::IDLE:   return HOST_ERR_NOT_FOUND;
        case Phase::DONE:   break;
    }
    const int status = s_flow.status;
    if (status == HOST_KEY_STATUS_OK) {
        std::memcpy(sig, s_flow.sig.sig, sizeof(s_flow.sig.sig));
        *sk_flags = s_flow.sig.flags;
        *sk_counter = s_flow.sig.counter;
    }
    s_flow.sig = {};
    s_flow.phase.store(Phase::IDLE);
    return status;
}

// Plugin tick task, under the plugin call lock: fires the action of a request that ended.
void plg_key_pump(void)
{
    const void* plugin;
    uint32_t actionId;
    uint8_t status;
    {
        std::lock_guard<std::mutex> guard(s_lock);
        if (s_flow.phase.load() != Phase::DONE || s_flow.notified || !s_flow.plugin) return;
        s_flow.notified = true;
        plugin = s_flow.plugin;
        actionId = s_flow.actionId;
        status = s_flow.status;
        // A TOTP_* request has no result to take: the action carries all of it.
        if (s_flow.kind != Kind::SSH_SIGN) s_flow.phase.store(Phase::IDLE);
    }
    pm::PluginManager::instance().dispatchActionTo(static_cast<pm::Plugin*>(const_cast<void*>(plugin)),
                                                   actionId, 0, status);
}

// Main task, once per main loop pass: carries out an abort, opens a queued
// request, and gives way to a USB request that waits for the user.
void plg_key_main_pump(void)
{
    if (s_abort.exchange(false)) abortNow();
    const Phase phase = s_flow.phase.load();
    if (phase == Phase::QUEUED) {
        showQueued();
    } else if (phase == Phase::ASKING && s_shown && usbRequestPending()) {
        finish(HOST_KEY_STATUS_CANCELLED);
    }
}

// The foreground plugin stops: its request, outcome and list go; the main
// task takes the screens down. The cooldown stays until it expires.
void plg_key_access_abort(void)
{
    std::lock_guard<std::mutex> guard(s_lock);
    s_snap.plugin = nullptr;
    s_flow.plugin = nullptr;
    s_flow.sig = {};
    if (s_flow.phase.load() == Phase::DONE) {
        s_flow.phase.store(Phase::IDLE);
    } else if (s_flow.phase.load() != Phase::IDLE) {
        s_abort.store(true);
    }
}

}  // extern "C"
