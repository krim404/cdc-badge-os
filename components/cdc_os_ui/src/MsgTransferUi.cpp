/**
 * \file
 * \brief OS UI glue for the badge-to-badge message transfer framework:
 *        consent prompt, peer picker, progress view, beacon menu (send and
 *        search toggles, name, scan, known badges), beacon search alert,
 *        received-transfer notice.
 *        Observes cdc_msg via EventBus + polling.
 */

#include "AppUiInternal.h"
#include "cdc_os_ui/FeedbackPresenter.h"
#include "cdc_os_ui/TransferConsent.h"
#include "cdc_core/Cp437.h"
#include "cdc_msg/MessageTransfer.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_views/RenderHelpers.h"
#include "plugin_manager/PluginManager.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SubCommand.h"
#include "serial_cmd/Console.h"
#include "cdc_core/StringUtils.h"
#include "cdc_log.h"
#include "esp_attr.h"
#include "esp_timer.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>
#include <string>
#include <strings.h>
#include <utility>

namespace cdc::ui {

namespace {

using cdc::msg::MessageTransfer;
using cdc::msg::PeerInfo;
using cdc::msg::Reason;
using cdc::msg::SendState;

constexpr uint8_t  kMaxPeers = cdc::msg::kPeerHoldCapacity;
constexpr uint32_t kPeerRefreshMs = 1500;
constexpr uint32_t kPickerScanMs = 2500;
/// The peer list redraws when a signal changes by this step; the RSSI shown
/// is the one of the latest redraw.
constexpr int8_t   kRssiRedrawStepDb = 4;
/// Y picks nothing this long after the selected badge left the list and
/// another one took its row.
constexpr uint32_t kPeerLostHoldMs = 2000;
/// Text of a ToastView: it keeps 63 characters.
constexpr size_t   kToastTextLen = 64;

// ---- consent ----
InfoView* s_consentView = nullptr;
char      s_consentText[160];
uint32_t  s_consentId = 0;  ///< Offer the prompt shows (MessageTransfer::pendingConsentId()).

// ---- peer picker / beacon scan ----
ListItem s_peerItems[kMaxPeers];
PeerInfo s_peers[kMaxPeers];
uint8_t  s_peerCount = 0;
bool     s_peerReadonly = false;
uint32_t s_peerLastRefreshMs = 0;
uint32_t s_peerFingerprint = 0;
char     s_peerTitle[32];
bool     s_peerLost = false;      ///< The selected badge left the list at s_peerLostMs.
uint32_t s_peerLostMs = 0;

// ---- progress / picker request state ----
bool     s_progressIsSend = false;
bool     s_pickerPending = false;
uint32_t s_pickerStartMs = 0;

// Forward declarations for free functions used before their definitions.
void refreshPeers();
void openPeerView(bool readonly);
void pushProgressView(bool isSend);
void onPeerSelect(uint16_t index, void* userData);

// ===========================================================================
// Progress view
// ===========================================================================

class MsgProgressView : public ViewBase {
public:
    void setSend(bool isSend) { isSend_ = isSend; lastPct_ = 255; markDirty(); }

    void render(bool partial) override {
        (void)partial;
        hal::IDisplay* display = hal::getDisplayInstance();
        if (!display) return;
        auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
        if (!gfx) return;

        const uint16_t width = display->getWidth();
        const uint16_t height = display->getHeight();

        gfx->fillScreen(EPD_WHITE);
        gfx->setFont(nullptr);
        gfx->setTextColor(EPD_BLACK);
        gfx->setTextSize(1);

        const char* title = isSend_ ? ui::tr("core.msg_sending") : ui::tr("core.msg_receiving");
        render::drawHeaderLeft(gfx, title, 6, 14, width);

        uint32_t total = 0;
        uint32_t done = isSend_ ? MessageTransfer::instance().sendProgress(&total)
                                : MessageTransfer::instance().recvProgress(&total);
        uint8_t pct = (total > 0) ? static_cast<uint8_t>((done * 100ULL) / total) : 0;

        const int barX = 10;
        const int barY = 55;
        const int barW = width - 20;
        const int barH = 18;
        render::drawDialogFrame(gfx, barX, barY, barW, barH);
        int fill = (barW - 4) * pct / 100;
        if (fill > 0) gfx->fillRect(barX + 2, barY + 2, fill, barH - 4, EPD_BLACK);

        char line[48];
        snprintf(line, sizeof(line), "%u%%  (%lu / %lu B)", pct,
                 static_cast<unsigned long>(done), static_cast<unsigned long>(total));
        gfx->setCursor(barX, barY + barH + 10);
        render::printText(gfx, line);
        waiting_ = isSend_ && MessageTransfer::instance().sendState() == SendState::Connecting;
        if (waiting_) {
            gfx->setCursor(barX, barY - 12);
            render::printText(gfx, ui::tr("core.msg_waiting_peer"));
        }

        render::drawFooterBar(gfx, width, height, nullptr, getFooterHint(), true);
        lastPct_ = pct;
    }

    bool needsRender() const override { return dirty_; }

    void onTick(uint32_t /*nowMs*/) override {
        uint32_t total = 0;
        uint32_t done = isSend_ ? MessageTransfer::instance().sendProgress(&total)
                                : MessageTransfer::instance().recvProgress(&total);
        uint8_t pct = (total > 0) ? static_cast<uint8_t>((done * 100ULL) / total) : 0;
        const bool waiting = isSend_ && MessageTransfer::instance().sendState() == SendState::Connecting;
        if (pct != lastPct_ || waiting != waiting_) markDirty();
    }

    InputResult onKey(char key) override {
        if (key == 'N') {
            if (isSend_) MessageTransfer::instance().cancelSend();
            return InputResult::REQUEST_POP;
        }
        return InputResult::CONSUMED;
    }

    InputResult onCancel() override { return onKey('N'); }

    const char* getName() const override { return "MsgProgressView"; }
    const char* getFooterHint() const override {
        return ui::tr(isSend_ ? "core.msg_hint_cancel" : "core.msg_hint_hide");
    }

private:
    bool    isSend_ = false;
    bool    waiting_ = false;  ///< Shown: the send waits for the peer to advertise.
    uint8_t lastPct_ = 255;
};

MsgProgressView* s_progressView = nullptr;

// ===========================================================================
// Peer picker / beacon scan view
// ===========================================================================

/** \brief Renders one peer row: signal bars + name + RSSI, or for an
 *         asleep known badge the name and the asleep marker. */
bool renderPeerRow(Gdey029T94* gfx, const ListItem& item, uint16_t index,
                   int x, int y, int w, int h, bool selected, void* userCtx) {
    (void)index; (void)h; (void)userCtx;
    if (!gfx || !item.userData) return false;
    const auto* p = reinterpret_cast<const PeerInfo*>(item.userData);
    gfx->setFont(nullptr);
    gfx->setTextSize(1);
    int baseline = y + 6;
    if (!p->asleep) drawSignalBars(gfx, x + 4, baseline - 6, p->rssi, selected, BLE_SIGNAL_RANGE);
    gfx->setCursor(x + 22, baseline);
    render::printText(gfx, p->name[0] ? p->name : "?");
    char right[16];
    if (p->asleep) {
        snprintf(right, sizeof(right), "%s", ui::tr("core.msg_asleep"));
    } else {
        snprintf(right, sizeof(right), "%d", p->rssi);
    }
    int16_t rx1, ry1; uint16_t rw, rh;
    gfx->getTextBounds(right, 0, 0, &rx1, &ry1, &rw, &rh);
    gfx->setCursor(x + w - rw - 4, baseline);
    render::printText(gfx, right);
    return true;
}

class MsgPeerView : public ListView {
public:
    void onEnter(void* context) override {
        ListView::onEnter(context);
        startScanForMode();
        s_peerLastRefreshMs = 0;
    }
    void onResume() override {
        ListView::onResume();
        startScanForMode();
    }
    void onPause() override {
        // Covered by another view/modal: stop the continuous scan so it only runs
        // while the beacon-scan is actually visible. onResume() restarts it.
        if (s_peerReadonly) MessageTransfer::instance().stopDiscovery();
        ListView::onPause();
    }
    void onExit() override {
        if (s_peerReadonly) {
            MessageTransfer::instance().stopDiscovery();  // end the continuous scan
        } else if (MessageTransfer::instance().sendState() == SendState::PickingPeer) {
            // User backed out of an interactive send before picking; cancel it.
            MessageTransfer::instance().cancelSend();
        }
        ListView::onExit();
    }
    void onTick(uint32_t nowMs) override {
        if (nowMs - s_peerLastRefreshMs < kPeerRefreshMs) return;
        s_peerLastRefreshMs = nowMs;
        // Beacon scan: continuous multi-role scan, re-armed if it ever stopped
        // (cancel race, controller hiccup). Send picker: burst scans, the next
        // starts when one ends. The list holds each peer between scans.
        if (MessageTransfer::instance().discoveryDone()) startScanForMode();
        if (!s_peerReadonly) MessageTransfer::instance().keepPicking();
        refreshPeers();
    }
    const char* getName() const override { return "MsgPeerView"; }

private:
    // Beacon scan runs a continuous scan, the send picker burst scans.
    static void startScanForMode() {
        MessageTransfer::instance().startDiscovery(s_peerReadonly ? 0 : kPeerRefreshMs * 4);
    }
};

MsgPeerView* s_peerView = nullptr;

/// Fingerprint of the shown peer list: addresses, names, asleep marks and the
/// signal in kRssiRedrawStepDb steps, so the e-paper redraws for a changed
/// name or signal but not for every small fluctuation.
uint32_t computePeerFingerprint() {
    uint32_t fp = s_peerCount;
    for (uint8_t i = 0; i < s_peerCount; ++i) {
        const PeerInfo& p = s_peers[i];
        for (uint8_t b = 0; b < 6; ++b) fp = fp * 31u + p.addr[b];
        for (const char* c = p.name; *c; ++c) fp = fp * 31u + static_cast<uint8_t>(*c);
        fp = fp * 31u + (p.asleep ? 1u : 0u);
        fp = fp * 31u + static_cast<uint8_t>(p.rssi / kRssiRedrawStepDb);
    }
    return fp;
}

/** \brief Selects the row of \p picked again after the list was rebuilt. */
void reselectPeer(const PeerInfo& picked) {
    for (uint8_t i = 0; i < s_peerCount; ++i) {
        if (s_peers[i].addrType == picked.addrType &&
            std::memcmp(s_peers[i].addr, picked.addr, sizeof(picked.addr)) == 0) {
            s_peerView->setSelection(i);
            return;
        }
    }
    s_peerLost = true;
    s_peerLostMs = static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

void refreshPeers() {
    if (!s_peerView) return;
    const bool hadPeers = s_peerCount > 0;
    const uint16_t selected = s_peerView->getSelection();
    const PeerInfo picked = s_peers[selected < kMaxPeers ? selected : 0];
    s_peerCount = s_peerReadonly ? MessageTransfer::instance().getNearbyPeers(s_peers, kMaxPeers)
                                 : MessageTransfer::instance().getSendTargets(s_peers, kMaxPeers);
    for (uint8_t i = 0; i < s_peerCount; ++i) {
        core::cp437::displaySafe(s_peers[i].name, s_peers[i].name, sizeof(s_peers[i].name));
    }
    uint32_t fp = computePeerFingerprint();
    if (fp == s_peerFingerprint) return;  // unchanged set, spare the e-paper
    s_peerFingerprint = fp;
    if (s_peerCount == 0) {
        s_peerItems[0] = {ui::tr("core.msg_searching"), 0, true, nullptr};
        s_peerView->init(s_peerTitle, s_peerItems, 1);
        return;
    }
    for (uint8_t i = 0; i < s_peerCount; ++i) {
        s_peerItems[i] = {s_peers[i].name[0] ? s_peers[i].name : "?", 0, false, &s_peers[i]};
    }
    if (hadPeers) s_peerView->preservePosition();
    s_peerView->init(s_peerTitle, s_peerItems, s_peerCount);
    if (hadPeers) reselectPeer(picked);
}

void onPeerSelect(uint16_t index, void* /*userData*/) {
    if (index >= s_peerCount) return;
    const PeerInfo& p = s_peers[index];
    if (s_peerReadonly) {
        char info[96];
        snprintf(info, sizeof(info), "%s\n\nRSSI: %d dBm", p.name[0] ? p.name : "?", p.rssi);
        showInfo(ui::tr("core.msg_beacon_scan"), info);
        return;
    }
    if (s_peerLost) {
        const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
        if (now - s_peerLostMs < kPeerLostHoldMs) return;
        s_peerLost = false;
    }
    if (MessageTransfer::instance().confirmInteractiveTarget(p.addr, p.addrType)) {
        // Push (not replace) over the picker: ViewStack ticks only the top stack
        // view (+ top modal), so the picker beneath stops scanning until progress
        // pops. On success the completion handler pops the picker too.
        pushProgressView(true);
        ViewStack::instance().push(s_progressView);
    } else {
        showToastError(ui::tr("core.msg_transfer_fail"));
    }
}

void openPeerView(bool readonly) {
    s_peerReadonly = readonly;
    s_peerCount = 0;
    s_peerLost = false;
    MessageTransfer::instance().resetPeerList();
    if (!s_peerView) {
        s_peerView = new MsgPeerView();
        s_peerView->setItemRenderer(renderPeerRow, nullptr);
        s_peerView->setOnSelect(onPeerSelect);
    }
    snprintf(s_peerTitle, sizeof(s_peerTitle), "%s",
             readonly ? ui::tr("core.msg_beacon_scan") : ui::tr("core.msg_pick_peer"));
    s_peerItems[0] = {ui::tr("core.msg_searching"), 0, true, nullptr};
    s_peerView->init(s_peerTitle, s_peerItems, 1);
    s_peerFingerprint = computePeerFingerprint();  // matches the empty placeholder
    ViewStack::instance().push(s_peerView);
}

void pushProgressView(bool isSend) {
    if (!s_progressView) s_progressView = new MsgProgressView();
    s_progressView->setSend(isSend);
    s_progressIsSend = isSend;
}

// ===========================================================================
// Transfer type text
// ===========================================================================

/// Display name of a transferred type, up to "Message for " and a plugin name.
constexpr size_t kTypeTextLen = 64;

/**
 * \brief Writes the display name of a transferred type: "Message for <plugin>"
 *        for a plugin, the translated description of a firmware module, else
 *        the MIME type. Plugin names and MIME types come from outside and are
 *        made display safe.
 */
void transferTypeText(char* out, size_t size, const char* mime, const char* descKey,
                      const char* owner) {
    if (owner && owner[0]) {
        char name[cdc::msg::kNameBufSize];
        core::cp437::displaySafe(owner, name, sizeof(name));
        snprintf(out, size, ui::tr("core.msg_for_plugin"), name);
    } else if (descKey && descKey[0]) {
        snprintf(out, size, "%s", ui::tr(descKey));
    } else {
        core::cp437::displaySafe(mime, out, size);
    }
}

// ===========================================================================
// Notices: received transfer, offer for an unconfirmed plugin
// ===========================================================================

/// A notice stays this long unless Y, N or holding N closes it.
constexpr uint16_t kNoticeMs = 30000;
/// A send failure whose reason needs reading stays this long.
constexpr uint16_t kReasonToastMs = 4000;

/**
 * \brief Notice of a received transfer: Y shows the payload when its handler
 *        offers a view, N closes. Like every toast it takes the keys while it
 *        is shown.
 */
class ReceivedNoticeView : public ToastView {
public:
    void setOpen(cdc::msg::OpenFn open) { open_ = std::move(open); }

    InputResult onKey(char key) override {
        if (key != 'Y' || !open_) return ToastView::onKey(key);
        cdc::msg::OpenFn open = std::move(open_);
        open_ = nullptr;
        ToastView::onKey(key);  // closes the notice
        if (isBadgeLocked() || !open()) showToastError(ui::tr("core.msg_open_failed"));
        return InputResult::CONSUMED;
    }

    const char* getFooterHint() const override { return open_ ? ui::tr("core.hint_open_close") : nullptr; }

private:
    cdc::msg::OpenFn open_;
};

ReceivedNoticeView s_receivedNotice;
char               s_noticeText[kToastTextLen];
cdc::msg::OpenFn   s_noticeOpen;
bool               s_noticePending = false;

/// Own instance for the hint about an offer for an unconfirmed plugin.
ToastView s_unconfirmedToast;

/** \brief Whether the plugin named \p owner is the one on screen. */
bool pluginOnScreen(const char* owner) {
    if (!owner[0]) return false;
    auto& pm = cdc::plugin_manager::PluginManager::instance();
    const std::string id = pm.activePluginId();
    return !id.empty() &&
           std::strncmp(pm.displayName(id).c_str(), owner, cdc::msg::kNameBufSize - 1) == 0;
}

/**
 * \brief Keeps the notice of a received transfer until the screen is free; a
 *        newer one replaces it. A message for the plugin on screen gets none:
 *        the plugin shows it.
 */
void queueReceivedNotice(const MessageTransfer::TransferResult& res) {
    if (pluginOnScreen(res.owner)) return;
    char what[kTypeTextLen];
    transferTypeText(what, sizeof(what), res.mime, res.descKey, res.owner);
    formatReceivedNotice(s_noticeText, sizeof(s_noticeText), what,
                         ui::tr("core.msg_received_from"), res.peerName);
    s_noticeOpen = res.open;
    s_noticePending = true;
}

/** \brief Shows the queued notice of a received transfer once the screen is free. */
void presentReceivedNotice() {
    if (!s_noticePending || !noticeScreenFree()) return;
    s_noticePending = false;
    s_receivedNotice.init(s_noticeText, ToastView::Icon::NONE, kNoticeMs);
    s_receivedNotice.setOpen(std::move(s_noticeOpen));
    s_noticeOpen = nullptr;
    auto& stack = ViewStack::instance();
    stack.showModal(&s_receivedNotice);
    stack.render();
}

/** \brief Shows the hint for an offer declined because its plugin was never opened. */
void presentUnconfirmedHint() {
    if (!noticeScreenFree()) return;
    char owner[cdc::msg::kNameBufSize];
    if (!MessageTransfer::instance().takeUnconfirmedOffer(owner, sizeof(owner))) return;
    char name[cdc::msg::kNameBufSize];
    core::cp437::displaySafe(owner, name, sizeof(name));
    char text[kToastTextLen];
    snprintf(text, sizeof(text), "%s\n%s\n%s", ui::tr("core.msg_refused_for"), name[0] ? name : "?",
             ui::tr("core.msg_open_plugin_once"));
    s_unconfirmedToast.init(text, ToastView::Icon::NONE, kNoticeMs);
    auto& stack = ViewStack::instance();
    stack.showModal(&s_unconfirmedToast);
    stack.render();
}

// ===========================================================================
// Consent prompt
// ===========================================================================

/// Accepts the shown offer on the unlocked badge, also once the unlock PIN of
/// a consent given on the lock screen succeeds.
void acceptShownOffer(void* /*ud*/) {
    if (!MessageTransfer::instance().respondConsent(s_consentId, true)) return;
    pushProgressView(false);
    ViewStack::instance().push(s_progressView);
}

void onMsgConsentYes(void* /*ud*/) {
    ViewStack::instance().hideModal();
    if (isBadgeLocked()) {
        // Accepted over the lock screen: require the badge PIN, then answer the
        // offer on the freshly unlocked badge (mirrors FIDO2).
        requestUnlockForTransfer(acceptShownOffer, nullptr);
        return;
    }
    acceptShownOffer(nullptr);
}

void onMsgConsentNo(void* /*ud*/) {
    ViewStack::instance().hideModal();
    MessageTransfer::instance().respondConsent(s_consentId, false);
}

void onMsgConsentRequestEvent(const core::Event& /*evt*/) {
    char peerName[cdc::msg::kNameBufSize] = {};
    char knownName[cdc::msg::kNameBufSize] = {};
    char mime[cdc::msg::kMimeBufSize] = {};
    char owner[cdc::msg::kNameBufSize] = {};
    const char* descKey = nullptr;
    uint32_t size = 0;
    if (!MessageTransfer::instance().getPendingConsent(peerName, sizeof(peerName), mime,
                                                       sizeof(mime), &descKey, &size,
                                                       knownName, sizeof(knownName),
                                                       owner, sizeof(owner))) {
        return;
    }
    const uint32_t offerId = MessageTransfer::instance().pendingConsentId();
    char what[kTypeTextLen];
    transferTypeText(what, sizeof(what), mime, descKey, owner);
    if (knownName[0]) {
        formatKnownTransferConsent(s_consentText, sizeof(s_consentText), what, size,
                                   ui::tr("core.msg_offer_from_paired"), knownName,
                                   ui::tr("core.msg_offer_now"), peerName);
    } else {
        formatTransferConsent(s_consentText, sizeof(s_consentText), what, size,
                              ui::tr("core.msg_offer_from"), peerName);
    }

    // When locked, wake the screen; accepting then asks for the badge PIN.
    if (isBadgeLocked()) {
        auto* display = hal::getDisplayInstance();
        if (display) display->backlightOn();
    }

    if (!s_consentView) s_consentView = new InfoView();
    s_consentView->init(ui::tr("core.msg_offer_title"), s_consentText);
    s_consentView->setHint(ui::tr("core.hint_accept_decline"));
    s_consentView->setYesNoCallbacks(onMsgConsentYes, onMsgConsentNo, nullptr);
    if (!ViewStack::instance().showModalPrompt(s_consentView)) {
        MessageTransfer::instance().respondConsent(offerId, false);
        return;
    }
    s_consentId = offerId;
}

/**
 * \brief Text for a failed send that names what the user can check: the
 *        distance and beacon of the other badge, its owner or the pairing.
 */
const char* sendFailureText(const MessageTransfer::TransferResult& res) {
    switch (res.reason) {
        case Reason::NoHandler:  return ui::tr("core.msg_unsupported");
        case Reason::PairFailed: return ui::tr("core.blec_pair_failed");
        case Reason::Busy:       return ui::tr("core.msg_peer_busy");
        case Reason::Refused:    return ui::tr("core.msg_peer_refused");
        case Reason::Timeout:
        case Reason::Disconnected:
            if (res.stage == SendState::Idle) return ui::tr("core.bluetooth_off");
            if (res.stage == SendState::Connecting) return ui::tr("core.msg_unreachable");
            if (res.reason == Reason::Timeout && res.stage == SendState::Offering) {
                return ui::tr("core.msg_no_answer");
            }
            return ui::tr("core.msg_link_lost");
        default: return ui::tr("core.msg_transfer_fail");
    }
}

void onMsgExchangeCompleteEvent(const core::Event& /*evt*/) {
    MessageTransfer::TransferResult res;
    bool have = MessageTransfer::instance().consumeResult(&res);

    // The progress view of the finished transfer goes, also from below a view
    // a plugin pushed over it meanwhile.
    if (s_progressView && (have ? res.wasSend == s_progressIsSend
                                : ViewStack::instance().current() == s_progressView)) {
        ViewStack::instance().remove(s_progressView);
    }
    // A finished interactive send, also a cancelled one, closes its peer
    // picker: its payload is gone, so the user returns to the module/plugin
    // view instead of a picker that can no longer send.
    if (have && res.wasSend && s_peerView && !s_peerReadonly &&
        ViewStack::instance().current() == static_cast<IView*>(s_peerView)) {
        ViewStack::instance().pop();
    }
    if (!have) return;
    // A received payload is reported by MessageTransfer (feedback_report.h);
    // its notice follows the report.
    if (!res.wasSend) {
        if (res.ok) queueReceivedNotice(res);
        return;
    }
    // The result of a send never covers a badge PIN entry.
    if (ViewStack::instance().isPinEntryOpen()) return;
    if (res.ok) {
        showToastSuccess(ui::tr("core.msg_transfer_ok"));
    } else if (res.reason == Reason::Cancelled) {
        showToastInfo(ui::tr("core.cancelled"));
    } else if (res.reason == Reason::UserDeclined) {
        showToastInfo(ui::tr("core.msg_declined"));
    } else if (res.reason == Reason::PeerSending) {
        showToastInfo(ui::tr("core.msg_peer_sends_first"), kReasonToastMs);
    } else if (res.reason == Reason::Unconfirmed) {
        char text[kToastTextLen];
        snprintf(text, sizeof(text), "%s\n%s", ui::tr("core.msg_not_delivered"),
                 ui::tr("core.msg_peer_open_plugin"));
        showToastError(text, kReasonToastMs);
    } else {
        showToastError(sendFailureText(res), kReasonToastMs);
    }
}

// ===========================================================================
// Beacon menu (Settings > Bluetooth): send and search toggles, display name, scan
// ===========================================================================

enum BeaconMenuIdx { BM_TOGGLE = 0, BM_SEARCH, BM_NAME, BM_SCAN, BM_KNOWN, BM_COUNT };

ListView* s_beaconMenu = nullptr;
ListItem  s_beaconItems[BM_COUNT];

void rebuildBeaconMenu();
void showBeaconNameSetup();
void showKnownBadges();

/** \brief Switches the beacon on or off. */
void toggleBeaconSend() {
    auto& m = MessageTransfer::instance();
    if (!m.setBeaconEnabled(!m.isBeaconEnabled())) showToastError(ui::tr("core.ble_start_failed"), kReasonToastMs);
    rebuildBeaconMenu();
}

/** \brief Switches the background search on or off. */
void toggleBeaconSearch() {
    auto& m = MessageTransfer::instance();
    if (!m.setBeaconSearchEnabled(!m.isBeaconSearchEnabled())) {
        showToastError(ui::tr("core.ble_start_failed"), kReasonToastMs);
    }
    rebuildBeaconMenu();
}

const char* beaconSendLabel() {
    return MessageTransfer::instance().isBeaconEnabled() ? ui::tr("core.msg_beacon_on")
                                                         : ui::tr("core.msg_beacon_off");
}

const char* beaconSearchLabel() {
    return MessageTransfer::instance().isBeaconSearchEnabled() ? ui::tr("core.msg_beacon_search_on")
                                                               : ui::tr("core.msg_beacon_search_off");
}

/// Menu action ids of the beacon menu rows, in BeaconMenuIdx order.
const MenuAction kBeaconActions[BM_COUNT] = {
    {"beacon.send",   "core.msg_beacon",           toggleBeaconSend,    IconId::BEACON, beaconSendLabel},
    {"beacon.search", "core.msg_beacon_search",    toggleBeaconSearch,  IconId::BEACON, beaconSearchLabel},
    {"beacon.name",   "core.msg_beacon_name",      showBeaconNameSetup, IconId::CARD},
    {"beacon.scan",   "core.msg_beacon_scan",      showMsgBeaconScan,   IconId::BEACON},
    {"beacon.known",  "core.msg_known_badges",     showKnownBadges,     IconId::USER},
};
MenuActionTable s_beaconActions(kBeaconActions, BM_COUNT);

void rebuildBeaconMenu() {
    auto& m = MessageTransfer::instance();
    s_beaconItems[BM_TOGGLE] = {beaconSendLabel(), static_cast<uint8_t>(m.isBeaconActive() ? '*' : 0),
                                false, nullptr};
    s_beaconItems[BM_SEARCH] = {beaconSearchLabel(), 0, false, nullptr};
    s_beaconItems[BM_NAME] = {ui::tr("core.msg_beacon_name"), 0, false, nullptr};
    s_beaconItems[BM_SCAN] = {ui::tr("core.msg_beacon_scan"), 0, false, nullptr};
    s_beaconItems[BM_KNOWN] = {ui::tr("core.msg_known_badges"), 0, false, nullptr};
    for (uint8_t i = 0; i < BM_COUNT; ++i) s_beaconItems[i].id = kBeaconActions[i].id;
    if (s_beaconMenu) s_beaconMenu->init(ui::tr("core.msg_beacon"), s_beaconItems, BM_COUNT);
}

// ===========================================================================
// Known badges (Settings > Bluetooth > Beacon > Known badges)
// ===========================================================================

constexpr uint8_t kMaxKnown = hal::IBluetoothController::MAX_KNOWN_BADGES;
/// Rows: one per known badge, then "Forget all badges".
constexpr uint8_t kKnownRows = kMaxKnown + 1;
/// Time of the last transfer, `YYYY-MM-DD HH:MM`.
constexpr size_t kKnownDateLen = 17;

ListView* s_knownView = nullptr;
EXT_RAM_BSS_ATTR hal::KnownBadgeInfo s_known[kMaxKnown];
EXT_RAM_BSS_ATTR ListItem s_knownItems[kKnownRows];
uint8_t s_knownCount = 0;
hal::KnownBadgeInfo s_knownTarget = {};

/** \brief Renders one known badge: name left, date and time of the last transfer right. */
bool renderKnownRow(Gdey029T94* gfx, const ListItem& item, uint16_t index, int x, int y, int w,
                    int h, bool selected, void* userCtx) {
    (void)index; (void)h; (void)selected; (void)userCtx;
    if (!gfx || !item.userData) return false;  // "Forget all badges" uses the default row
    const auto* k = static_cast<const hal::KnownBadgeInfo*>(item.userData);
    gfx->setFont(nullptr);
    gfx->setTextSize(1);
    const int baseline = y + 6;
    gfx->setCursor(x + 4, baseline);
    render::printText(gfx, k->name[0] ? k->name : "?");
    char date[kKnownDateLen] = "-";
    const time_t t = static_cast<time_t>(k->lastSeen);
    struct tm tmv = {};
    if (t != 0 && localtime_r(&t, &tmv)) strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &tmv);
    int16_t x1, y1;
    uint16_t tw, th;
    gfx->getTextBounds(date, 0, 0, &x1, &y1, &tw, &th);
    gfx->setCursor(x + w - static_cast<int>(tw) - 4, baseline);
    gfx->print(date);
    return true;
}

void rebuildKnownList() {
    auto* ble = hal::getBluetoothControllerInstance();
    s_knownCount = ble ? ble->getKnownBadges(s_known, kMaxKnown) : 0;
    for (uint8_t i = 0; i < s_knownCount; ++i) {
        core::cp437::displaySafe(s_known[i].name, s_known[i].name, sizeof(s_known[i].name));
        s_knownItems[i] = {s_known[i].name, 0, false, &s_known[i]};
    }
    uint8_t rows = s_knownCount;
    if (s_knownCount > 0) {
        s_knownItems[rows++] = {ui::tr("core.msg_known_forget_all"), 0, false, nullptr};
    }
    if (s_knownView) {
        s_knownView->init(ui::tr("core.msg_known_badges"), s_knownItems, rows);
        s_knownView->setEmptyText(ui::tr("core.msg_known_none"));
    }
}

void onKnownSelect(uint16_t index, void* /*userData*/) {
    if (index > s_knownCount || s_knownCount == 0) return;
    if (index == s_knownCount) {
        askConfirm(ui::tr("core.msg_known_forget_all_confirm"), [](void*) {
            auto* ble = hal::getBluetoothControllerInstance();
            if (ble) ble->forgetAllKnownBadges();
            showToastSuccess(ui::tr("core.deleted"));
            rebuildKnownList();
        });
        return;
    }
    s_knownTarget = s_known[index];
    askConfirm(ui::tr("core.msg_known_forget_one"), [](void*) {
        auto* ble = hal::getBluetoothControllerInstance();
        if (ble) ble->forgetKnownBadge(s_knownTarget.addr, s_knownTarget.addrType);
        showToastSuccess(ui::tr("core.deleted"));
        rebuildKnownList();
    });
}

void showKnownBadges() {
    if (!s_knownView) {
        s_knownView = new ListView();
        s_knownView->setItemRenderer(renderKnownRow, nullptr);
        s_knownView->setOnSelect(onKnownSelect);
    }
    rebuildKnownList();
    ViewStack::instance().push(s_knownView);
}

void showBeaconNameSetup() {
    showT9Input(ui::tr("core.msg_beacon_name"),
                MessageTransfer::instance().getBeaconName(),
                [](const char* text) { MessageTransfer::instance().setBeaconName(text); },
                cdc::msg::kMaxNameLen);
}

void onBeaconMenuSelect(uint16_t index, void* /*userData*/) {
    if (index >= BM_COUNT) return;
    kBeaconActions[index].run();
    if (s_beaconMenu) s_beaconMenu->setSelection(index);
}

// ===========================================================================
// BEACON shell command: the switches and the name of the beacon menu
// ===========================================================================

/** \brief Prints the state in which the last send ended and why. */
void printLastSend() {
    static const char* const kStages[] = {"idle", "picking", "connecting", "discovering", "securing",
                                          "offering", "pairing", "streaming", "done", "failed"};
    static const char* const kReasons[] = {"none", "no handler", "declined", "too large", "busy", "timeout",
                                           "bad frame", "crc", "disconnected", "pairing failed", "refused",
                                           "unconfirmed plugin", "cancelled", "peer sends first"};
    using State = MessageTransfer::SendOutcome::State;
    const auto last = MessageTransfer::instance().sendOutcome();
    if (last.state == State::Failed) {
        // The reason of a peer comes from the wire.
        const auto reason = static_cast<size_t>(last.reason);
        serial::Console::printf("Sent:   failed while %s: %s\r\n", kStages[static_cast<size_t>(last.stage)],
                                reason < std::size(kReasons) ? kReasons[reason] : "unknown");
    } else {
        serial::Console::printf("Sent:   %s\r\n", last.state == State::Done      ? "ok"
                                                  : last.state == State::Pending ? "running"
                                                                                  : "none");
    }
}

/** \brief BEACON STATUS - prints both switches, whether the beacon is on air, its name and the last send. */
void cmdBeaconStatus(const char*) {
    auto& m = MessageTransfer::instance();
    char name[cdc::msg::kNameBufSize];
    core::copyTerminalSafe(m.getBeaconName(), name, sizeof(name));
    serial::Console::printf("Send:   %s\r\n", m.isBeaconEnabled() ? "on" : "off");
    serial::Console::printf("Active: %s\r\n", m.isBeaconActive() ? "yes" : "no");
    serial::Console::printf("Search: %s\r\n", m.isBeaconSearchEnabled() ? "on" : "off");
    serial::Console::printf("Name:   %s\r\n", name);
    printLastSend();
    serial::Console::printf("OK\r\n");
}

/** \brief Switches the beacon like the "Send beacon" switch; turning it on also turns Bluetooth on. */
void setBeaconFromShell(bool on) {
    const bool up = MessageTransfer::instance().setBeaconEnabled(on);
    rebuildBeaconMenu();
    if (!up) {
        serial::Console::printf("ERROR: Bluetooth did not start, restart the badge\r\n");
        return;
    }
    serial::Console::printf("OK: Beacon %s\r\n", on ? "on" : "off");
}

void cmdBeaconOn(const char*) { setBeaconFromShell(true); }
void cmdBeaconOff(const char*) { setBeaconFromShell(false); }

/** \brief BEACON SEARCH ON|OFF - switches the background search like its menu switch. */
void cmdBeaconSearch(const char* args) {
    const bool on = strcasecmp(args, "ON") == 0;
    if (!on && strcasecmp(args, "OFF") != 0) {
        serial::Console::printf("Usage: BEACON SEARCH ON|OFF\r\n");
        return;
    }
    const bool up = MessageTransfer::instance().setBeaconSearchEnabled(on);
    rebuildBeaconMenu();
    if (!up) {
        serial::Console::printf("ERROR: Bluetooth did not start, restart the badge\r\n");
        return;
    }
    serial::Console::printf("OK: Beacon search %s\r\n", on ? "on" : "off");
}

/**
 * \brief BEACON NAME [<name>] - sets the beacon name like the menu; without a
 *        name the default name applies again.
 * \param args CP437 shell text; the name is stored as UTF-8 like the T9 entry.
 */
void cmdBeaconName(const char* args) {
    const std::string utf8 = core::cp437::toUtf8(args);
    if (utf8.size() > cdc::msg::kMaxNameLen) {
        serial::Console::printf("ERROR: Name too long (max %u bytes UTF-8)\r\n",
                                static_cast<unsigned>(cdc::msg::kMaxNameLen));
        return;
    }
    auto& m = MessageTransfer::instance();
    m.setBeaconName(utf8.c_str());
    char name[cdc::msg::kNameBufSize];
    core::copyTerminalSafe(m.getBeaconName(), name, sizeof(name));
    serial::Console::printf("OK: Beacon name set to \"%s\"\r\n", name);
}

const serial::SubCommand kBeaconSubs[] = {
    {"STATUS", "",         "Show send and search switches and the name",   cmdBeaconStatus},
    {"ON",     "",         "Send the beacon (turns Bluetooth on)",         cmdBeaconOn},
    {"OFF",    "",         "Stop sending the beacon",                      cmdBeaconOff},
    {"SEARCH", "ON|OFF",   "Switch the background search for known badges", cmdBeaconSearch},
    {"NAME",   "[<name>]", "Set the beacon name; none restores the default", cmdBeaconName},
    {nullptr, nullptr, nullptr, nullptr},
};

void cmdBeacon(const char* args) { serial::dispatchSubCommand("BEACON", args, kBeaconSubs); }

// ===========================================================================
// Beacon search alert
// ===========================================================================

/// An alert for a badge the background search found stays this long unless
/// Y, N or holding N closes it.
constexpr uint16_t kBeaconFoundToastMs = 30000;
/// The frontlight blinks this often when the alert appears, at the alarm's pace.
constexpr uint8_t kBeaconFoundBlinks = 3;
constexpr uint16_t kBeaconFoundBlinkHalfMs = 250;
/// Own instance, so the alert does not hold back the feedback reports that
/// wait for the shared toast (isTimedToastShown()); a report shows above it.
ToastView s_beaconFoundToast;

/**
 * \brief Shows the alert of the next badge the background search found, one
 *        at a time and only while no modal, prompt, frame animation or
 *        waiting feedback report holds the screen.
 */
void presentFoundBeacon() {
    if (!noticeScreenFree()) return;
    auto& stack = ViewStack::instance();
    char name[cdc::msg::kNameBufSize];
    if (!MessageTransfer::instance().takeFoundBeacon(name, sizeof(name))) return;
    core::cp437::displaySafe(name, name, sizeof(name));
    char text[kToastTextLen];
    snprintf(text, sizeof(text), "%s\n%s", ui::tr("core.msg_beacon_found"), name);
    s_beaconFoundToast.init(text, ToastView::Icon::NONE, kBeaconFoundToastMs);
    stack.showModal(&s_beaconFoundToast);
    stack.render();
    hal::winkBacklight(kBeaconFoundBlinks, kBeaconFoundBlinkHalfMs);
}

}  // namespace

// ===========================================================================
// Public entry points (declared in AppUiInternal.h)
// ===========================================================================

bool registerBeaconSerialCommand() {
    return serial::getCommandRegistry().registerCommand(
        {"BEACON", "Beacon: STATUS/ON/OFF/SEARCH/NAME", cmdBeacon, "beacon", true, kBeaconSubs});
}

void showBeaconMenu() {
    if (!s_beaconMenu) {
        s_beaconMenu = new ListView();
        s_beaconMenu->setOnSelect(onBeaconMenuSelect);
    }
    rebuildBeaconMenu();
    ViewStack::instance().push(s_beaconMenu);
}

void msgTransferUiInit() {
    core::EventBus::instance().subscribe(
        onMsgConsentRequestEvent,
        core::EventBus::eventMask(core::EventType::BLE_CONSENT_REQUEST));
    core::EventBus::instance().subscribe(
        onMsgExchangeCompleteEvent,
        core::EventBus::eventMask(core::EventType::BLE_EXCHANGE_COMPLETE));
}

bool msgTransferUiRejectConsent() {
    if (!s_consentView || ViewStack::instance().getModal() != s_consentView) return false;
    onMsgConsentNo(nullptr);
    return true;
}

void msgTransferUiProcess(uint32_t nowMs) {
    presentReceivedNotice();
    presentUnconfirmedHint();
    presentFoundBeacon();
    // The offer behind the consent prompt timed out or its peer left.
    if (s_consentView && ViewStack::instance().getModal() == s_consentView &&
        MessageTransfer::instance().pendingConsentId() != s_consentId) {
        ViewStack::instance().removeModal(s_consentView);
    }
    if (isBadgeLocked()) {
        // A picker requested before the lock never opens on the locked badge.
        if (s_pickerPending) hideToast();
        if (MessageTransfer::instance().takeInteractiveRequest() || s_pickerPending) {
            MessageTransfer::instance().cancelSend();
        }
        s_pickerPending = false;
        return;
    }
    if (MessageTransfer::instance().takeInteractiveRequest()) {
        s_pickerPending = true;
        s_pickerStartMs = nowMs;
        showToastInfo(ui::tr("core.ble_scanning"), 0);
    }
    if (s_pickerPending && (nowMs - s_pickerStartMs >= kPickerScanMs ||
                            MessageTransfer::instance().discoveryDone())) {
        s_pickerPending = false;
        hideToast();  // the scanning toast
        openPeerView(false);
    }
}

void showMsgBeaconScan() {
    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble || !ble->isEnabled()) {
        showToastError(ui::tr("core.hw_not_available"));
        return;
    }
    openPeerView(true);
}

}  // namespace cdc::ui
