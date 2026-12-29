#pragma once

#include "cdc_msg/BeaconManager.h"
#include "cdc_msg/BeaconSearch.h"
#include "cdc_msg/MessageHandlerRegistry.h"
#include "cdc_msg/MessageTypes.h"
#include "cdc_msg/PeerHoldTable.h"

#include "cdc_core/IService.h"
#include "cdc_core/Raii.h"
#include "cdc_hal/IBluetoothController.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace cdc::msg {

/**
 * \brief Generic badge-to-badge BLE message transfer service.
 *
 * Headless core (no UI dependency). Sends a typed payload (MIME type + bytes)
 * to a nearby badge over a lightweight, MIME-typed GATT profile. The receiving
 * badge consents (the cdc_os_ui layer renders the prompt) and the payload is
 * delivered to a registered handler. The link to a known badge is encrypted
 * with its stored key before the offer; any other link is encrypted after
 * consent by a badge pairing (numeric comparison). The first successful
 * transfer over a badge pairing makes both badges known badges
 * (IBluetoothController::commitKnownBadge()). The sender uses only the link
 * it opened to the chosen peer. On the locked badge every offer needs the
 * consent prompt and an unlock.
 *
 * Threading: NimBLE host-task callbacks take the state mutex, update the
 * session and never drop an event. tick() runs on the main task and advances
 * both state machines under the mutex; it releases the mutex for the slow
 * work (BLE bring-up, the delivery handler), so a callback waits at most
 * for one short state step. A BLE call made under the mutex must not dispatch
 * a listener synchronously.
 */
class MessageTransfer : public cdc::core::IService {
public:
    static MessageTransfer& instance();

    MessageTransfer(const MessageTransfer&) = delete;
    MessageTransfer& operator=(const MessageTransfer&) = delete;

    // === Handler registry ===
    /// \brief Register a handler for an incoming MIME type. See MessageHandlerRegistry.
    bool registerHandler(const char* mime, const char* descKey, DeliverFn deliver,
                         AcceptFn accept = {}, OpenFn open = {}, const HandlerOwner& owner = {});
    /// \brief Remove a previously registered handler.
    void unregisterHandler(const char* mime);
    /// \brief \return true if any handler (live or deferred) accepts \p mime.
    bool hasHandler(const char* mime);
    /// \brief \return true if a registered handler serves \p mime. The deferred
    ///        resolver is not asked.
    bool hasLiveHandler(const char* mime);

    /// Answer of the deferred resolver for a MIME type.
    enum class DeferredMatch : uint8_t {
        None,         ///< No installed plugin handles the type.
        Ready,        ///< An installed plugin handles it and can be loaded.
        Unconfirmed,  ///< The plugin that handles it was never confirmed by the user.
    };
    /// Answers the OFFER no-handler check for not-yet-loaded plugins
    /// (host-task safe, quick). \p owner receives the plugin that handles
    /// \p mime, empty for DeferredMatch::None.
    using CanHandleFn = std::function<DeferredMatch(const char* mime, HandlerOwner& owner)>;
    /// Delivers a completed payload whose MIME type only a deferred (unloaded)
    /// plugin handles. Invoked on the main task without the state mutex; the
    /// implementation must defer the actual plugin load + dispatch to the
    /// plugin task and report the outcome with completeDeferredDelivery().
    /// Only the plugin \p pluginId, which the user accepted the offer for,
    /// may receive the payload.
    /// \p deliveryId names this delivery in completeDeferredDelivery().
    /// Returns true if the payload was accepted for (async) delivery.
    using DeferredDeliverFn = std::function<bool(const uint8_t* data, uint32_t len,
                                                 const char* mime, const char* pluginId,
                                                 uint32_t deliveryId)>;
    /// \brief Register the deferred-handler fallback (see CanHandleFn/DeferredDeliverFn).
    void setDeferredHandler(CanHandleFn canHandle, DeferredDeliverFn deliver);
    /**
     * \brief Report the outcome of a payload accepted by the DeferredDeliverFn.
     * \param deliveryId Id the DeferredDeliverFn got; the report of an earlier
     *        delivery is ignored.
     * \param delivered true once the payload was handed to a plugin handler.
     * The sender is told Done only after this call with \p delivered true; it
     * gets an error if \p delivered is false or the report does not arrive
     * within kTransferIdleTimeoutMs.
     */
    void completeDeferredDelivery(uint32_t deliveryId, bool delivered);

    // === Send (central) ===
    /**
     * \brief Send a typed payload directly to a known peer (no picker).
     * Copies the payload into PSRAM and starts connecting; to a known badge
     * the connect waits kKnownConnectTimeoutMs, long enough for the search
     * window of a sleeping badge. \param persistent
     * remembers the peer for this runtime session once the link is encrypted:
     * offers from that peer are then accepted without the consent prompt while
     * the badge is unlocked. The peer skips its own prompt only if it has sent
     * here with \p persistent too; the OFFER flag does not change its
     * decision. The session peer is forgotten on reboot or at clean
     * teardown; a known badge stays. \return false if a send is already in
     * progress or arguments are invalid.
     */
    bool sendTo(const uint8_t addr[6], uint8_t addrType, const char* mime,
                const uint8_t* data, uint32_t len, bool persistent = false);
    /**
     * \brief Buffer a payload and request the interactive peer picker.
     * The cdc_os_ui layer renders the picker and then calls
     * confirmInteractiveTarget() or cancelSend(). \param persistent as in
     * sendTo(). \return false if busy/invalid, or while Bluetooth is off;
     * that failure is also reported as a TransferResult.
     */
    bool beginInteractiveSend(const char* mime, const uint8_t* data, uint32_t len,
                              bool persistent = false);
    /// \brief UI poll: \return true once when a peer picker should be shown.
    bool takeInteractiveRequest();
    /// \brief UI selected a peer for the pending interactive send.
    bool confirmInteractiveTarget(const uint8_t addr[6], uint8_t addrType);
    /// \brief The peer picker is open (main task): a pending interactive send
    /// waits for its pick as long as this is called, else it ends after
    /// kQueueWaitTimeoutMs (Reason::Timeout).
    void keepPicking();
    /// \brief Cancel an in-flight or pending send (Reason::Cancelled); once the
    /// peer's service is discovered, the peer receives ABORT.
    void cancelSend();
    SendState sendState() const { return send_.state; }
    bool sendBusy() const { return send_.state != SendState::Idle; }
    /// \brief \return bytes sent so far; \p outTotal receives the total.
    uint32_t sendProgress(uint32_t* outTotal) const;
    /// \brief \return last send failure reason (valid right after Failed).
    Reason sendReason() const { return send_.reason; }

    // === Discovery (read-only beacon scan + peer picker source) ===
    /// \brief Start discovery. \p durationMs 0 scans continuously until
    /// stopDiscovery(). The badge keeps advertising, so two scanning badges
    /// still discover each other.
    bool startDiscovery(uint32_t durationMs);
    /// \brief Stop an ongoing (continuous) discovery scan.
    void stopDiscovery();
    bool discoveryDone() const;
    /// \brief Copy nearby message-capable peers into \p out and record the
    /// sightings of known badges among them. \return count.
    uint8_t getPeers(PeerInfo* out, uint8_t maxPeers);
    /// \brief Empty the list of an open peer view (main task), before its first scan.
    void resetPeerList() { held_.clear(); }
    /**
     * \brief Peers of an open peer view (main task): every peer of getPeers()
     *        since resetPeerList(), held until kPeerHoldMs after its latest
     *        packet, so a peer stays listed between scans.
     * \return count.
     */
    uint8_t getNearbyPeers(PeerInfo* out, uint8_t maxPeers);
    /**
     * \brief Send targets for the peer picker: the peers of getNearbyPeers(),
     *        then the known badges seen within
     *        IBluetoothController::KNOWN_BADGE_RECENT_S that are not nearby,
     *        marked asleep and named by their stored name.
     * \return count.
     */
    uint8_t getSendTargets(PeerInfo* out, uint8_t maxPeers);

    // === Receiver consent (peripheral) ===
    /// \return id of the offer that waits for consent, 0 if none does.
    uint32_t pendingConsentId() const;
    /**
     * \brief Read the pending consent details for the prompt UI.
     * \param peerName Receives the name the sender put in its offer.
     * \param knownName Receives the stored name (`?` if none is stored) if
     *        the offer came over a link encrypted with the key of a known
     *        badge, else an empty string;
     *        may be nullptr.
     * \param owner Receives the display name (UTF-8) of the plugin that
     *        handles the offer, else an empty string; may be nullptr.
     * \return false if no consent is pending.
     */
    bool getPendingConsent(char* peerName, size_t nameSize, char* mime, size_t mimeSize,
                           const char** outDescKey, uint32_t* outSize,
                           char* knownName, size_t knownSize, char* owner,
                           size_t ownerSize) const;
    /**
     * \brief Resolve the pending consent (main task).
     * \param offerId pendingConsentId() of the offer the user was shown.
     * \return true if the offer was accepted and the transfer proceeds; false
     *         if it was declined or this offer is not pending any more (timed
     *         out, peer gone, another offer pending).
     */
    bool respondConsent(uint32_t offerId, bool accept);
    /**
     * \brief Sender of the payload being handed to its handler: valid from the
     *        hand-over until the handler reports back (a DeliverFn, a
     *        DeferredDeliverFn and the plugin dispatch that follows it).
     * \return false outside a hand-over.
     */
    bool deliveringSender(SenderInfo* out) const;
    /**
     * \brief Take the plugin name of the latest offer declined because its
     *        plugin was never confirmed (Reason::Unconfirmed), for a hint on
     *        this badge. Set at most once per kUnconfirmedHintIntervalMs.
     * \return false if none waits.
     */
    bool takeUnconfirmedOffer(char* owner, size_t size);
    RecvState recvState() const { return recv_.state; }
    /// \brief \return bytes received so far; \p outTotal receives the total.
    uint32_t recvProgress(uint32_t* outTotal) const;

    /// \brief Final outcome of the most recent transfer, for a completion toast.
    struct TransferResult {
        bool   ok = false;
        bool   wasSend = false;
        Reason reason = Reason::None;
        /// Send: state in which it ended; Idle if it never started because
        /// Bluetooth is off.
        SendState stage = SendState::Idle;
        char   mime[kMimeBufSize] = {};
        /// Receive: stored name of a known badge, else the offer's name.
        char   peerName[kNameBufSize] = {};
        /// Receive: i18n key of the payload type; nullptr for none.
        const char* descKey = nullptr;
        /// Receive: display name (UTF-8) of the plugin that took the payload.
        char   owner[kNameBufSize] = {};
        /// Receive: shows the received payload; empty if its handler has no view.
        OpenFn open;
    };
    /// \brief Consume the latest transfer result (cleared on read).
    /// \return false if no fresh result is available.
    bool consumeResult(TransferResult* out);

    /// \brief State of the most recent send; it stays until the next send
    ///        starts and is not cleared on read.
    struct SendOutcome {
        enum class State : uint8_t { Idle, Pending, Done, Failed };
        State  state = State::Idle;
        Reason reason = Reason::None;  ///< Failed: why the send ended.
        SendState stage = SendState::Idle;  ///< State in which it ended.
        uint32_t seq = 0;              ///< Counts the sends started since boot.
    };
    /// \brief \return the state of the most recent send.
    SendOutcome sendOutcome() const;

    // === Beacon ===
    /// \return false if Bluetooth did not start; the preference is kept.
    bool setBeaconEnabled(bool enabled);
    bool isBeaconEnabled() const { return beacon_.isEnabled(); }
    bool isBeaconActive() const { return beacon_.isActive(); }
    void setBeaconName(const char* name) { beacon_.setName(name); }
    const char* getBeaconName() const { return beacon_.getName(); }

    // === Background beacon search (main task only, see BeaconSearch) ===
    /// \return false if Bluetooth did not start; the preference is kept.
    bool setBeaconSearchEnabled(bool enabled) { return search_.setEnabled(enabled); }
    bool isBeaconSearchEnabled() const { return search_.isEnabled(); }
    /// \return badges found within the last kBeaconNewAfterS.
    uint8_t beaconSearchCount() { return search_.recentCount(); }
    /// \brief Take the name of the oldest new badge waiting for its alert.
    bool takeFoundBeacon(char* name, size_t size) { return search_.takeFound(name, size); }
    /**
     * \brief Run the search window of the current slot from the lock-screen
     *        light-sleep loop: blocks for the scan (at most the window plus
     *        BeaconSearch::kBeaconSearchGraceMs) and advertises at the fast
     *        rate meanwhile while the beacon is on.
     * \return true if the badge stays awake: a new badge was found, or a
     *         peer connected in the window, for example to send.
     */
    bool runSleepSearchWindow();

    /// \return true while a send or a receive session runs.
    bool transferRuns();

    // === IService ===
    bool init() override;
    bool start() override;
    void stop() override;
    cdc::core::ServiceState getState() const override { return state_; }
    const char* getName() const override { return "msg"; }

    /// \brief Drive both state machines and the beacon. Call from the main loop.
    void tick(uint32_t nowMs);

private:
    MessageTransfer() = default;

    cdc::hal::IBluetoothController* ble() const;

    /// \return true if a live handler or the deferred resolver accepts \p mime.
    bool anyHandler(const char* mime);
    /// \brief Decline an OFFER before consent if nothing can take \p mime
    ///        (NoHandler, Unconfirmed, Refused); \p owner receives the
    ///        plugin that handles it. \return true if declined.
    bool declineUnhandled(uint16_t conn, const char* mime, uint32_t totalLen, HandlerOwner& owner);
    /// \brief Feedback report of a finished receive, named by its payload type.
    void reportReceive(bool ok) const;

    // GATT server registration + listener (un)registration.
    bool registerService();
    void registerListeners();
    void removeListeners();

    // GATT server write callbacks (host task).
    int onControlWrite(uint16_t conn, const uint8_t* data, uint16_t len);
    int onDataWrite(uint16_t conn, const uint8_t* data, uint16_t len);

    // Shared BLE callbacks (host task).
    void onConnect(uint16_t conn);
    void onDisconnect(uint16_t conn, int reason);
    void onServiceDiscovered(uint16_t conn,
                             const cdc::hal::IBluetoothController::DiscoveredService* svc,
                             bool complete);
    void onNotification(uint16_t conn, uint16_t attr, const uint8_t* data, uint16_t len);
    void onWriteComplete(uint16_t conn, uint16_t attr, int status);
    void onEncChange(uint16_t conn, int status);
    /// \brief Whether a link carries an active or queued transfer (esp_timer task).
    bool usesLink(uint16_t conn);

    // Status notifications (receiver -> sender).
    void notifyStatus(uint16_t conn, StatusOp op);
    void notifyStatusByte(uint16_t conn, StatusOp op, uint8_t arg);
    void notifyStatusU32(uint16_t conn, StatusOp op, uint32_t value);

    // Receiver helpers.
    void enqueueOffer(uint16_t conn, const char* mime, uint32_t totalLen, const char* name,
                      const HandlerOwner& owner);
    /// Accept the active offer: mark the link for a badge pairing and notify
    /// Accept, then wait for the encryption, or receive at once over a link
    /// already encrypted with a known badge key. \return false if the link is gone.
    bool acceptOffer(uint32_t nowMs);
    /// Allocate the reassembly buffer and start Receiving once the link is encrypted.
    void beginReceiving(uint32_t nowMs);
    void promoteNextOffer(uint32_t nowMs);
    void tickRecv(uint32_t nowMs);
    /// Hand a verified payload to its handler (main task). Call without the
    /// state mutex: the handler runs unlocked.
    void deliverPayload();
    /// Report a finished delivery to the sender and the UI.
    void finishDelivery(bool delivered, uint32_t nowMs);
    void teardownRecv(bool sendError, Reason reason);
    /// Take one prompt from the budget; badges with an authenticated known link
    /// have a budget of their own. \return false if it is spent.
    bool tryConsumePromptBudget(bool knownLink, uint32_t nowMs);
    /// Start or extend the quiet period of the active session's peer (declined or ignored offer).
    void extendQuiet(uint32_t nowMs);
    bool isQuiet(const uint8_t addr[6], uint8_t addrType, bool knownLink, uint32_t nowMs) const;
    bool rateLimitOk(uint16_t conn, uint32_t nowMs);
    void dropQueuedForConn(uint16_t conn);

    // Sender helpers.
    void tickSend(uint32_t nowMs);
    /// Write the OFFER to the discovered peer and move to Offering.
    void writeOffer(uint32_t nowMs);
    /// Start connecting to send_.addr; a known badge gets the longer wait.
    /// The badge with the lower address keeps advertising while it connects,
    /// so of two badges sending to each other at once one connects to the other.
    bool startConnect(cdc::hal::IBluetoothController* b);
    /// \return true if the OFFER on \p conn comes from the peer this badge is
    ///         still connecting to; this badge's send then yields (PeerSending).
    bool offerFromSendTarget(uint16_t conn) const;
    void teardownSend(bool ok, Reason reason);
    /// Ends the send on a user cancel or local time limit; once the peer's
    /// Control handle is known, writes ABORT to it first.
    void abortSend(Reason reason);
    void streamChunks();

    void resetRecv();
    void resetSend();
    void storeResult(bool ok, bool wasSend, Reason reason, const char* mime, const char* peerName);
    /// \brief storeResult() of the receive session, with its type, plugin and view.
    void storeRecvResult(bool ok, Reason reason);

    // Known badges: tick() applies a scheduled update without the state mutex,
    // since it writes NVS. A successful transfer commits its peer; after a
    // failed encryption with a stored key the next transfer pairs again.
    enum class KnownAction : uint8_t { None, Commit, KeyFailed };
    void scheduleKnown(KnownAction action, const uint8_t addr[6], uint8_t addrType,
                       const char* name);
    void applyKnown();

    // Session peers: trusted for consent skipping within one runtime session,
    // held in RAM only.
    bool isSessionPeer(const uint8_t addr[6], uint8_t addrType) const;
    void rememberSessionPeer(const uint8_t addr[6], uint8_t addrType);
    void forgetSessionPeer(const uint8_t addr[6], uint8_t addrType);
    void forgetAllSessionPeers();

    uint16_t mtuPayload() const;

    cdc::core::ServiceState state_ = cdc::core::ServiceState::UNINITIALIZED;
    SemaphoreHandle_t mutex_ = nullptr;
    bool serviceRegistered_ = false;
    bool bootApplied_ = false;

    /// \return true while a transfer or a connection uses the radio.
    bool radioBusy(bool transferActive) const;
    /// \brief Apply the fast advertising interval for transfers and scans.
    void updateFastAdvertising(bool transferActive);

    MessageHandlerRegistry registry_;
    BeaconManager beacon_;  ///< Main task only (UI and tick()).
    BeaconSearch  search_;  ///< Main task only (UI, tick() and the sleep loop).

    CanHandleFn       canHandle_;        ///< Deferred resolver (installed plugins).
    DeferredDeliverFn deferredDeliver_;  ///< Deferred delivery to a plugin handler.
    uint32_t          deliveryId_ = 0;   ///< Counts the payload hand-overs.

    // GATT server handle for the Status (notify) characteristic.
    uint16_t statusValueHandle_ = 0;

    // BLE listener tokens.
    cdc::hal::ListenerToken tokConn_     = cdc::hal::INVALID_LISTENER;
    cdc::hal::ListenerToken tokDisconn_  = cdc::hal::INVALID_LISTENER;
    cdc::hal::ListenerToken tokSvcDisc_  = cdc::hal::INVALID_LISTENER;
    cdc::hal::ListenerToken tokNotify_   = cdc::hal::INVALID_LISTENER;
    cdc::hal::ListenerToken tokWrite_    = cdc::hal::INVALID_LISTENER;
    cdc::hal::ListenerToken tokEnc_      = cdc::hal::INVALID_LISTENER;
    cdc::hal::ListenerToken tokLinkInUse_ = cdc::hal::INVALID_LISTENER;

    /// Progress of the payload hand-over while the receiver is Delivering.
    enum class Handover : uint8_t {
        None,       ///< Not delivering.
        Ready,      ///< Payload verified; tick() hands it to the handler.
        Running,    ///< Handler or plugin task owns the payload.
        Delivered,  ///< Handler accepted the payload.
        Failed,     ///< Handler rejected the payload or none took it.
    };

    // ---- Receiver active session ----
    // conn is 0xFFFF once the link is gone, so a reused handle is never
    // notified or terminated on behalf of this session.
    struct RecvSession {
        RecvState state = RecvState::Idle;
        Handover  handover = Handover::None;
        uint16_t  conn = 0xFFFF;
        uint32_t  offerId = 0;  ///< Set when the offer starts to wait for consent.
        char      mime[kMimeBufSize] = {};
        char      peerName[kNameBufSize] = {};
        const char* descKey = nullptr;
        uint32_t  totalLen = 0;
        uint32_t  received = 0;
        uint32_t  lastProgress = 0;
        uint32_t  stateStartMs = 0;
        uint32_t  sessionStartMs = 0;  ///< Promotion; bounded by kSessionTimeoutMs.
        uint32_t  expectedCrc = 0;
        bool      completeReceived = false;
        bool      peerAddrValid = false;
        uint8_t   peerAddr[6] = {};
        uint8_t   peerAddrType = 0;
        /// Stored name while the link is encrypted with a known badge key,
        /// `?` for a badge stored without a name, set at promotion; empty for
        /// any other link.
        char      knownName[kNameBufSize] = {};
        bool      knownLink = false;
        /// Plugin the offer was made for; empty for a module.
        HandlerOwner owner;
        // Cross-task signals consumed in tickRecv().
        volatile bool encOk = false;
        volatile bool failFlag = false;
        Reason        failReason = Reason::None;
        cdc::core::PsramUniquePtr<uint8_t> buf;
    } recv_;
    uint32_t lastOfferId_ = 0;

    // ---- Pending inbound offers (FIFO) ----
    struct PendingOffer {
        bool        used = false;
        uint16_t    conn = 0xFFFF;
        char        mime[kMimeBufSize] = {};
        char        peerName[kNameBufSize] = {};
        const char* descKey = nullptr;
        HandlerOwner owner;
        uint32_t    totalLen = 0;
        uint32_t    enqueuedMs = 0;
    };
    std::array<PendingOffer, kOfferQueueDepth> queue_{};

    // ---- DoS: global prompt budget (address-independent) ----
    struct PromptBudget {
        uint32_t windowStartMs = 0;
        uint8_t  inWindow = 0;
        uint8_t  unaccepted = 0;  ///< Prompts in a row without an accept, saturates.
        uint32_t windowMs() const;
    };
    PromptBudget promptBudget_[2];  ///< Indexed by "authenticated known link".

    // ---- DoS: per-address quiet period after a declined or ignored offer ----
    struct QuietEntry {
        bool     used = false;
        bool     knownLink = false;  ///< Counts offers over an authenticated known link only.
        uint8_t  addr[6] = {};
        uint8_t  addrType = 0;
        uint8_t  declines = 0;  ///< 1..kQuietMaxDoublings + 1
        uint32_t startMs = 0;
    };
    std::array<QuietEntry, kQuietTableSize> quiet_{};
    static uint32_t quietRemainingMs(const QuietEntry& q, uint32_t nowMs);

    // ---- DoS: per-connection best-effort rate table ----
    struct RateEntry {
        bool     used = false;
        uint16_t conn = 0xFFFF;
        uint32_t windowStartMs = 0;
        uint8_t  offers = 0;
    };
    std::array<RateEntry, kRateTableSize> rate_{};

    // ---- Session peers (runtime-only trust) ----
    struct SessionPeer {
        bool    used = false;
        uint8_t addr[6] = {};
        uint8_t addrType = 0;
    };
    std::array<SessionPeer, cdc::hal::IBluetoothController::MAX_BONDED_DEVICES> sessionPeers_{};

    // ---- Offer declined for an unconfirmed plugin, for the receiver's hint ----
    char     unconfirmedOwner_[kNameBufSize] = {};
    bool     unconfirmedPending_ = false;
    bool     unconfirmedNoted_ = false;
    uint32_t unconfirmedAtMs_ = 0;

    PeerHoldTable held_;  ///< Peers of the open peer view; main task only.

    // ---- Latest transfer result snapshot (read by the UI completion handler) ----
    TransferResult lastResult_{};
    bool           lastResultValid_ = false;
    SendOutcome    sendOutcome_{};

    /// \brief Marks a send as started in sendOutcome_; caller holds mutex_.
    void markSendStarted();

    // ---- Sender session ----
    // conn is 0xFFFF before the link is up and again once it is gone.
    struct SendSession {
        SendState state = SendState::Idle;
        uint16_t  conn = 0xFFFF;
        uint8_t   addr[6] = {};
        uint8_t   addrType = 0;
        char      mime[kMimeBufSize] = {};
        uint32_t  totalLen = 0;
        uint32_t  sent = 0;
        uint32_t  crc = 0;
        uint32_t  stateStartMs = 0;
        uint16_t  ctrlHandle = 0;
        uint16_t  statusHandle = 0;
        uint16_t  statusCccd = 0;
        uint16_t  dataHandle = 0;
        bool      peerAddrValid = false;
        uint8_t   peerAddr[6] = {};
        uint8_t   peerAddrType = 0;
        bool      completeWritten = false;
        bool      persistent = false;  ///< Remember the peer this session.
        bool      secured = false;     ///< Encrypted with a known badge key before the offer.
        uint32_t  connectTimeoutMs = kConnectTimeoutMs;
        Reason    reason = Reason::None;
        // Cross-task signals consumed in tickSend().
        volatile bool connectedFlag = false;
        volatile bool discoveredFlag = false;
        volatile bool acceptedFlag = false;
        volatile bool queuedFlag = false;
        volatile bool encOk = false;
        volatile bool doneFlag = false;
        volatile bool failFlag = false;
        /// The target offers to this badge while this send connects to it.
        volatile bool peerSendingFlag = false;
        Reason        failReason = Reason::None;
        cdc::core::PsramUniquePtr<uint8_t> buf;
    } send_;

    bool interactiveReq_ = false;  ///< UI should open the peer picker.

    /// Scheduled known-badge update; set under the state mutex, applied by
    /// tick() on the main task without it.
    struct KnownUpdate {
        KnownAction action = KnownAction::None;
        uint8_t     addr[6] = {};
        uint8_t     addrType = 0;
        char        name[kNameBufSize] = {};
    } known_;
};

}  // namespace cdc::msg
