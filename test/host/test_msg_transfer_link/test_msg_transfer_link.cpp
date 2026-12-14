/**
 * \file
 * \brief Host test of the badge-to-badge transfer (cdc_msg): links, framing
 *        and aborts.
 *
 * Compiles the real MessageTransfer.cpp, MessageHandlerRegistry.cpp and
 * BeaconManager.cpp (each in its own translation unit of this test) against a
 * fake IBluetoothController that models the radio
 * side. The fake follows the NimBLE pairing rule: a pairing bonds, and leaves
 * a peer_sec record in the bond store, only if both sides set the bonding
 * flag; this badge sets it unless a link marked for ephemeral pairing is
 * connected. Callbacks the badge's BLE calls cause are delivered later, as
 * the NimBLE host task does.
 *
 * Contracts:
 * - A transfer, sent or received, completed or aborted, leaves no peer_sec
 *   record, also when the peer asks for a bond.
 * - The sender uses only the central link it opened to the chosen peer, also
 *   when other connections exist, and sizes its frames to that link's MTU.
 * - A handler's accept check declines an offer with Refused before consent.
 * - The receiver validates OFFER, CHUNK and COMPLETE frames bounds-first and
 *   rejects set reserved bits.
 * - A send the user cancels or a sender time limit ends writes ABORT to the
 *   peer once its service is discovered; a peer's decline gets no ABORT. An
 *   ABORT ends the receive session.
 */

#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "esp_rom_crc.h"
#include "esp_timer.h"

#include "../../../components/cdc_msg/src/MessageTransfer.cpp"

extern "C" void feedback_report(feedback_service_t, feedback_op_t, feedback_result_t) {}

#include "cdc_core/EventBus.h"
#include "cdc_msg/MessageProfile.h"

#include <unity.h>

using cdc::hal::BleUuid;
using cdc::hal::IBluetoothController;
using cdc::msg::MessageTransfer;
using cdc::msg::RecvState;
using cdc::msg::SendState;
using cdc::msg::StatusOp;

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

namespace cdc::core {
EventBus& EventBus::instance() {
    static EventBus bus;
    return bus;
}
bool EventBus::publish(EventType, uint32_t) { return true; }
}  // namespace cdc::core

namespace {

constexpr const char* kMime = "text/plain";
constexpr uint16_t kNoLink = 0xFFFF;
/// ATT payload sizes (MTU minus the 3-byte header).
constexpr uint16_t kLargeMtu = 244;
constexpr uint16_t kSmallMtu = 20;
/// Value handles of the peer's message service as the fake discovers it.
constexpr uint16_t kCtrlHandle = 0x10;
constexpr uint16_t kStatusHandle = 0x12;
constexpr uint16_t kDataHandle = 0x14;
/// Main-loop period of tick().
constexpr uint32_t kTickMs = 10;
/// Longer than every rate and prompt window, so each test starts fresh.
constexpr uint32_t kSettleMs = 200000;

struct Addr {
    uint8_t a[6];
    uint8_t type;
    bool operator==(const Addr& o) const { return type == o.type && std::memcmp(a, o.a, 6) == 0; }
};

const Addr kPeer = {{0x11, 0x22, 0x33, 0x44, 0x55, 0x66}, 0};
const Addr kIntruder = {{0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6}, 1};
const Addr kHost = {{0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6}, 0};
/// Peer of the framing tests: neither a session peer nor in a quiet period.
const Addr kFramer = {{0xC1, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6}, 1};

struct Write {
    uint16_t conn;
    uint16_t attr;
    std::vector<uint8_t> bytes;
};

class FakeBle : public IBluetoothController {
public:
    static constexpr uint16_t kLinks = 4;

    struct Link {
        bool active = false;
        bool central = false;
        bool ephemeral = false;
        Addr peer{};
        uint16_t mtu = kSmallMtu;
    };

    Link links[kLinks];
    std::vector<Addr> peerSec;  ///< Bond store: one peer_sec record per bonded peer.
    std::vector<Write> writes;
    std::vector<Write> notifications;  ///< Status notifications this badge sent.
    std::vector<uint16_t> discovered;
    std::vector<uint16_t> pendingDrops;
    uint16_t securityConn = kNoLink;
    bool connectPending = false;
    Addr connectTarget{};
    bool oversizedWrite = false;

    cdc::hal::GattWriteCallback ctrlWrite;
    cdc::hal::GattWriteCallback dataWrite;
    ConnectionCallback onConnect;
    DisconnectionCallback onDisconnect;
    ServiceDiscoveryCallback onDiscovered;
    NotificationCallback onNotify;
    EncChangeCallback onEnc;

    void reset() {
        for (auto& l : links) l = Link{};
        peerSec.clear();
        writes.clear();
        notifications.clear();
        discovered.clear();
        pendingDrops.clear();
        securityConn = kNoLink;
        connectPending = false;
        oversizedWrite = false;
    }

    // --- IService / power
    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState::STARTED; }
    const char* getName() const override { return "fake_ble"; }
    bool enable() override { return true; }
    void disable() override {}
    bool isEnabled() const override { return true; }
    bool getMacAddress(uint8_t* mac) const override { std::memset(mac, 0, 6); return true; }
    void setDeviceName(const char*) override {}
    const char* getDeviceName() const override { return "Badge"; }
    bool isConnected() const override {
        for (const auto& l : links) {
            if (l.active) return true;
        }
        return false;
    }
    void disconnect() override {}
    int8_t getRssi() const override { return 0; }
    bool addAdvertisingUuid(const BleUuid&) override { return true; }

    // --- GATT server
    bool registerGattService(const cdc::hal::GattServiceDef& svc, bool) override {
        for (uint8_t i = 0; i < svc.numCharacteristics; ++i) {
            const auto& c = svc.characteristics[i];
            if (c.uuid == BleUuid::from128(cdc::msg::kMsgControlUuid)) ctrlWrite = c.onWrite;
            if (c.uuid == BleUuid::from128(cdc::msg::kMsgDataUuid)) dataWrite = c.onWrite;
            if (c.valueHandle) *c.valueHandle = kStatusHandle;
        }
        return true;
    }
    bool sendNotification(uint16_t c, uint16_t attr, const uint8_t* d, uint16_t len) override {
        notifications.push_back({c, attr, std::vector<uint8_t>(d, d + len)});
        return true;
    }
    uint16_t getMtu(uint16_t c) const override { return live(c) ? links[c].mtu : kSmallMtu; }

    // --- central role
    bool connect(const uint8_t* addr, uint8_t type) override {
        connectPending = true;
        std::memcpy(connectTarget.a, addr, 6);
        connectTarget.type = type;
        return true;
    }
    void cancelConnect() override { connectPending = false; }
    bool discoverServiceByUuid(uint16_t c, const BleUuid&) override {
        discovered.push_back(c);
        return true;
    }
    bool enableNotifications(uint16_t, uint16_t) override { return true; }
    bool writeCharacteristic(uint16_t c, uint16_t attr, const uint8_t* d, uint16_t len,
                             bool) override {
        if (len > getMtu(c)) oversizedWrite = true;
        writes.push_back({c, attr, std::vector<uint8_t>(d, d + len)});
        return true;
    }
    void disconnectHandle(uint16_t c) override { pendingDrops.push_back(c); }

    // --- security
    bool initiateSecurity(uint16_t c) override {
        securityConn = c;
        return true;
    }
    bool setEphemeralPairing(uint16_t c) override {
        if (!live(c)) return false;
        links[c].ephemeral = true;
        return true;
    }
    bool isCentralLinkTo(uint16_t c, const uint8_t addr[6], uint8_t type) const override {
        if (!live(c) || !links[c].central) return false;
        Addr a{};
        std::memcpy(a.a, addr, 6);
        a.type = type;
        return links[c].peer == a;
    }
    bool getPeerIdAddr(uint16_t c, uint8_t addr[6], uint8_t* type) const override {
        if (!live(c)) return false;
        std::memcpy(addr, links[c].peer.a, 6);
        *type = links[c].peer.type;
        return true;
    }

    // --- listeners
    ListenerToken addConnectionCallback(ConnectionCallback cb) override { onConnect = cb; return 1; }
    ListenerToken addDisconnectionCallback(DisconnectionCallback cb) override { onDisconnect = cb; return 1; }
    ListenerToken addServiceDiscoveryCallback(ServiceDiscoveryCallback cb) override { onDiscovered = cb; return 1; }
    ListenerToken addNotificationCallback(NotificationCallback cb) override { onNotify = cb; return 1; }
    ListenerToken addEncryptionChangeCallback(EncChangeCallback cb) override { onEnc = cb; return 1; }

    // --- radio side
    bool live(uint16_t c) const { return c < kLinks && links[c].active; }

    uint16_t open(const Addr& peer, bool central, uint16_t mtu) {
        for (uint16_t c = 0; c < kLinks; ++c) {
            if (links[c].active) continue;
            links[c] = Link{true, central, false, peer, mtu};
            onConnect(c);
            return c;
        }
        TEST_FAIL_MESSAGE("no free link");
        return kNoLink;
    }
    /// A peer connects to this badge (this badge is peripheral).
    uint16_t inbound(const Addr& peer, uint16_t mtu) { return open(peer, false, mtu); }
    /// The pending connect() completes.
    uint16_t completeConnect(uint16_t mtu) {
        TEST_ASSERT_TRUE(connectPending);
        connectPending = false;
        return open(connectTarget, true, mtu);
    }
    void drop(uint16_t c) {
        if (!live(c)) return;
        links[c].active = false;
        onDisconnect(c, 0x13);
    }
    void deliverDrops() {
        std::vector<uint16_t> drops;
        drops.swap(pendingDrops);
        for (uint16_t c : drops) drop(c);
    }
    /// Pairing completes on a link; \p peerBonds is the peer's bonding flag.
    void pair(uint16_t c, bool peerBonds) {
        bool weBond = true;
        for (const auto& l : links) {
            if (l.active && l.ephemeral) weBond = false;
        }
        if (weBond && peerBonds) peerSec.push_back(links[c].peer);
        onEnc(c, 0);
    }
    void notify(uint16_t c, StatusOp op) {
        const uint8_t b = static_cast<uint8_t>(op);
        onNotify(c, kStatusHandle, &b, 1);
    }
    void discover(uint16_t c) {
        DiscoveredService svc{};
        svc.uuid = BleUuid::from128(cdc::msg::kMsgServiceUuid);
        svc.characteristics[0] = {BleUuid::from128(cdc::msg::kMsgControlUuid), kCtrlHandle, 0};
        svc.characteristics[1] = {BleUuid::from128(cdc::msg::kMsgStatusUuid), kStatusHandle, 0};
        svc.characteristics[2] = {BleUuid::from128(cdc::msg::kMsgDataUuid), kDataHandle, 0};
        svc.numCharacteristics = 3;
        onDiscovered(c, &svc, true);
    }
    int control(uint16_t c, const std::vector<uint8_t>& f) {
        return ctrlWrite(c, 0, f.data(), static_cast<uint16_t>(f.size()));
    }
    int data(uint16_t c, const std::vector<uint8_t>& f) {
        return dataWrite(c, 0, f.data(), static_cast<uint16_t>(f.size()));
    }
};

FakeBle g_ble;
std::vector<uint8_t> g_payload;
unsigned g_delivered = 0;

MessageTransfer& mt() { return MessageTransfer::instance(); }

void tickFor(uint32_t ms) {
    for (uint32_t t = 0; t < ms; t += kTickMs) {
        g_nowUs += static_cast<int64_t>(kTickMs) * 1000;
        mt().tick(0);
        g_ble.deliverDrops();
    }
}

std::vector<uint8_t> offerFrame(uint32_t total, const char* mime = kMime) {
    const char* name = "Bob";
    std::vector<uint8_t> f = {static_cast<uint8_t>(cdc::msg::ControlOp::Offer),
                              cdc::msg::kProtocolVersion,
                              static_cast<uint8_t>(total), static_cast<uint8_t>(total >> 8),
                              static_cast<uint8_t>(total >> 16), static_cast<uint8_t>(total >> 24),
                              static_cast<uint8_t>(std::strlen(mime)),
                              static_cast<uint8_t>(std::strlen(name))};
    f.insert(f.end(), mime, mime + std::strlen(mime));
    f.insert(f.end(), name, name + std::strlen(name));
    return f;
}

std::vector<uint8_t> chunkFrame(const uint8_t* p, size_t n) {
    std::vector<uint8_t> f = {static_cast<uint8_t>(cdc::msg::DataOp::Chunk), 0};
    f.insert(f.end(), p, p + n);
    return f;
}

std::vector<uint8_t> completeFrame(const std::vector<uint8_t>& payload) {
    const uint32_t crc = esp_rom_crc32_le(0, payload.data(), static_cast<uint32_t>(payload.size()));
    return {static_cast<uint8_t>(cdc::msg::DataOp::Complete), 0,
            static_cast<uint8_t>(crc), static_cast<uint8_t>(crc >> 8),
            static_cast<uint8_t>(crc >> 16), static_cast<uint8_t>(crc >> 24)};
}

/// \p peer offers g_payload on a new inbound link, the owner accepts and the
/// peer pairs asking for a bond. \return the link.
uint16_t acceptedInbound(const Addr& peer = kPeer) {
    const uint16_t c = g_ble.inbound(peer, kLargeMtu);
    g_ble.control(c, offerFrame(static_cast<uint32_t>(g_payload.size())));
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::AwaitingConsent), static_cast<int>(mt().recvState()));
    TEST_ASSERT_TRUE(mt().respondConsent(true));
    g_ble.pair(c, true);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Receiving), static_cast<int>(mt().recvState()));
    return c;
}

/// Bytes of all Data-characteristic CHUNK frames written on \p conn.
size_t chunkBytesOn(uint16_t conn) {
    size_t n = 0;
    for (const auto& w : g_ble.writes) {
        if (w.conn == conn && w.attr == kDataHandle &&
            w.bytes[0] == static_cast<uint8_t>(cdc::msg::DataOp::Chunk)) {
            n += w.bytes.size() - cdc::msg::kChunkHeaderLen;
        }
    }
    return n;
}

/// Runs a send of g_payload over \p conn once its link is up, up to the
/// written OFFER: discovery and offer.
void startOffer(uint16_t conn) {
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(1, static_cast<int>(g_ble.discovered.size()));
    TEST_ASSERT_EQUAL(conn, g_ble.discovered[0]);
    g_ble.discover(conn);
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Offering), static_cast<int>(mt().sendState()));
}

/// Runs a send of g_payload over \p conn once its link is up: discovery,
/// offer, accept, pairing (the peer asks for a bond), stream and Done.
void completeSend(uint16_t conn) {
    startOffer(conn);
    g_ble.notify(conn, StatusOp::Accept);
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(conn, g_ble.securityConn);
    g_ble.pair(conn, true);
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(g_payload.size(), chunkBytesOn(conn));
    g_ble.notify(conn, StatusOp::Done);
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Idle), static_cast<int>(mt().sendState()));
}

}  // namespace

namespace cdc::hal {
IBluetoothController* getBluetoothControllerInstance() { return &g_ble; }
namespace BleAdvParser {
bool findServiceUuid128(const uint8_t*, uint8_t, const uint8_t[16]) { return true; }
}  // namespace BleAdvParser
}  // namespace cdc::hal

void setUp(void) {
    static bool started = false;
    if (!started) {
        started = true;
        TEST_ASSERT_TRUE(mt().init());
        TEST_ASSERT_TRUE(mt().start());
        TEST_ASSERT_TRUE(mt().registerHandler(kMime, "text", [](const uint8_t*, uint32_t, const char*,
                                                                const char*) {
            ++g_delivered;
            return true;
        }));
    }
    g_ble.reset();
    g_delivered = 0;
    g_payload.assign(600, 0);
    for (size_t i = 0; i < g_payload.size(); ++i) g_payload[i] = static_cast<uint8_t>(i * 7);
    tickFor(kSettleMs);
}

void tearDown(void) {}

void test_host_pairing_outside_transfer_bonds(void) {
    const uint16_t c = g_ble.inbound(kHost, kLargeMtu);
    g_ble.pair(c, true);
    TEST_ASSERT_EQUAL(1, static_cast<int>(g_ble.peerSec.size()));
}

void test_receive_leaves_no_peer_sec(void) {
    const uint16_t c = acceptedInbound();
    TEST_ASSERT_EQUAL(0, static_cast<int>(g_ble.peerSec.size()));

    g_ble.data(c, chunkFrame(g_payload.data(), kLargeMtu - cdc::msg::kChunkHeaderLen));
    g_ble.data(c, chunkFrame(g_payload.data() + kLargeMtu - cdc::msg::kChunkHeaderLen,
                             g_payload.size() - (kLargeMtu - cdc::msg::kChunkHeaderLen)));
    TEST_ASSERT_EQUAL(0, g_ble.data(c, completeFrame(g_payload)));
    tickFor(1000);

    TEST_ASSERT_EQUAL(1u, g_delivered);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Idle), static_cast<int>(mt().recvState()));
    TEST_ASSERT_FALSE(g_ble.live(c));
    TEST_ASSERT_EQUAL(0, static_cast<int>(g_ble.peerSec.size()));
}

void test_aborted_receive_leaves_no_peer_sec(void) {
    const uint16_t c = acceptedInbound();
    g_ble.data(c, chunkFrame(g_payload.data(), 100));
    g_ble.drop(c);
    tickFor(kTickMs);

    TEST_ASSERT_EQUAL(0u, g_delivered);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Idle), static_cast<int>(mt().recvState()));
    TEST_ASSERT_EQUAL(0, static_cast<int>(g_ble.peerSec.size()));
}

void test_send_leaves_no_peer_sec(void) {
    TEST_ASSERT_TRUE(mt().sendTo(kPeer.a, kPeer.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size()), true));
    const uint16_t c = g_ble.completeConnect(kLargeMtu);
    completeSend(c);
    g_ble.deliverDrops();
    TEST_ASSERT_FALSE(g_ble.live(c));
    TEST_ASSERT_EQUAL(0, static_cast<int>(g_ble.peerSec.size()));
}

void test_sender_uses_only_its_own_link(void) {
    TEST_ASSERT_TRUE(mt().sendTo(kPeer.a, kPeer.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size())));
    // While the connect is pending: a peer connects in, and another central
    // link (not this send's) comes up. Both have the larger MTU.
    const uint16_t inboundLink = g_ble.inbound(kIntruder, kLargeMtu);
    const uint16_t otherCentral = g_ble.open(kIntruder, true, kLargeMtu);
    tickFor(100);
    TEST_ASSERT_EQUAL(0, static_cast<int>(g_ble.discovered.size()));
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Connecting), static_cast<int>(mt().sendState()));

    const uint16_t own = g_ble.completeConnect(kSmallMtu);
    completeSend(own);

    TEST_ASSERT_FALSE(g_ble.oversizedWrite);
    for (const auto& w : g_ble.writes) TEST_ASSERT_EQUAL(own, w.conn);
    TEST_ASSERT_TRUE(g_ble.live(inboundLink));
    TEST_ASSERT_TRUE(g_ble.live(otherCentral));
}

/// MIME type whose handler takes offers of at most kGuardedMax bytes while g_room is set.
constexpr const char* kGuardedMime = "text/x-guarded";
constexpr uint32_t kGuardedMax = 100;
bool g_room = false;

/// \return true if this badge notified \p op with \p reason on \p conn.
bool notifiedWith(uint16_t conn, StatusOp op, cdc::msg::Reason reason) {
    for (const auto& n : g_ble.notifications) {
        if (n.conn == conn && n.bytes.size() == 2 && n.bytes[0] == static_cast<uint8_t>(op) &&
            n.bytes[1] == static_cast<uint8_t>(reason)) {
            return true;
        }
    }
    return false;
}

/// \return true if this badge declined an offer on \p conn with \p reason.
bool declinedWith(uint16_t conn, cdc::msg::Reason reason) {
    return notifiedWith(conn, StatusOp::Decline, reason);
}

void test_accept_check_refuses_offer_before_consent(void) {
    TEST_ASSERT_TRUE(mt().registerHandler(
        kGuardedMime, "guarded",
        [](const uint8_t*, uint32_t, const char*, const char*) { return true; },
        [](uint32_t totalLen) { return g_room && totalLen <= kGuardedMax; }));
    // kIntruder is no session peer, so an accepted offer waits for consent.
    const uint16_t c = g_ble.inbound(kIntruder, kLargeMtu);

    g_room = false;
    g_ble.control(c, offerFrame(kGuardedMax, kGuardedMime));
    tickFor(kTickMs);
    TEST_ASSERT_TRUE(declinedWith(c, cdc::msg::Reason::Refused));
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Idle), static_cast<int>(mt().recvState()));

    g_ble.notifications.clear();
    g_room = true;
    g_ble.control(c, offerFrame(kGuardedMax + 1, kGuardedMime));
    tickFor(kTickMs);
    TEST_ASSERT_TRUE(declinedWith(c, cdc::msg::Reason::Refused));
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Idle), static_cast<int>(mt().recvState()));

    g_ble.notifications.clear();
    g_ble.control(c, offerFrame(kGuardedMax, kGuardedMime));
    tickFor(kTickMs);
    TEST_ASSERT_TRUE(g_ble.notifications.empty());
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::AwaitingConsent), static_cast<int>(mt().recvState()));
    TEST_ASSERT_FALSE(mt().respondConsent(false));
    mt().unregisterHandler(kGuardedMime);
}

/// OFFER of MIME type \p mime with the raw nameLen byte \p nameByte, whose
/// low 5 bits give the number of name bytes.
std::vector<uint8_t> rawOffer(uint8_t ver, uint32_t total, const std::string& mime, uint8_t nameByte) {
    std::vector<uint8_t> f = {static_cast<uint8_t>(cdc::msg::ControlOp::Offer), ver,
                              static_cast<uint8_t>(total), static_cast<uint8_t>(total >> 8),
                              static_cast<uint8_t>(total >> 16), static_cast<uint8_t>(total >> 24),
                              static_cast<uint8_t>(mime.size()), nameByte};
    f.insert(f.end(), mime.begin(), mime.end());
    f.insert(f.end(), nameByte & cdc::msg::kOfferNameLenMask, 'b');
    return f;
}

/// \return true if \p conn got exactly one notification, a Decline with \p reason.
bool onlyDecline(uint16_t conn, const std::vector<uint8_t>& frame, cdc::msg::Reason reason) {
    g_ble.notifications.clear();
    g_ble.control(conn, frame);
    tickFor(kTickMs);
    return g_ble.notifications.size() == 1 && declinedWith(conn, reason) &&
           mt().recvState() == RecvState::Idle;
}

void test_offer_framing(void) {
    using cdc::msg::kMaxMimeLen;
    using cdc::msg::kMaxPayloadBytes;
    using cdc::msg::kOfferHeaderLen;
    using cdc::msg::kProtocolVersion;
    using cdc::msg::Reason;
    const uint16_t c = g_ble.inbound(kFramer, kLargeMtu);
    const uint8_t badVer = kProtocolVersion + 1;
    const uint8_t name = 3;
    const uint8_t reservedBit5 = 0x20;
    const uint8_t reservedBit6 = 0x40;

    const auto ok = rawOffer(kProtocolVersion, 1, kMime, name);
    for (size_t l = 1; l < kOfferHeaderLen; ++l) {
        TEST_ASSERT_TRUE(onlyDecline(c, std::vector<uint8_t>(ok.begin(), ok.begin() + l), Reason::BadFrame));
    }
    TEST_ASSERT_TRUE(onlyDecline(c, rawOffer(badVer, 1, kMime, name), Reason::BadFrame));
    TEST_ASSERT_TRUE(onlyDecline(c, rawOffer(kProtocolVersion, 1, "", name), Reason::BadFrame));
    TEST_ASSERT_TRUE(onlyDecline(c, rawOffer(kProtocolVersion, 1, std::string(kMaxMimeLen + 1, 'a'), name),
                                 Reason::BadFrame));
    TEST_ASSERT_TRUE(onlyDecline(c, rawOffer(kProtocolVersion, 1, kMime, reservedBit5 | name), Reason::BadFrame));
    TEST_ASSERT_TRUE(onlyDecline(c, rawOffer(kProtocolVersion, 1, kMime, reservedBit6 | name), Reason::BadFrame));
    TEST_ASSERT_TRUE(onlyDecline(c, std::vector<uint8_t>(ok.begin(), ok.end() - 1), Reason::BadFrame));
    TEST_ASSERT_TRUE(onlyDecline(c, rawOffer(kProtocolVersion, 0, kMime, name), Reason::TooLarge));
    TEST_ASSERT_TRUE(onlyDecline(c, rawOffer(kProtocolVersion, kMaxPayloadBytes + 1, kMime, name),
                                 Reason::TooLarge));
    TEST_ASSERT_TRUE(onlyDecline(c, rawOffer(kProtocolVersion, 1, "text/x-none", name), Reason::NoHandler));

    // The persist flag (bit 7) is valid; the receiver ignores it. An ABORT
    // from the offering peer ends the session.
    g_ble.notifications.clear();
    g_ble.control(c, rawOffer(kProtocolVersion, kMaxPayloadBytes, kMime,
                              cdc::msg::kOfferFlagPersist | cdc::msg::kMaxNameLen));
    tickFor(kTickMs);
    TEST_ASSERT_TRUE(g_ble.notifications.empty());
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::AwaitingConsent), static_cast<int>(mt().recvState()));
    g_ble.control(c, {static_cast<uint8_t>(cdc::msg::ControlOp::Abort)});
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Idle), static_cast<int>(mt().recvState()));
    TEST_ASSERT_FALSE(g_ble.live(c));
}

void test_data_reserved_byte_rejected(void) {
    auto chunk = chunkFrame(g_payload.data(), 100);
    chunk[1] = 1;
    const uint16_t c = acceptedInbound(kFramer);
    g_ble.data(c, chunk);
    tickFor(kTickMs);
    TEST_ASSERT_TRUE(notifiedWith(c, StatusOp::Error, cdc::msg::Reason::BadFrame));
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Idle), static_cast<int>(mt().recvState()));
    tickFor(kSettleMs);

    auto complete = completeFrame(g_payload);
    complete[1] = 1;
    const uint16_t c2 = acceptedInbound(kFramer);
    g_ble.data(c2, chunkFrame(g_payload.data(), kLargeMtu - cdc::msg::kChunkHeaderLen));
    g_ble.data(c2, chunkFrame(g_payload.data() + kLargeMtu - cdc::msg::kChunkHeaderLen,
                              g_payload.size() - (kLargeMtu - cdc::msg::kChunkHeaderLen)));
    g_ble.data(c2, complete);
    tickFor(1000);
    TEST_ASSERT_TRUE(notifiedWith(c2, StatusOp::Error, cdc::msg::Reason::BadFrame));
    TEST_ASSERT_EQUAL(0u, g_delivered);
}

/// \return how many ABORT frames this badge wrote to the peer's Control characteristic on \p conn.
int abortsOn(uint16_t conn) {
    int n = 0;
    for (const auto& w : g_ble.writes) {
        if (w.conn == conn && w.attr == kCtrlHandle && w.bytes.size() == 1 &&
            w.bytes[0] == static_cast<uint8_t>(cdc::msg::ControlOp::Abort)) {
            ++n;
        }
    }
    return n;
}

/// Starts a send of g_payload to kPeer and runs it up to the written OFFER. \return the link.
uint16_t offeringSend() {
    TEST_ASSERT_TRUE(mt().sendTo(kPeer.a, kPeer.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size())));
    const uint16_t c = g_ble.completeConnect(kLargeMtu);
    startOffer(c);
    return c;
}

void test_cancel_sends_abort(void) {
    const uint16_t c = offeringSend();
    mt().cancelSend();
    TEST_ASSERT_EQUAL(1, abortsOn(c));
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Idle), static_cast<int>(mt().sendState()));
    g_ble.deliverDrops();
    TEST_ASSERT_FALSE(g_ble.live(c));
}

void test_timeout_sends_abort(void) {
    const uint16_t c = offeringSend();
    tickFor(cdc::msg::kQueueWaitTimeoutMs + kTickMs);
    TEST_ASSERT_EQUAL(1, abortsOn(c));
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Idle), static_cast<int>(mt().sendState()));
    TEST_ASSERT_FALSE(g_ble.live(c));
}

void test_cancel_before_discovery_sends_no_abort(void) {
    TEST_ASSERT_TRUE(mt().sendTo(kPeer.a, kPeer.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size())));
    const uint16_t c = g_ble.completeConnect(kLargeMtu);
    mt().cancelSend();
    TEST_ASSERT_EQUAL(0, abortsOn(c));
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Idle), static_cast<int>(mt().sendState()));
}

void test_peer_decline_sends_no_abort(void) {
    const uint16_t c = offeringSend();
    g_ble.notify(c, StatusOp::Decline);
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(0, abortsOn(c));
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Idle), static_cast<int>(mt().sendState()));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_host_pairing_outside_transfer_bonds);
    RUN_TEST(test_receive_leaves_no_peer_sec);
    RUN_TEST(test_aborted_receive_leaves_no_peer_sec);
    RUN_TEST(test_send_leaves_no_peer_sec);
    RUN_TEST(test_sender_uses_only_its_own_link);
    RUN_TEST(test_accept_check_refuses_offer_before_consent);
    RUN_TEST(test_offer_framing);
    RUN_TEST(test_data_reserved_byte_rejected);
    RUN_TEST(test_cancel_sends_abort);
    RUN_TEST(test_timeout_sends_abort);
    RUN_TEST(test_cancel_before_discovery_sends_no_abort);
    RUN_TEST(test_peer_decline_sends_no_abort);
    return UNITY_END();
}
