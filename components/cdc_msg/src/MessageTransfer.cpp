/**
 * \file
 * \brief Generic badge-to-badge BLE message transfer service implementation.
 */

#include "cdc_msg/MessageTransfer.h"
#include "cdc_msg/MessageProfile.h"

#include "cdc_core/EventBus.h"
#include "cdc_core/feedback_report.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/Raii.h"
#include "cdc_core/SleepTrace.h"
#include "cdc_hal/IRtc.h"
#include "cdc_log.h"

#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "esp_attr.h"

#include <algorithm>
#include <cstring>

namespace cdc::msg {

using cdc::core::MutexGuard;
using cdc::hal::BleUuid;
using cdc::hal::GattCharacteristic;
using cdc::hal::GattServiceDef;
using cdc::hal::IBluetoothController;
namespace GattProp = cdc::hal::GattProp;
namespace GattPerm = cdc::hal::GattPerm;

namespace {
constexpr const char* TAG = "MSG";

/// The link-in-use query waits at most this long for the state mutex, then
/// reports the link as in use.
constexpr TickType_t kLockWaitTicks = pdMS_TO_TICKS(50);
/// Grace after notifying DONE before the receiver tears the link down.
constexpr uint32_t kDoneGraceMs = 700;
/// First scan of an interactive send; the peer picker scans on in bursts.
constexpr uint32_t kPickerScanMs = 6000;
/// Throttle: notify PROGRESS at most every this many received bytes.
constexpr uint32_t kProgressStepBytes = 512;
/// Stack frame buffer for outgoing OFFER/CHUNK writes (caps the MTU-derived size).
constexpr uint16_t kFrameBufLen = 260;

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

uint32_t rdU32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void wrU32(uint8_t* p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

uint32_t crc32(const uint8_t* data, uint32_t len)
{
    return esp_rom_crc32_le(0, data, len);
}

/**
 * \brief Orders two BLE addresses, least significant byte first as NimBLE
 *        stores them. \return true if \p a is below \p b.
 */
bool addrBelow(const uint8_t a[6], const uint8_t b[6])
{
    for (int i = 5; i >= 0; --i) {
        if (a[i] != b[i]) return a[i] < b[i];
    }
    return false;
}

bool validMime(const char* mime)
{
    if (!mime) return false;
    size_t n = strnlen(mime, kMimeBufSize);
    return n > 0 && n <= kMaxMimeLen;
}

/**
 * \brief Name a peer advertises in the last scan results.
 * \param name Receives the name, unchanged if the peer is not in the results.
 */
void scanNameOf(IBluetoothController* b, const uint8_t addr[6], uint8_t addrType, char* name,
                size_t size)
{
    constexpr uint8_t kMax = IBluetoothController::MAX_SCAN_RESULTS;
    auto results = cdc::core::psramAlloc<cdc::hal::BleScanResult>(kMax);
    if (!results) return;
    const uint8_t n = b->getScanResults(results.get(), kMax);
    for (uint8_t i = 0; i < n; ++i) {
        const auto& r = results.get()[i];
        if (r.addrType == addrType && std::memcmp(r.mac, addr, 6) == 0) {
            std::strncpy(name, r.name, size - 1);
            name[size - 1] = '\0';
            return;
        }
    }
}
}  // namespace

MessageTransfer& MessageTransfer::instance()
{
    static MessageTransfer* inst = new MessageTransfer();
    return *inst;
}

cdc::hal::IBluetoothController* MessageTransfer::ble() const
{
    return cdc::hal::getBluetoothControllerInstance();
}

// =========================================================================
// IService lifecycle
// =========================================================================

bool MessageTransfer::init()
{
    if (!mutex_) mutex_ = xSemaphoreCreateMutex();
    if (!mutex_) {
        state_ = cdc::core::ServiceState::ERROR;
        return false;
    }
    beacon_.load();
    search_.load();
    state_ = cdc::core::ServiceState::INITIALIZED;
    return true;
}

bool MessageTransfer::start()
{
    if (!serviceRegistered_) {
        serviceRegistered_ = registerService();
    }
    registerListeners();
    if (auto* b = ble()) b->setBadgeService(BleUuid::from128(kMsgServiceUuid));
    // Declare the beacon name + UUID now, before the BLE stack is brought up, so
    // the first (post-init) advertising start already carries the service UUID.
    beacon_.bootApply();
    state_ = cdc::core::ServiceState::STARTED;
    LOG_I(TAG, "Message transfer started (beacon=%s, search=%s)",
          beacon_.isEnabled() ? "on" : "off", search_.isEnabled() ? "on" : "off");
    return true;
}

void MessageTransfer::stop()
{
    {
        MutexGuard g(mutex_);
        // Abort any in-flight transfer so PSRAM buffers are freed and links closed.
        if (recv_.state != RecvState::Idle) teardownRecv(false, Reason::Disconnected);
        if (send_.state != SendState::Idle) teardownSend(false, Reason::Disconnected);
        // Session trust never outlives the service.
        forgetAllSessionPeers();
    }
    removeListeners();
    auto* b = ble();
    if (b && serviceRegistered_) {
        b->unregisterGattService(BleUuid::from128(kMsgServiceUuid));
        serviceRegistered_ = false;
    }
    state_ = cdc::core::ServiceState::STOPPED;
}

bool MessageTransfer::registerService()
{
    auto* b = ble();
    if (!b) return false;

    static GattCharacteristic chars[3];

    // Control (plaintext WRITE): sender -> receiver, OFFER/ABORT.
    chars[0].uuid = BleUuid::from128(kMsgControlUuid);
    chars[0].properties = GattProp::WRITE;
    chars[0].permissions = GattPerm::WRITE;
    chars[0].valueHandle = nullptr;
    chars[0].onWrite = [](uint16_t c, uint16_t, const uint8_t* d, uint16_t l) -> int {
        return MessageTransfer::instance().onControlWrite(c, d, l);
    };
    chars[0].onRead = nullptr;
    chars[0].descriptors = nullptr;
    chars[0].numDescriptors = 0;

    // Status (plaintext NOTIFY): receiver -> sender.
    chars[1].uuid = BleUuid::from128(kMsgStatusUuid);
    chars[1].properties = GattProp::NOTIFY;
    chars[1].permissions = GattPerm::READ;
    chars[1].valueHandle = &statusValueHandle_;
    chars[1].onWrite = nullptr;
    chars[1].onRead = nullptr;
    chars[1].descriptors = nullptr;
    chars[1].numDescriptors = 0;

    // Data (encrypted WRITE): sender -> receiver, CHUNK/COMPLETE.
    chars[2].uuid = BleUuid::from128(kMsgDataUuid);
    chars[2].properties = GattProp::WRITE | GattProp::WRITE_NO_RSP;
    chars[2].permissions = GattPerm::WRITE_ENC;
    chars[2].valueHandle = nullptr;
    chars[2].onWrite = [](uint16_t c, uint16_t, const uint8_t* d, uint16_t l) -> int {
        return MessageTransfer::instance().onDataWrite(c, d, l);
    };
    chars[2].onRead = nullptr;
    chars[2].descriptors = nullptr;
    chars[2].numDescriptors = 0;

    static GattServiceDef svc;
    svc.uuid = BleUuid::from128(kMsgServiceUuid);
    svc.characteristics = chars;
    svc.numCharacteristics = 3;

    if (!b->registerGattService(svc, false)) {
        LOG_E(TAG, "Failed to register message GATT service");
        return false;
    }
    return true;
}

void MessageTransfer::registerListeners()
{
    auto* b = ble();
    if (!b) return;
    tokConn_ = b->addConnectionCallback(
        [](uint16_t c) { MessageTransfer::instance().onConnect(c); });
    tokDisconn_ = b->addDisconnectionCallback(
        [](uint16_t c, int r) { MessageTransfer::instance().onDisconnect(c, r); });
    tokSvcDisc_ = b->addServiceDiscoveryCallback(
        [](uint16_t c, const IBluetoothController::DiscoveredService* s, bool comp) {
            MessageTransfer::instance().onServiceDiscovered(c, s, comp);
        });
    tokNotify_ = b->addNotificationCallback(
        [](uint16_t c, uint16_t a, const uint8_t* d, uint16_t l) {
            MessageTransfer::instance().onNotification(c, a, d, l);
        });
    tokWrite_ = b->addWriteCompleteCallback(
        [](uint16_t c, uint16_t a, int s) { MessageTransfer::instance().onWriteComplete(c, a, s); });
    tokEnc_ = b->addEncryptionChangeCallback(
        [](uint16_t c, int s) { MessageTransfer::instance().onEncChange(c, s); });
    tokLinkInUse_ = b->addLinkInUseCallback(
        [](uint16_t c) { return MessageTransfer::instance().usesLink(c); });
}

void MessageTransfer::removeListeners()
{
    auto* b = ble();
    if (!b) return;
    b->removeConnectionCallback(tokConn_);
    b->removeDisconnectionCallback(tokDisconn_);
    b->removeServiceDiscoveryCallback(tokSvcDisc_);
    b->removeNotificationCallback(tokNotify_);
    b->removeWriteCompleteCallback(tokWrite_);
    b->removeEncryptionChangeCallback(tokEnc_);
    b->removeLinkInUseCallback(tokLinkInUse_);
    tokConn_ = tokDisconn_ = tokSvcDisc_ = tokNotify_ = tokWrite_ = tokEnc_ = tokLinkInUse_ =
        cdc::hal::INVALID_LISTENER;
}

bool MessageTransfer::usesLink(uint16_t conn)
{
    auto g = MutexGuard::tryLock(mutex_, kLockWaitTicks);
    if (!g.locked()) return true;  // state unknown: keep the link
    if (recv_.state != RecvState::Idle && recv_.conn == conn) return true;
    if (send_.state != SendState::Idle && send_.conn == conn) return true;
    for (const auto& q : queue_) {
        if (q.used && q.conn == conn) return true;
    }
    return false;
}

// =========================================================================
// Handler registry
// =========================================================================

bool MessageTransfer::registerHandler(const char* mime, const char* descKey, DeliverFn deliver,
                                      AcceptFn accept, OpenFn open, const HandlerOwner& owner)
{
    MutexGuard g(mutex_);
    return registry_.registerHandler(mime, descKey, std::move(deliver), std::move(accept),
                                     std::move(open), owner);
}

void MessageTransfer::unregisterHandler(const char* mime)
{
    MutexGuard g(mutex_);
    registry_.unregisterHandler(mime);
}

bool MessageTransfer::hasHandler(const char* mime)
{
    MutexGuard g(mutex_);
    return anyHandler(mime);
}

bool MessageTransfer::hasLiveHandler(const char* mime)
{
    MutexGuard g(mutex_);
    return registry_.hasHandler(mime);
}

bool MessageTransfer::anyHandler(const char* mime)
{
    if (registry_.hasHandler(mime)) return true;
    HandlerOwner owner;
    return canHandle_ && canHandle_(mime, owner) == DeferredMatch::Ready;
}

bool MessageTransfer::declineUnhandled(uint16_t conn, const char* mime, uint32_t totalLen,
                                       HandlerOwner& owner)
{
    if (registry_.hasHandler(mime)) {
        owner = registry_.owner(mime);
        if (registry_.accepts(mime, totalLen)) return false;
        notifyStatusByte(conn, StatusOp::Decline, static_cast<uint8_t>(Reason::Refused));
        return true;
    }
    const DeferredMatch match = canHandle_ ? canHandle_(mime, owner) : DeferredMatch::None;
    if (match == DeferredMatch::Ready) return false;
    if (match == DeferredMatch::None) {
        notifyStatusByte(conn, StatusOp::Decline, static_cast<uint8_t>(Reason::NoHandler));
        return true;
    }
    notifyStatusByte(conn, StatusOp::Decline, static_cast<uint8_t>(Reason::Unconfirmed));
    const uint32_t now = nowMs();
    if (!unconfirmedNoted_ || now - unconfirmedAtMs_ >= kUnconfirmedHintIntervalMs) {
        std::strncpy(unconfirmedOwner_, owner.name, sizeof(unconfirmedOwner_) - 1);
        unconfirmedOwner_[sizeof(unconfirmedOwner_) - 1] = '\0';
        unconfirmedPending_ = true;
        unconfirmedNoted_ = true;
        unconfirmedAtMs_ = now;
    }
    return true;
}

bool MessageTransfer::takeUnconfirmedOffer(char* owner, size_t size)
{
    if (!owner || size == 0) return false;
    MutexGuard g(mutex_);
    if (!unconfirmedPending_) return false;
    std::strncpy(owner, unconfirmedOwner_, size - 1);
    owner[size - 1] = '\0';
    unconfirmedPending_ = false;
    return true;
}

void MessageTransfer::setDeferredHandler(CanHandleFn canHandle, DeferredDeliverFn deliver)
{
    MutexGuard g(mutex_);
    canHandle_ = std::move(canHandle);
    deferredDeliver_ = std::move(deliver);
}

void MessageTransfer::completeDeferredDelivery(uint32_t deliveryId, bool delivered)
{
    MutexGuard g(mutex_);
    if (deliveryId != deliveryId_) return;
    if (recv_.state != RecvState::Delivering || recv_.handover != Handover::Running) return;
    recv_.handover = delivered ? Handover::Delivered : Handover::Failed;
}

// =========================================================================
// Beacon
// =========================================================================

bool MessageTransfer::setBeaconEnabled(bool enabled)
{
    return beacon_.setEnabled(enabled);
}

// =========================================================================
// Send (central)
// =========================================================================

bool MessageTransfer::sendTo(const uint8_t addr[6], uint8_t addrType, const char* mime,
                             const uint8_t* data, uint32_t len, bool persistent)
{
    if (!addr || !data || !validMime(mime) || len == 0 || len > kMaxPayloadBytes) return false;

    MutexGuard g(mutex_);
    if (send_.state != SendState::Idle) return false;
    auto* b = ble();
    if (!b || !b->isEnabled()) return false;

    send_.buf = cdc::core::psramAlloc<uint8_t>(len);
    if (!send_.buf) return false;
    std::memcpy(send_.buf.get(), data, len);
    send_.totalLen = len;
    send_.sent = 0;
    send_.crc = crc32(send_.buf.get(), len);
    std::strncpy(send_.mime, mime, sizeof(send_.mime) - 1);
    send_.mime[sizeof(send_.mime) - 1] = '\0';
    std::memcpy(send_.addr, addr, 6);
    send_.addrType = addrType;
    send_.persistent = persistent;
    send_.completeWritten = false;
    send_.peerAddrValid = false;
    send_.connectedFlag = send_.discoveredFlag = send_.acceptedFlag = false;
    send_.queuedFlag = send_.encOk = send_.doneFlag = send_.failFlag = false;
    send_.peerSendingFlag = false;
    send_.conn = 0xFFFF;
    send_.state = SendState::Connecting;
    send_.stateStartMs = nowMs();
    markSendStarted();
    return startConnect(b);
}

bool MessageTransfer::startConnect(IBluetoothController* b)
{
    send_.connectTimeoutMs = b->isKnownBadge(send_.addr, send_.addrType, nullptr, 0)
                                 ? kKnownConnectTimeoutMs : kConnectTimeoutMs;
    uint8_t own[6];
    const bool keepAdvertising = b->getMacAddress(own) && addrBelow(own, send_.addr);
    if (!b->connect(send_.addr, send_.addrType, send_.connectTimeoutMs, keepAdvertising)) {
        teardownSend(false, Reason::Disconnected);
        return false;
    }
    return true;
}

bool MessageTransfer::offerFromSendTarget(uint16_t conn) const
{
    if (send_.state != SendState::Connecting || send_.conn != 0xFFFF || send_.failFlag) return false;
    uint8_t a[6]; uint8_t t = 0;
    return ble() && ble()->getPeerIdAddr(conn, a, &t) && t == send_.addrType &&
           std::memcmp(a, send_.addr, 6) == 0;
}

bool MessageTransfer::beginInteractiveSend(const char* mime, const uint8_t* data, uint32_t len,
                                           bool persistent)
{
    if (!data || !validMime(mime) || len == 0 || len > kMaxPayloadBytes) return false;

    MutexGuard g(mutex_);
    if (send_.state != SendState::Idle) return false;
    auto* b = ble();
    if (!b || !b->isEnabled()) {
        storeResult(false, true, Reason::Disconnected, mime, "");
        cdc::core::EventBus::instance().publish(cdc::core::EventType::BLE_EXCHANGE_COMPLETE);
        return false;
    }

    send_.buf = cdc::core::psramAlloc<uint8_t>(len);
    if (!send_.buf) return false;
    std::memcpy(send_.buf.get(), data, len);
    send_.totalLen = len;
    send_.sent = 0;
    send_.crc = crc32(send_.buf.get(), len);
    std::strncpy(send_.mime, mime, sizeof(send_.mime) - 1);
    send_.mime[sizeof(send_.mime) - 1] = '\0';
    send_.persistent = persistent;
    send_.completeWritten = false;
    send_.peerAddrValid = false;
    send_.conn = 0xFFFF;
    send_.state = SendState::PickingPeer;
    send_.stateStartMs = nowMs();
    interactiveReq_ = true;
    markSendStarted();

    // The peer can pick a badge at the same time and has to find this one.
    b->startScan(kPickerScanMs, true);
    return true;
}

bool MessageTransfer::takeInteractiveRequest()
{
    MutexGuard g(mutex_);
    if (!interactiveReq_) return false;
    interactiveReq_ = false;
    return true;
}

bool MessageTransfer::confirmInteractiveTarget(const uint8_t addr[6], uint8_t addrType)
{
    if (!addr) return false;
    MutexGuard g(mutex_);
    if (send_.state != SendState::PickingPeer) return false;
    auto* b = ble();
    if (!b) {
        teardownSend(false, Reason::Disconnected);
        return false;
    }
    b->stopScan();
    std::memcpy(send_.addr, addr, 6);
    send_.addrType = addrType;
    send_.sent = 0;
    send_.completeWritten = false;
    send_.peerAddrValid = false;
    send_.connectedFlag = send_.discoveredFlag = send_.acceptedFlag = false;
    send_.queuedFlag = send_.encOk = send_.doneFlag = send_.failFlag = false;
    send_.peerSendingFlag = false;
    send_.conn = 0xFFFF;
    send_.state = SendState::Connecting;
    send_.stateStartMs = nowMs();
    return startConnect(b);
}

void MessageTransfer::keepPicking()
{
    MutexGuard g(mutex_);
    if (send_.state == SendState::PickingPeer) send_.stateStartMs = nowMs();
}

void MessageTransfer::cancelSend()
{
    MutexGuard g(mutex_);
    if (send_.state == SendState::Idle) return;
    abortSend(Reason::Cancelled);
}

uint32_t MessageTransfer::sendProgress(uint32_t* outTotal) const
{
    if (outTotal) *outTotal = send_.totalLen;
    return send_.sent;
}

// =========================================================================
// Discovery
// =========================================================================

bool MessageTransfer::startDiscovery(uint32_t durationMs)
{
    auto* b = ble();
    if (!b || !b->isEnabled()) return false;
    return b->startScan(durationMs, true);
}

void MessageTransfer::stopDiscovery()
{
    auto* b = ble();
    if (b) b->stopScan();
}

bool MessageTransfer::discoveryDone() const
{
    auto* b = ble();
    return !b || b->isScanComplete();
}

uint8_t MessageTransfer::getPeers(PeerInfo* out, uint8_t maxPeers)
{
    if (!out || maxPeers == 0) return 0;
    auto* b = ble();
    if (!b) return 0;

    EXT_RAM_BSS_ATTR static cdc::hal::BleScanResult results[cdc::hal::IBluetoothController::MAX_SCAN_RESULTS];
    uint8_t n = b->getScanResults(results, cdc::hal::IBluetoothController::MAX_SCAN_RESULTS);

    uint8_t count = 0;
    for (uint8_t i = 0; i < n && count < maxPeers; ++i) {
        if (!results[i].badge) continue;
        PeerInfo& p = out[count];
        std::strncpy(p.name, results[i].name, sizeof(p.name) - 1);
        p.name[sizeof(p.name) - 1] = '\0';
        std::memcpy(p.addr, results[i].mac, 6);
        p.addrType = results[i].addrType;
        p.rssi = results[i].rssi;
        p.asleep = false;
        p.lastSeenMs = results[i].lastSeenMs;
        b->noteKnownBadgeSeen(p.addr, p.addrType);
        ++count;
    }
    return count;
}

uint8_t MessageTransfer::getNearbyPeers(PeerInfo* out, uint8_t maxPeers)
{
    if (!out || maxPeers == 0) return 0;
    constexpr uint8_t kMax = IBluetoothController::MAX_SCAN_RESULTS;
    EXT_RAM_BSS_ATTR static PeerInfo fresh[kMax];
    const uint8_t n = getPeers(fresh, kMax);
    for (uint8_t i = 0; i < n; ++i) held_.update(fresh[i]);
    held_.expire(nowMs());
    return held_.copy(out, maxPeers);
}

uint8_t MessageTransfer::getSendTargets(PeerInfo* out, uint8_t maxPeers)
{
    uint8_t count = getNearbyPeers(out, maxPeers);
    auto* b = ble();
    if (!b) return count;
    // A send to a known badge shows no code: its row carries the stored name,
    // not the name its beacon claims.
    for (uint8_t i = 0; i < count; ++i) {
        char stored[kNameBufSize];
        if (b->isKnownBadge(out[i].addr, out[i].addrType, stored, sizeof(stored)) && stored[0]) {
            std::memcpy(out[i].name, stored, sizeof(out[i].name));
        }
    }
    if (count >= maxPeers) return count;

    constexpr uint8_t kMaxKnown = IBluetoothController::MAX_KNOWN_BADGES;
    auto known = cdc::core::psramAlloc<cdc::hal::KnownBadgeInfo>(kMaxKnown);
    if (!known) return count;
    const uint8_t n = b->getKnownBadges(known.get(), kMaxKnown);
    const uint8_t nearby = count;
    for (uint8_t i = 0; i < n && count < maxPeers; ++i) {
        const auto& k = known[i];
        if (!k.seenRecently) continue;
        bool inRange = false;
        for (uint8_t j = 0; j < nearby && !inRange; ++j) {
            inRange = out[j].addrType == k.addrType && std::memcmp(out[j].addr, k.addr, 6) == 0;
        }
        if (inRange) continue;
        PeerInfo& p = out[count++];
        std::memcpy(p.name, k.name, sizeof(p.name));
        p.name[sizeof(p.name) - 1] = '\0';
        std::memcpy(p.addr, k.addr, 6);
        p.addrType = k.addrType;
        p.rssi = 0;
        p.asleep = true;
        p.lastSeenMs = 0;
    }
    return count;
}

// =========================================================================
// Receiver consent
// =========================================================================

uint32_t MessageTransfer::pendingConsentId() const
{
    return recv_.state == RecvState::AwaitingConsent ? recv_.offerId : 0;
}

bool MessageTransfer::getPendingConsent(char* peerName, size_t nameSize, char* mime,
                                        size_t mimeSize, const char** outDescKey,
                                        uint32_t* outSize, char* knownName,
                                        size_t knownSize, char* owner, size_t ownerSize) const
{
    MutexGuard g(const_cast<MessageTransfer*>(this)->mutex_);
    if (recv_.state != RecvState::AwaitingConsent) return false;
    if (peerName && nameSize) {
        std::strncpy(peerName, recv_.peerName, nameSize - 1);
        peerName[nameSize - 1] = '\0';
    }
    if (knownName && knownSize) {
        std::strncpy(knownName, recv_.knownName, knownSize - 1);
        knownName[knownSize - 1] = '\0';
    }
    if (mime && mimeSize) {
        std::strncpy(mime, recv_.mime, mimeSize - 1);
        mime[mimeSize - 1] = '\0';
    }
    if (owner && ownerSize) {
        std::strncpy(owner, recv_.owner.name, ownerSize - 1);
        owner[ownerSize - 1] = '\0';
    }
    if (outDescKey) *outDescKey = recv_.descKey;
    if (outSize) *outSize = recv_.totalLen;
    return true;
}

bool MessageTransfer::respondConsent(uint32_t offerId, bool accept)
{
    MutexGuard g(mutex_);
    if (recv_.state != RecvState::AwaitingConsent || recv_.offerId != offerId) return false;

    // The peer may have dropped while the prompt was up; don't proceed to a
    // 30 s encryption wait on a dead handle.
    if (recv_.failFlag) {
        teardownRecv(false, Reason::None);
        return false;
    }

    // Acceptance needs the unlocked badge; the UI unlocks before it accepts.
    if (accept && cdc::core::ModuleRegistry::instance().isLocked()) accept = false;

    if (accept) {
        promptBudget_[recv_.knownLink].unaccepted = 0;
        return acceptOffer(nowMs());
    } else {
        notifyStatusByte(recv_.conn, StatusOp::Decline, static_cast<uint8_t>(Reason::UserDeclined));
        extendQuiet(nowMs());
        teardownRecv(false, Reason::None);
    }
    return false;
}

bool MessageTransfer::deliveringSender(SenderInfo* out) const
{
    if (!out) return false;
    MutexGuard g(const_cast<MessageTransfer*>(this)->mutex_);
    if (recv_.state != RecvState::Delivering || recv_.handover != Handover::Running) return false;
    const char* name = recv_.knownLink ? recv_.knownName : recv_.peerName;
    std::strncpy(out->name, name, sizeof(out->name) - 1);
    out->name[sizeof(out->name) - 1] = '\0';
    if (recv_.peerAddrValid) {
        std::memcpy(out->addr, recv_.peerAddr, sizeof(out->addr));
    } else {
        std::memset(out->addr, 0, sizeof(out->addr));
    }
    out->addrType = recv_.peerAddrValid ? recv_.peerAddrType : 0;
    out->known = recv_.knownLink;
    return true;
}

uint32_t MessageTransfer::recvProgress(uint32_t* outTotal) const
{
    if (outTotal) *outTotal = recv_.totalLen;
    return recv_.received;
}

bool MessageTransfer::consumeResult(TransferResult* out)
{
    MutexGuard g(mutex_);
    if (!lastResultValid_) return false;
    if (out) *out = lastResult_;
    lastResultValid_ = false;
    return true;
}

// =========================================================================
// GATT server write callbacks (host task)
// =========================================================================

int MessageTransfer::onControlWrite(uint16_t conn, const uint8_t* data, uint16_t len)
{
    if (!data || len < 1) return 0;
    MutexGuard g(mutex_);

    const uint8_t op = data[0];

    if (op == static_cast<uint8_t>(ControlOp::Abort)) {
        if (recv_.state != RecvState::Idle && conn == recv_.conn) {
            recv_.failFlag = true;
            recv_.failReason = Reason::Disconnected;
        }
        return 0;
    }
    if (op != static_cast<uint8_t>(ControlOp::Offer)) return 0;

    // --- Bounds-first OFFER validation (never trust the wire) ---
    if (len < kOfferHeaderLen) {
        notifyStatusByte(conn, StatusOp::Decline, static_cast<uint8_t>(Reason::BadFrame));
        return 0;
    }
    const uint8_t  ver = data[1];
    const uint32_t totalLen = rdU32(&data[2]);
    const uint8_t  mimeLen = data[6];
    const uint8_t  nameLen = data[7] & kOfferNameLenMask;

    if (ver != kProtocolVersion || mimeLen == 0 || mimeLen > kMaxMimeLen ||
        (data[7] & kOfferNameLenReserved) != 0 ||
        static_cast<uint32_t>(kOfferHeaderLen) + mimeLen + nameLen > len) {
        notifyStatusByte(conn, StatusOp::Decline, static_cast<uint8_t>(Reason::BadFrame));
        return 0;
    }
    if (totalLen == 0 || totalLen > kMaxPayloadBytes) {
        notifyStatusByte(conn, StatusOp::Decline, static_cast<uint8_t>(Reason::TooLarge));
        return 0;
    }

    char mime[kMimeBufSize] = {};
    std::memcpy(mime, &data[kOfferHeaderLen], mimeLen);
    mime[mimeLen] = '\0';
    char name[kNameBufSize] = {};
    if (nameLen > 0) {
        std::memcpy(name, &data[kOfferHeaderLen + mimeLen], nameLen);
        name[nameLen] = '\0';
    }

    HandlerOwner owner;
    if (declineUnhandled(conn, mime, totalLen, owner)) return 0;

    const uint32_t now = nowMs();
    if (!rateLimitOk(conn, now)) {
        notifyStatus(conn, StatusOp::Busy);
        return 0;
    }

    if (offerFromSendTarget(conn)) send_.peerSendingFlag = true;
    enqueueOffer(conn, mime, totalLen, name, owner);
    return 0;
}

int MessageTransfer::onDataWrite(uint16_t conn, const uint8_t* data, uint16_t len)
{
    if (!data || len < 1) return 0;
    MutexGuard g(mutex_);

    if (recv_.state != RecvState::Receiving || conn != recv_.conn) return 0;

    const uint8_t op = data[0];

    if (op == static_cast<uint8_t>(DataOp::Chunk)) {
        if (len < kChunkHeaderLen || data[1] != kDataReserved) {
            recv_.failFlag = true;
            recv_.failReason = Reason::BadFrame;
            return 0;
        }
        const uint32_t payloadLen = static_cast<uint32_t>(len) - kChunkHeaderLen;
        // Subtraction-form bounds guard (no wrap): received <= total, payload <= remaining.
        // A chunk carries at least one byte.
        if (payloadLen == 0 || recv_.received > recv_.totalLen ||
            payloadLen > recv_.totalLen - recv_.received) {
            recv_.failFlag = true;
            recv_.failReason = Reason::BadFrame;
            return 0;
        }
        if (recv_.buf) {
            std::memcpy(recv_.buf.get() + recv_.received, &data[kChunkHeaderLen], payloadLen);
        }
        recv_.received += payloadLen;
        recv_.stateStartMs = nowMs();
        if (recv_.received - recv_.lastProgress >= kProgressStepBytes ||
            recv_.received == recv_.totalLen) {
            recv_.lastProgress = recv_.received;
            notifyStatusU32(conn, StatusOp::Progress, recv_.received);
        }
    } else if (op == static_cast<uint8_t>(DataOp::Complete)) {
        if (len < kCompleteLen || data[1] != kDataReserved) {
            recv_.failFlag = true;
            recv_.failReason = Reason::BadFrame;
            return 0;
        }
        if (recv_.received != recv_.totalLen) {
            recv_.failFlag = true;
            recv_.failReason = Reason::CrcMismatch;
            return 0;
        }
        recv_.expectedCrc = rdU32(&data[2]);
        recv_.completeReceived = true;  // tick verifies CRC + delivers
    }
    return 0;
}

// =========================================================================
// Shared BLE callbacks (host task)
// =========================================================================

void MessageTransfer::onConnect(uint16_t conn)
{
    MutexGuard g(mutex_);
    if (send_.state != SendState::Connecting || send_.conn != 0xFFFF || send_.failFlag) return;
    auto* b = ble();
    // Only the link this send opened to the chosen peer carries it.
    if (!b || !b->isCentralLinkTo(conn, send_.addr, send_.addrType)) return;
    send_.conn = conn;
    if (b->setBadgePairing(conn)) {
        send_.connectedFlag = true;
    } else {
        send_.failFlag = true;
        send_.failReason = Reason::Disconnected;
    }
}

void MessageTransfer::onDisconnect(uint16_t conn, int reason)
{
    (void)reason;
    MutexGuard g(mutex_);
    // The first failure names the outcome: a Decline or Error notified just
    // before the peer drops the link keeps its reason.
    if (send_.state != SendState::Idle && conn == send_.conn) {
        send_.conn = 0xFFFF;
        if (!send_.failFlag) send_.failReason = Reason::Disconnected;
        send_.failFlag = true;
    }
    if (recv_.state != RecvState::Idle && conn == recv_.conn) {
        if (recv_.state == RecvState::Done) {
            resetRecv();  // graceful close after a successful transfer
        } else {
            recv_.conn = 0xFFFF;
            // A payload being delivered is finished locally; the result is
            // still recorded, only the sender can no longer be told.
            if (recv_.state != RecvState::Delivering) {
                recv_.failFlag = true;
                recv_.failReason = Reason::Disconnected;
            }
        }
    }
    dropQueuedForConn(conn);
}

void MessageTransfer::onServiceDiscovered(
    uint16_t conn, const IBluetoothController::DiscoveredService* svc, bool complete)
{
    MutexGuard g(mutex_);
    if (send_.state != SendState::Discovering || conn != send_.conn || !complete) return;
    if (!svc) {
        send_.failFlag = true;
        send_.failReason = Reason::BadFrame;
        return;
    }

    const BleUuid ctrl = BleUuid::from128(kMsgControlUuid);
    const BleUuid stat = BleUuid::from128(kMsgStatusUuid);
    const BleUuid data = BleUuid::from128(kMsgDataUuid);

    send_.ctrlHandle = send_.statusHandle = send_.dataHandle = send_.statusCccd = 0;
    for (uint8_t i = 0; i < svc->numCharacteristics; ++i) {
        const auto& chr = svc->characteristics[i];
        if (chr.uuid == ctrl) {
            send_.ctrlHandle = chr.valueHandle;
        } else if (chr.uuid == stat) {
            send_.statusHandle = chr.valueHandle;
            send_.statusCccd = chr.valueHandle + 1;
        } else if (chr.uuid == data) {
            send_.dataHandle = chr.valueHandle;
        }
    }
    if (send_.ctrlHandle == 0 || send_.dataHandle == 0 || send_.statusHandle == 0) {
        send_.failFlag = true;
        send_.failReason = Reason::BadFrame;
        return;
    }
    send_.discoveredFlag = true;
}

void MessageTransfer::onNotification(uint16_t conn, uint16_t attr, const uint8_t* data, uint16_t len)
{
    (void)attr;
    MutexGuard g(mutex_);
    if (send_.state == SendState::Idle || conn != send_.conn || !data || len < 1) return;

    switch (static_cast<StatusOp>(data[0])) {
        case StatusOp::Accept:
            send_.acceptedFlag = true;
            break;
        case StatusOp::Decline:
            send_.failFlag = true;
            send_.failReason = (len >= 2) ? static_cast<Reason>(data[1]) : Reason::UserDeclined;
            break;
        case StatusOp::Busy:
            send_.failFlag = true;
            send_.failReason = Reason::Busy;
            break;
        case StatusOp::Queued:
            send_.queuedFlag = true;
            break;
        case StatusOp::Error:
            send_.failFlag = true;
            send_.failReason = (len >= 2) ? static_cast<Reason>(data[1]) : Reason::None;
            break;
        case StatusOp::Done:
            send_.doneFlag = true;
            break;
        default:
            break;
    }
}

void MessageTransfer::onWriteComplete(uint16_t conn, uint16_t attr, int status)
{
    (void)attr;
    MutexGuard g(mutex_);
    if (send_.state == SendState::Idle || conn != send_.conn) return;
    if (status != 0) {
        send_.failFlag = true;
        send_.failReason = Reason::Disconnected;
    }
}

void MessageTransfer::onEncChange(uint16_t conn, int status)
{
    MutexGuard g(mutex_);

    // Sender side: the stored key of a known badge, or the badge pairing.
    if ((send_.state == SendState::Securing || send_.state == SendState::AwaitingEncrypt) &&
        conn == send_.conn) {
        if (status == 0) {
            uint8_t a[6]; uint8_t t = 0;
            if (ble() && ble()->getPeerIdAddr(conn, a, &t)) {
                std::memcpy(send_.peerAddr, a, 6);
                send_.peerAddrType = t;
                send_.peerAddrValid = true;
                if (send_.persistent) {
                    rememberSessionPeer(a, t);
                } else if (send_.state == SendState::AwaitingEncrypt) {
                    forgetSessionPeer(a, t);
                }
            }
            send_.encOk = true;
        } else {
            send_.failFlag = true;
            send_.failReason = Reason::PairFailed;
        }
        return;
    }

    // Receiver side: allocate the reassembly buffer before chunks arrive.
    if (recv_.state == RecvState::AwaitingEncrypt && conn == recv_.conn) {
        if (status == 0) {
            // A new pairing: the trust belonged to the key it replaces.
            forgetSessionPeer(recv_.peerAddr, recv_.peerAddrType);
            beginReceiving(nowMs());
        } else {
            recv_.failFlag = true;
            recv_.failReason = Reason::PairFailed;
        }
    }
}

bool MessageTransfer::acceptOffer(uint32_t now)
{
    // The sender pairs after Accept: that pairing is a badge pairing.
    if (!ble() || !ble()->setBadgePairing(recv_.conn)) {
        teardownRecv(false, Reason::None);  // link gone
        return false;
    }
    notifyStatus(recv_.conn, StatusOp::Accept);
    recv_.stateStartMs = now;
    if (recv_.knownLink) {
        // Encrypted with the known badge's key before the offer: no pairing follows.
        beginReceiving(now);
    } else {
        recv_.state = RecvState::AwaitingEncrypt;
    }
    return true;
}

void MessageTransfer::beginReceiving(uint32_t now)
{
    recv_.buf = cdc::core::psramAlloc<uint8_t>(recv_.totalLen);
    if (!recv_.buf) {
        recv_.state = RecvState::AwaitingEncrypt;
        recv_.failFlag = true;
        recv_.failReason = Reason::TooLarge;
        return;
    }
    recv_.received = 0;
    recv_.lastProgress = 0;
    recv_.completeReceived = false;
    recv_.state = RecvState::Receiving;
    recv_.stateStartMs = now;
}

// =========================================================================
// Status notifications
// =========================================================================

void MessageTransfer::notifyStatus(uint16_t conn, StatusOp op)
{
    auto* b = ble();
    if (!b || conn == 0xFFFF || statusValueHandle_ == 0) return;
    uint8_t buf[1] = {static_cast<uint8_t>(op)};
    b->sendNotification(conn, statusValueHandle_, buf, sizeof(buf));
}

void MessageTransfer::notifyStatusByte(uint16_t conn, StatusOp op, uint8_t arg)
{
    auto* b = ble();
    if (!b || conn == 0xFFFF || statusValueHandle_ == 0) return;
    uint8_t buf[2] = {static_cast<uint8_t>(op), arg};
    b->sendNotification(conn, statusValueHandle_, buf, sizeof(buf));
}

void MessageTransfer::notifyStatusU32(uint16_t conn, StatusOp op, uint32_t value)
{
    auto* b = ble();
    if (!b || conn == 0xFFFF || statusValueHandle_ == 0) return;
    uint8_t buf[5];
    buf[0] = static_cast<uint8_t>(op);
    wrU32(&buf[1], value);
    b->sendNotification(conn, statusValueHandle_, buf, sizeof(buf));
}

// =========================================================================
// Receiver helpers
// =========================================================================

void MessageTransfer::enqueueOffer(uint16_t conn, const char* mime, uint32_t totalLen,
                                   const char* name, const HandlerOwner& owner)
{
    int slot = -1;
    for (size_t i = 0; i < queue_.size(); ++i) {
        if (!queue_[i].used) {
            slot = static_cast<int>(i);
            break;
        }
    }
    if (slot < 0) {
        notifyStatus(conn, StatusOp::Busy);  // queue full -> graceful saturation
        return;
    }
    PendingOffer& q = queue_[static_cast<size_t>(slot)];
    q.used = true;
    q.conn = conn;
    std::strncpy(q.mime, mime, sizeof(q.mime) - 1);
    q.mime[sizeof(q.mime) - 1] = '\0';
    std::strncpy(q.peerName, name, sizeof(q.peerName) - 1);
    q.peerName[sizeof(q.peerName) - 1] = '\0';
    q.descKey = registry_.descKey(mime);
    q.owner = owner;
    q.totalLen = totalLen;
    q.enqueuedMs = nowMs();

    if (recv_.state != RecvState::Idle) {
        notifyStatus(conn, StatusOp::Queued);
    }
}

void MessageTransfer::dropQueuedForConn(uint16_t conn)
{
    for (auto& q : queue_) {
        if (q.used && q.conn == conn) q.used = false;
    }
}

uint32_t MessageTransfer::PromptBudget::windowMs() const
{
    return kPromptWindowMs << (unaccepted / kMaxPromptsPerWindow);
}

bool MessageTransfer::tryConsumePromptBudget(bool knownLink, uint32_t now)
{
    PromptBudget& p = promptBudget_[knownLink];
    const uint32_t elapsed = now - p.windowStartMs;
    if (elapsed > p.windowMs()) {
        if (elapsed > (kPromptWindowMs << kPromptMaxDoublings)) p.unaccepted = 0;
        p.windowStartMs = now;
        p.inWindow = 0;
    }
    if (p.inWindow >= kMaxPromptsPerWindow) return false;
    ++p.inWindow;
    if (p.unaccepted < kPromptMaxDoublings * kMaxPromptsPerWindow) ++p.unaccepted;
    return true;
}

void MessageTransfer::extendQuiet(uint32_t now)
{
    if (!recv_.peerAddrValid) return;
    const uint8_t* a = recv_.peerAddr;
    const uint8_t t = recv_.peerAddrType;

    QuietEntry* e = nullptr;
    for (auto& q : quiet_) {
        if (q.used && q.knownLink == recv_.knownLink && q.addrType == t &&
            std::memcmp(q.addr, a, 6) == 0) {
            e = &q;
            break;
        }
    }
    if (!e) {
        e = &quiet_[0];
        for (auto& q : quiet_) {
            if (!q.used) {
                e = &q;
                break;
            }
            if (quietRemainingMs(q, now) < quietRemainingMs(*e, now)) e = &q;
        }
        e->used = true;
        e->knownLink = recv_.knownLink;
        std::memcpy(e->addr, a, 6);
        e->addrType = t;
        e->declines = 0;
    }
    if (e->declines <= kQuietMaxDoublings) ++e->declines;
    e->startMs = now;
}

bool MessageTransfer::isQuiet(const uint8_t addr[6], uint8_t addrType, bool knownLink,
                              uint32_t now) const
{
    for (const auto& q : quiet_) {
        if (q.used && q.knownLink == knownLink && q.addrType == addrType && std::memcmp(q.addr, addr, 6) == 0) {
            return quietRemainingMs(q, now) > 0;
        }
    }
    return false;
}

uint32_t MessageTransfer::quietRemainingMs(const QuietEntry& q, uint32_t now)
{
    const uint32_t elapsed = now - q.startMs;
    const uint32_t period = kQuietCooldownMs << (q.declines - 1);
    return elapsed < period ? period - elapsed : 0;
}

bool MessageTransfer::rateLimitOk(uint16_t conn, uint32_t now)
{
    RateEntry* e = nullptr;
    for (auto& r : rate_) {
        if (r.used && r.conn == conn) {
            e = &r;
            break;
        }
    }
    if (!e) {
        for (auto& r : rate_) {
            if (!r.used) {
                e = &r;
                e->used = true;
                e->conn = conn;
                e->windowStartMs = now;
                e->offers = 0;
                break;
            }
        }
    }
    if (!e) return true;  // table full: do not over-restrict (global budget still applies)
    if (now - e->windowStartMs > kOfferWindowMs) {
        e->windowStartMs = now;
        e->offers = 0;
    }
    if (e->offers >= kMaxOffersPerWindow) return false;
    ++e->offers;
    return true;
}

void MessageTransfer::promoteNextOffer(uint32_t now)
{
    // A send that yields to its target's offer ends first (tickSend()).
    if (recv_.state != RecvState::Idle || send_.peerSendingFlag) return;

    int head = -1;
    uint32_t oldest = 0;
    for (size_t i = 0; i < queue_.size(); ++i) {
        if (!queue_[i].used) continue;
        if (head < 0 || queue_[i].enqueuedMs < oldest) {
            oldest = queue_[i].enqueuedMs;
            head = static_cast<int>(i);
        }
    }
    if (head < 0) return;

    PendingOffer& q = queue_[static_cast<size_t>(head)];

    if (now - q.enqueuedMs > kQueueWaitTimeoutMs) {
        notifyStatusByte(q.conn, StatusOp::Error, static_cast<uint8_t>(Reason::Timeout));
        q.used = false;
        return;
    }

    // Any radio can claim an address: only a link encrypted with the key of a
    // known badge proves the peer. An offer over such a link from a session
    // peer (this badge itself sent to it with the persistent flag) skips the
    // consent prompt and the prompt budget, but only on the unlocked badge.
    uint8_t a[6] = {}; uint8_t t = 0;
    const bool haveAddr = ble() && ble()->getPeerIdAddr(q.conn, a, &t);
    char knownName[kNameBufSize] = {};
    const bool knownLink = haveAddr && ble()->isKnownBadgeLink(q.conn, knownName, sizeof(knownName));
    const bool autoAccept = knownLink && isSessionPeer(a, t) &&
                            !cdc::core::ModuleRegistry::instance().isLocked();

    // A peer in its quiet period is told its offer was declined, since the
    // user declined or ignored its last one; a spent prompt budget is Busy.
    if (!autoAccept && haveAddr && isQuiet(a, t, knownLink, now)) {
        notifyStatusByte(q.conn, StatusOp::Decline, static_cast<uint8_t>(Reason::UserDeclined));
        q.used = false;
        return;
    }
    if (!autoAccept && !tryConsumePromptBudget(knownLink, now)) {
        notifyStatus(q.conn, StatusOp::Busy);
        q.used = false;
        return;
    }
    recv_.knownLink = knownLink;
    std::memcpy(recv_.knownName, knownName, sizeof(recv_.knownName));
    if (knownLink && knownName[0] == '\0') {
        // Known without a stored name; the name of the offer is only a claim.
        recv_.knownName[0] = '?';
        recv_.knownName[1] = '\0';
    }

    recv_.conn = q.conn;
    std::strncpy(recv_.mime, q.mime, sizeof(recv_.mime) - 1);
    recv_.mime[sizeof(recv_.mime) - 1] = '\0';
    std::strncpy(recv_.peerName, q.peerName, sizeof(recv_.peerName) - 1);
    recv_.peerName[sizeof(recv_.peerName) - 1] = '\0';
    recv_.descKey = q.descKey;
    recv_.owner = q.owner;
    recv_.totalLen = q.totalLen;
    recv_.received = 0;
    recv_.lastProgress = 0;
    recv_.completeReceived = false;
    recv_.peerAddrValid = haveAddr;
    std::memcpy(recv_.peerAddr, a, sizeof(recv_.peerAddr));
    recv_.peerAddrType = t;
    recv_.encOk = false;
    recv_.failFlag = false;
    recv_.failReason = Reason::None;
    recv_.stateStartMs = now;
    recv_.sessionStartMs = now;
    q.used = false;

    if (autoAccept) {
        acceptOffer(now);
    } else {
        if (++lastOfferId_ == 0) ++lastOfferId_;
        recv_.offerId = lastOfferId_;
        recv_.state = RecvState::AwaitingConsent;
        if (!cdc::core::EventBus::instance().publish(cdc::core::EventType::BLE_CONSENT_REQUEST)) {
            // No prompt will show this offer.
            notifyStatus(recv_.conn, StatusOp::Busy);
            teardownRecv(false, Reason::None);
        }
    }
}

void MessageTransfer::tickRecv(uint32_t now)
{
    if (recv_.state != RecvState::Idle && recv_.state != RecvState::Done &&
        now - recv_.sessionStartMs > kSessionTimeoutMs) {
        teardownRecv(true, Reason::Timeout);
        return;
    }

    switch (recv_.state) {
        case RecvState::Idle:
            promoteNextOffer(now);
            break;

        case RecvState::AwaitingConsent:
            if (recv_.failFlag) {
                teardownRecv(false, recv_.failReason);
            } else if (now - recv_.stateStartMs > kConsentTimeoutMs) {
                extendQuiet(now);
                teardownRecv(true, Reason::Timeout);
            }
            break;

        case RecvState::AwaitingEncrypt:
            if (recv_.failFlag) {
                teardownRecv(true, recv_.failReason);
            } else if (now - recv_.stateStartMs > kEncryptTimeoutMs) {
                teardownRecv(true, Reason::Timeout);
            }
            break;

        case RecvState::Receiving:
            if (recv_.failFlag) {
                teardownRecv(true, recv_.failReason);
            } else if (recv_.completeReceived) {
                if (crc32(recv_.buf.get(), recv_.totalLen) != recv_.expectedCrc) {
                    teardownRecv(true, Reason::CrcMismatch);
                    break;
                }
                recv_.state = RecvState::Delivering;  // tick() runs deliverPayload()
                recv_.handover = Handover::Ready;
                recv_.stateStartMs = now;
            } else if (now - recv_.stateStartMs > kTransferIdleTimeoutMs) {
                teardownRecv(true, Reason::Timeout);
            }
            break;

        case RecvState::Delivering:
            if (recv_.handover == Handover::Delivered || recv_.handover == Handover::Failed) {
                finishDelivery(recv_.handover == Handover::Delivered, now);
            } else if (recv_.handover == Handover::Running &&
                       now - recv_.stateStartMs > kTransferIdleTimeoutMs) {
                teardownRecv(true, Reason::Timeout);
            }
            break;

        case RecvState::Done:
            if (now - recv_.stateStartMs > kDoneGraceMs) {
                uint16_t conn = recv_.conn;
                resetRecv();
                if (conn != 0xFFFF && ble()) ble()->disconnectHandle(conn);
            }
            break;

        default:
            break;
    }
}

void MessageTransfer::deliverPayload()
{
    cdc::core::PsramUniquePtr<uint8_t> buf;
    uint32_t len = 0;
    char mime[kMimeBufSize];
    char peerName[kNameBufSize];
    DeliverFn live;
    DeferredDeliverFn deferred;
    char pluginId[kPluginIdBufSize];
    uint32_t deliveryId = 0;
    {
        MutexGuard g(mutex_);
        if (recv_.state != RecvState::Delivering || recv_.handover != Handover::Ready) return;
        recv_.handover = Handover::Running;
        deliveryId = ++deliveryId_;
        buf = std::move(recv_.buf);
        len = recv_.totalLen;
        std::memcpy(mime, recv_.mime, sizeof(mime));
        std::memcpy(peerName, recv_.peerName, sizeof(peerName));
        std::memcpy(pluginId, recv_.owner.id, sizeof(pluginId));
        // The payload goes only to the handler the consent named.
        live = registry_.handler(mime);
        if (!live) {
            if (pluginId[0]) deferred = deferredDeliver_;
        } else if (std::strcmp(registry_.owner(mime).id, pluginId) != 0) {
            LOG_W(TAG, "Handler of an accepted payload changed, payload dropped");
            live = nullptr;
        }
    }

    bool ok = false;
    if (live) {
        ok = live(buf.get(), len, mime, peerName);
    } else if (deferred) {
        // Handled by a not-yet-loaded plugin: the plugin task loads it,
        // dispatches the payload and reports back via completeDeferredDelivery().
        ok = deferred(buf.get(), len, mime, pluginId, deliveryId);
    }
    buf.reset();

    MutexGuard g(mutex_);
    if (recv_.state != RecvState::Delivering || recv_.handover != Handover::Running) return;
    if (live || !ok) recv_.handover = ok ? Handover::Delivered : Handover::Failed;
}

void MessageTransfer::finishDelivery(bool delivered, uint32_t now)
{
    if (!delivered) {
        teardownRecv(true, Reason::BadFrame);
        return;
    }
    notifyStatus(recv_.conn, StatusOp::Done);
    reportReceive(true);
    storeRecvResult(true, Reason::None);
    if (recv_.peerAddrValid) {
        scheduleKnown(KnownAction::Commit, recv_.peerAddr, recv_.peerAddrType, recv_.peerName);
    }
    cdc::core::EventBus::instance().publish(cdc::core::EventType::BLE_EXCHANGE_COMPLETE);
    recv_.handover = Handover::None;
    recv_.state = RecvState::Done;  // grace before disconnect (let DONE flush)
    recv_.stateStartMs = now;
}

void MessageTransfer::teardownRecv(bool sendError, Reason reason)
{
    uint16_t conn = recv_.conn;
    if (sendError) {
        notifyStatusByte(conn, StatusOp::Error, static_cast<uint8_t>(reason));
        reportReceive(false);
        storeRecvResult(false, reason);
        cdc::core::EventBus::instance().publish(cdc::core::EventType::BLE_EXCHANGE_COMPLETE);
    }
    resetRecv();
    if (conn != 0xFFFF && ble()) ble()->disconnectHandle(conn);
}

void MessageTransfer::resetRecv()
{
    recv_.state = RecvState::Idle;
    recv_.handover = Handover::None;
    recv_.conn = 0xFFFF;
    recv_.mime[0] = '\0';
    recv_.peerName[0] = '\0';
    recv_.descKey = nullptr;
    recv_.totalLen = 0;
    recv_.received = 0;
    recv_.lastProgress = 0;
    recv_.sessionStartMs = 0;
    recv_.expectedCrc = 0;
    recv_.completeReceived = false;
    recv_.peerAddrValid = false;
    recv_.knownName[0] = '\0';
    recv_.knownLink = false;
    recv_.owner = HandlerOwner{};
    recv_.encOk = false;
    recv_.failFlag = false;
    recv_.failReason = Reason::None;
    recv_.buf.reset();
}

// =========================================================================
// Sender helpers
// =========================================================================

uint16_t MessageTransfer::mtuPayload() const
{
    auto* b = ble();
    uint16_t mtu = b ? b->getMtu(send_.conn) : 20;
    return mtu < 20 ? 20 : mtu;
}

void MessageTransfer::streamChunks()
{
    auto* b = ble();
    if (!b || !send_.buf) return;

    uint8_t frame[kFrameBufLen];
    const uint16_t mtu = mtuPayload();
    if (mtu <= kChunkHeaderLen) return;
    // Clamp to the stack frame buffer: never trust the negotiated MTU to stay
    // within sizeof(frame) (a larger CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU must not
    // overflow this buffer).
    uint16_t maxChunk = mtu - kChunkHeaderLen;
    if (maxChunk > sizeof(frame) - kChunkHeaderLen) {
        maxChunk = sizeof(frame) - kChunkHeaderLen;
    }
    while (send_.sent < send_.totalLen) {
        const uint32_t remaining = send_.totalLen - send_.sent;
        const uint16_t chunk =
            static_cast<uint16_t>(remaining > maxChunk ? maxChunk : remaining);
        frame[0] = static_cast<uint8_t>(DataOp::Chunk);
        frame[1] = kDataReserved;
        std::memcpy(&frame[kChunkHeaderLen], send_.buf.get() + send_.sent, chunk);
        if (!b->writeCharacteristic(send_.conn, send_.dataHandle, frame,
                                    kChunkHeaderLen + chunk, false)) {
            return;  // congested; resume next tick
        }
        send_.sent += chunk;
        send_.stateStartMs = nowMs();
    }

    if (!send_.completeWritten) {
        uint8_t comp[kCompleteLen];
        comp[0] = static_cast<uint8_t>(DataOp::Complete);
        comp[1] = kDataReserved;
        wrU32(&comp[2], send_.crc);
        if (b->writeCharacteristic(send_.conn, send_.dataHandle, comp, kCompleteLen, true)) {
            send_.completeWritten = true;
            send_.stateStartMs = nowMs();
        }
    }
}

void MessageTransfer::tickSend(uint32_t now)
{
    switch (send_.state) {
        case SendState::Idle:
            break;

        case SendState::PickingPeer:
            // The UI owns the picker and keeps it alive while it is open;
            // bail out if it never resolves so the buffered payload + busy
            // state don't wedge future sends.
            if (now - send_.stateStartMs > kQueueWaitTimeoutMs) {
                abortSend(Reason::Timeout);
            }
            break;

        case SendState::Connecting:
            if (send_.failFlag) {
                teardownSend(false, send_.failReason);
            } else if (send_.peerSendingFlag) {
                abortSend(Reason::PeerSending);
            } else if (send_.connectedFlag) {
                send_.connectedFlag = false;
                auto* b = ble();
                if (b && b->discoverServiceByUuid(send_.conn, BleUuid::from128(kMsgServiceUuid))) {
                    send_.state = SendState::Discovering;
                    send_.stateStartMs = now;
                } else {
                    teardownSend(false, Reason::Disconnected);
                }
            } else if (now - send_.stateStartMs > send_.connectTimeoutMs) {
                abortSend(Reason::Timeout);
            }
            break;

        case SendState::Discovering:
            if (send_.failFlag) {
                teardownSend(false, send_.failReason);
            } else if (send_.discoveredFlag) {
                send_.discoveredFlag = false;
                auto* b = ble();
                if (!b) {
                    teardownSend(false, Reason::Disconnected);
                    break;
                }
                b->enableNotifications(send_.conn, send_.statusCccd);

                // A known badge proves itself with its stored key before the offer.
                uint8_t a[6]; uint8_t t = 0;
                if (b->getPeerIdAddr(send_.conn, a, &t) && b->isKnownBadge(a, t, nullptr, 0)) {
                    std::memcpy(send_.peerAddr, a, 6);
                    send_.peerAddrType = t;
                    send_.peerAddrValid = true;
                    if (b->initiateSecurity(send_.conn)) {
                        send_.state = SendState::Securing;
                        send_.stateStartMs = now;
                    } else {
                        teardownSend(false, Reason::PairFailed);
                    }
                    break;
                }
                writeOffer(now);
            } else if (now - send_.stateStartMs > kDiscoveryTimeoutMs) {
                abortSend(Reason::Timeout);
            }
            break;

        case SendState::Securing:
            // After the stored key of a known badge failed, the next transfer
            // pairs anew with the code. The key stays: any device can take the
            // badge's address and fail the encryption.
            if (send_.failFlag || now - send_.stateStartMs > kSecureTimeoutMs) {
                scheduleKnown(KnownAction::KeyFailed, send_.peerAddr, send_.peerAddrType, "");
                if (send_.failFlag) {
                    teardownSend(false, send_.failReason);
                } else {
                    abortSend(Reason::Timeout);
                }
            } else if (send_.encOk) {
                send_.encOk = false;
                send_.secured = true;
                writeOffer(now);
            }
            break;

        case SendState::Offering:
            if (send_.failFlag) {
                teardownSend(false, send_.failReason);
            } else if (send_.acceptedFlag) {
                send_.acceptedFlag = false;
                auto* b = ble();
                if (send_.secured) {
                    send_.state = SendState::Streaming;
                    send_.stateStartMs = now;
                    streamChunks();
                } else if (b && b->initiateSecurity(send_.conn)) {
                    send_.state = SendState::AwaitingEncrypt;
                    send_.stateStartMs = now;
                } else {
                    teardownSend(false, Reason::PairFailed);
                }
            } else {
                if (send_.queuedFlag) {
                    send_.queuedFlag = false;
                    send_.stateStartMs = now;  // extend wait while queued
                }
                if (now - send_.stateStartMs > kQueueWaitTimeoutMs) {
                    abortSend(Reason::Timeout);
                }
            }
            break;

        case SendState::AwaitingEncrypt:
            if (send_.failFlag) {
                teardownSend(false, send_.failReason);
            } else if (send_.encOk) {
                send_.encOk = false;
                send_.state = SendState::Streaming;
                send_.stateStartMs = now;
                streamChunks();
            } else if (now - send_.stateStartMs > kEncryptTimeoutMs) {
                abortSend(Reason::Timeout);
            }
            break;

        case SendState::Streaming:
            if (send_.failFlag) {
                teardownSend(false, send_.failReason);
            } else if (send_.doneFlag) {
                if (send_.peerAddrValid) {
                    scheduleKnown(KnownAction::Commit, send_.peerAddr, send_.peerAddrType, "");
                }
                teardownSend(true, Reason::None);
            } else {
                if (send_.sent < send_.totalLen || !send_.completeWritten) {
                    streamChunks();
                }
                // stateStartMs advances on each successful chunk/COMPLETE write,
                // so this also catches a mid-stream congestion stall (no guard on
                // completeWritten, else a stuck stream would never time out).
                if (now - send_.stateStartMs > kTransferIdleTimeoutMs) {
                    abortSend(Reason::Timeout);
                }
            }
            break;

        default:
            break;
    }
}

void MessageTransfer::writeOffer(uint32_t now)
{
    auto* b = ble();
    if (!b) {
        teardownSend(false, Reason::Disconnected);
        return;
    }
    const uint8_t mimeLen = static_cast<uint8_t>(strnlen(send_.mime, kMaxMimeLen));
    const char* bname = beacon_.getName();
    uint8_t nameLen = static_cast<uint8_t>(strnlen(bname, kMaxNameLen));
    // Bound the OFFER to both the negotiated MTU and the frame buffer.
    uint16_t mtu = mtuPayload();
    if (mtu > kFrameBufLen) mtu = kFrameBufLen;
    uint16_t need = kOfferHeaderLen + mimeLen + nameLen;
    if (need > mtu) {
        if (static_cast<uint16_t>(kOfferHeaderLen + mimeLen) > mtu) {
            teardownSend(false, Reason::BadFrame);
            return;
        }
        nameLen = static_cast<uint8_t>(mtu - kOfferHeaderLen - mimeLen);
        need = kOfferHeaderLen + mimeLen + nameLen;
    }
    uint8_t frame[kFrameBufLen];
    frame[0] = static_cast<uint8_t>(ControlOp::Offer);
    frame[1] = kProtocolVersion;
    wrU32(&frame[2], send_.totalLen);
    frame[6] = mimeLen;
    frame[7] = nameLen | (send_.persistent ? kOfferFlagPersist : 0);
    std::memcpy(&frame[kOfferHeaderLen], send_.mime, mimeLen);
    if (nameLen > 0) {
        std::memcpy(&frame[kOfferHeaderLen + mimeLen], bname, nameLen);
    }
    if (b->writeCharacteristic(send_.conn, send_.ctrlHandle, frame, need, true)) {
        send_.state = SendState::Offering;
        send_.stateStartMs = now;
    } else {
        teardownSend(false, Reason::Disconnected);
    }
}

void MessageTransfer::markSendStarted()
{
    sendOutcome_.state = SendOutcome::State::Pending;
    sendOutcome_.reason = Reason::None;
    ++sendOutcome_.seq;
}

MessageTransfer::SendOutcome MessageTransfer::sendOutcome() const
{
    MutexGuard g(mutex_);
    return sendOutcome_;
}

void MessageTransfer::teardownSend(bool ok, Reason reason)
{
    storeResult(ok, true, reason, send_.mime, "");
    sendOutcome_.state = ok ? SendOutcome::State::Done : SendOutcome::State::Failed;
    sendOutcome_.reason = ok ? Reason::None : reason;
    sendOutcome_.stage = send_.state;
    if (!ok) {
        LOG_W(TAG, "Send failed: reason %u in state %u", static_cast<unsigned>(reason),
              static_cast<unsigned>(send_.state));
    }
    const uint16_t conn = send_.conn;
    const bool connectPending = send_.state == SendState::Connecting && !send_.failFlag;
    resetSend();
    auto* b = ble();
    if (b) {
        if (conn != 0xFFFF) {
            b->disconnectHandle(conn);
        } else if (connectPending) {
            b->cancelConnect();
        }
    }
    cdc::core::EventBus::instance().publish(cdc::core::EventType::BLE_EXCHANGE_COMPLETE);
}

void MessageTransfer::abortSend(Reason reason)
{
    auto* b = ble();
    if (b && send_.conn != 0xFFFF && send_.ctrlHandle != 0) {
        const uint8_t frame = static_cast<uint8_t>(ControlOp::Abort);
        if (!b->writeCharacteristic(send_.conn, send_.ctrlHandle, &frame, sizeof(frame), true)) {
            LOG_W(TAG, "Abort write failed");
        }
    }
    teardownSend(false, reason);
}

void MessageTransfer::resetSend()
{
    send_.state = SendState::Idle;
    send_.conn = 0xFFFF;
    send_.mime[0] = '\0';
    send_.totalLen = 0;
    send_.sent = 0;
    send_.crc = 0;
    send_.ctrlHandle = send_.statusHandle = send_.statusCccd = send_.dataHandle = 0;
    send_.peerAddrValid = false;
    send_.completeWritten = false;
    send_.persistent = false;
    send_.secured = false;
    send_.reason = Reason::None;
    send_.connectedFlag = send_.discoveredFlag = send_.acceptedFlag = false;
    send_.queuedFlag = send_.encOk = send_.doneFlag = send_.failFlag = false;
    send_.peerSendingFlag = false;
    send_.failReason = Reason::None;
    send_.buf.reset();
    interactiveReq_ = false;
}

// =========================================================================
// Session peers (runtime-only trust)
// =========================================================================

bool MessageTransfer::isSessionPeer(const uint8_t addr[6], uint8_t addrType) const
{
    for (const auto& p : sessionPeers_) {
        if (p.used && p.addrType == addrType && std::memcmp(p.addr, addr, 6) == 0) return true;
    }
    return false;
}

void MessageTransfer::rememberSessionPeer(const uint8_t addr[6], uint8_t addrType)
{
    if (isSessionPeer(addr, addrType)) return;
    for (auto& p : sessionPeers_) {
        if (!p.used) {
            p.used = true;
            std::memcpy(p.addr, addr, 6);
            p.addrType = addrType;
            LOG_I(TAG, "Session peer remembered");
            return;
        }
    }
    LOG_W(TAG, "session-peer table full; peer not remembered");
}

void MessageTransfer::forgetSessionPeer(const uint8_t addr[6], uint8_t addrType)
{
    for (auto& p : sessionPeers_) {
        if (p.addrType == addrType && std::memcmp(p.addr, addr, 6) == 0) p.used = false;
    }
}

void MessageTransfer::forgetAllSessionPeers()
{
    for (auto& p : sessionPeers_) p.used = false;
}

void MessageTransfer::storeResult(bool ok, bool wasSend, Reason reason, const char* mime,
                                  const char* peerName)
{
    lastResult_.ok = ok;
    lastResult_.wasSend = wasSend;
    lastResult_.reason = reason;
    lastResult_.stage = wasSend ? send_.state : SendState::Idle;
    std::strncpy(lastResult_.mime, mime ? mime : "", sizeof(lastResult_.mime) - 1);
    lastResult_.mime[sizeof(lastResult_.mime) - 1] = '\0';
    std::strncpy(lastResult_.peerName, peerName ? peerName : "", sizeof(lastResult_.peerName) - 1);
    lastResult_.peerName[sizeof(lastResult_.peerName) - 1] = '\0';
    lastResult_.descKey = nullptr;
    lastResult_.owner[0] = '\0';
    lastResult_.open = nullptr;
    lastResultValid_ = true;
}

void MessageTransfer::storeRecvResult(bool ok, Reason reason)
{
    storeResult(ok, false, reason, recv_.mime, recv_.knownLink ? recv_.knownName : recv_.peerName);
    lastResult_.descKey = recv_.descKey;
    std::memcpy(lastResult_.owner, recv_.owner.name, sizeof(lastResult_.owner));
    if (ok) lastResult_.open = registry_.opener(recv_.mime);
}

void MessageTransfer::reportReceive(bool ok) const
{
    const feedback_result_t result = ok ? FEEDBACK_OK : FEEDBACK_FAILED;
    if (recv_.owner.name[0]) {
        feedback_report_detail(FEEDBACK_SVC_PLUGIN, FEEDBACK_OP_RECEIVE, result, recv_.owner.name);
    } else {
        feedback_report_detail(FEEDBACK_SVC_TRANSFER, FEEDBACK_OP_RECEIVE, result, recv_.descKey);
    }
}

// =========================================================================
// Known badges
// =========================================================================

void MessageTransfer::scheduleKnown(KnownAction action, const uint8_t addr[6], uint8_t addrType,
                                    const char* name)
{
    known_.action = action;
    std::memcpy(known_.addr, addr, 6);
    known_.addrType = addrType;
    std::strncpy(known_.name, name ? name : "", sizeof(known_.name) - 1);
    known_.name[sizeof(known_.name) - 1] = '\0';
}

void MessageTransfer::applyKnown()
{
    KnownUpdate u;
    {
        MutexGuard g(mutex_);
        if (known_.action == KnownAction::None) return;
        u = known_;
        known_.action = KnownAction::None;
    }
    auto* b = ble();
    if (!b) return;
    if (u.action == KnownAction::KeyFailed) {
        LOG_W(TAG, "Stored key of a known badge failed, the next transfer pairs again");
        b->noteKnownBadgeKeyFailed(u.addr, u.addrType);
        return;
    }
    // The sender names the peer by its beacon from the last scan.
    if (u.name[0] == '\0') scanNameOf(b, u.addr, u.addrType, u.name, sizeof(u.name));
    int64_t nowS = 0;
    auto* rtc = cdc::hal::getRtcInstance();
    if (rtc && rtc->isTimeSet()) nowS = static_cast<int64_t>(rtc->getTimestamp());
    b->commitKnownBadge(u.addr, u.addrType, u.name, nowS);
}

// =========================================================================
// Main-loop tick
// =========================================================================

void MessageTransfer::tick(uint32_t /*nowMsArg*/)
{
    // Bring-up and delivery run without the state mutex.
    auto* b = ble();
    if (!bootApplied_) {
        bootApplied_ = true;
        if ((beacon_.isEnabled() || search_.isEnabled()) && b && !b->isEnabled()) {
            b->enable();
        }
    }

    bool transferActive = false;
    {
        MutexGuard g(mutex_);
        // State start times are stamped with nowMs() from other call contexts,
        // also by host-task callbacks. Sampling the same monotonic clock under
        // the mutex keeps now - stateStartMs from underflowing.
        const uint32_t now = nowMs();
        beacon_.reconcile();
        tickRecv(now);
        tickSend(now);
        transferActive = send_.state != SendState::Idle || recv_.state != RecvState::Idle;
    }

    search_.reconcile();
    if (search_.scanRuns()) {
        search_.finishIfDone();
    } else {
        search_.startIfDue(radioBusy(transferActive));
    }
    updateFastAdvertising(transferActive);

    deliverPayload();
    applyKnown();
}

bool MessageTransfer::runSleepSearchWindow()
{
    if (search_.scanRuns()) search_.finishIfDone();
    const bool transfer = transferRuns();
    if (!search_.startIfDue(radioBusy(transfer))) return false;
#if FEATURE_AGENT_DEBUG
    const uint32_t windowStartMs = nowMs();
#endif
    updateFastAdvertising(transfer);
    const bool found = search_.awaitScan();
    updateFastAdvertising(transfer);
    // A peer that connected in the window, such as a known badge waiting to
    // send, keeps the badge awake for its transfer.
    auto* b = ble();
    const bool linked = b && b->isConnected();
#if FEATURE_AGENT_DEBUG
    constexpr uint32_t kTraceMsMax = 0xFFFF;
    const uint32_t windowMs = std::min(nowMs() - windowStartMs, kTraceMsMax);
    CDC_SLEEP_STAGE(BeaconWindow, (found ? 1u : 0u) | (linked ? 2u : 0u) | (windowMs << 16));
#endif
    return found || linked;
}

bool MessageTransfer::transferRuns()
{
    MutexGuard g(mutex_);
    return send_.state != SendState::Idle || recv_.state != RecvState::Idle;
}

bool MessageTransfer::radioBusy(bool transferActive) const
{
    auto* b = ble();
    return transferActive || (b && b->isConnected());
}

void MessageTransfer::updateFastAdvertising(bool transferActive)
{
    auto* b = ble();
    if (!b) return;
    // While a scan or a transfer runs the badge advertises fast, so a peer
    // that scans at the same time finds it within one fast interval. A
    // background search scan does so only while the beacon is on.
    const bool scanRuns = !discoveryDone() && (beacon_.isEnabled() || !search_.scanRuns());
    b->setFastAdvertising(cdc::hal::IBluetoothController::FAST_ADV_TRANSFER,
                          transferActive || scanRuns);
}

}  // namespace cdc::msg
