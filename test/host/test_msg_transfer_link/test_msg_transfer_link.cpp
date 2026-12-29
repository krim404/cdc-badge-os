/**
 * \file
 * \brief Host test of the badge-to-badge transfer (cdc_msg): links, framing
 *        and aborts.
 *
 * Compiles the real MessageTransfer.cpp, MessageHandlerRegistry.cpp and
 * BeaconManager.cpp (each in its own translation unit of this test) against a
 * fake IBluetoothController that models the radio
 * side. The fake follows the controller's bond routing: a pairing on a link
 * marked for a badge pairing leaves a pending known badge that ends with the
 * link unless commitKnownBadge() keeps it; any other pairing leaves a
 * peer_sec record in the host bond store. Callbacks the badge's BLE calls
 * cause are delivered later, as the NimBLE host task does.
 *
 * Contracts:
 * - A transfer, sent or received, completed or aborted, leaves no peer_sec
 *   record in the host bond store, also when the peer asks for a bond.
 * - A completed transfer keeps its peer as a known badge; an aborted one does
 *   not.
 * - A transfer with a known badge encrypts with the stored key: the sender
 *   secures the link before the offer and starts no pairing after Accept, the
 *   receiver shows the stored name and receives without a pairing. A stored
 *   key that fails is reported to the controller, and the badge stays known.
 * - Only a link encrypted with a known badge's key proves the peer: without it
 *   a session peer's address gets the consent prompt. Known links have their
 *   own quiet period and prompt budget, which strangers cannot use up; the
 *   strangers' budget grows scarcer while the user accepts nothing.
 * - The send picker names a nearby known badge by its stored name.
 * - A payload goes only to the handler the consent named.
 * - A send to a known badge waits kKnownConnectTimeoutMs for it to advertise
 *   (a sleeping badge's search window), any other send kConnectTimeoutMs.
 * - The badge with the lower address keeps advertising while it connects; a
 *   send whose target offers to this badge before the link is up ends with
 *   PeerSending and the target's offer is prompted.
 * - A failed send names the state it ended in; one refused because Bluetooth is
 *   off is reported as Idle.
 * - The badge advertises while its own scan looks for a target, and a crowd of
 *   badges leaves the nearest ones in the peer list.
 * - A pending interactive send waits for its pick while the open picker
 *   keeps it alive, else it ends after kQueueWaitTimeoutMs.
 * - The sender uses only the central link it opened to the chosen peer, also
 *   when other connections exist, and sizes its frames to that link's MTU.
 * - A handler's accept check declines an offer with Refused before consent.
 * - The receiver validates OFFER, CHUNK and COMPLETE frames bounds-first and
 *   rejects set reserved bits.
 * - A send the user cancels or a sender time limit ends writes ABORT to the
 *   peer once its service is discovered; a peer's decline gets no ABORT. An
 *   ABORT ends the receive session.
 * - The sender reports its own cancel as Cancelled and the peer's decline as
 *   UserDeclined, also when the link drops right after it; a peer in its quiet
 *   period gets a Decline with UserDeclined.
 * - An offer for a plugin whose permissions were never confirmed is declined
 *   with Unconfirmed before consent and raises the receiver's hint at most
 *   once per kUnconfirmedHintIntervalMs.
 * - A consent counts only for the offer it was given for; a link is marked for
 *   a badge pairing once its offer is accepted.
 * - The consent and the result name the plugin that handles the offer; its
 *   deliver callback reads the sender.
 */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "esp_rom_crc.h"
#include "esp_timer.h"

#include "../../../components/cdc_msg/src/MessageTransfer.cpp"

extern "C" void feedback_report(feedback_service_t, feedback_op_t, feedback_result_t) {}
extern "C" void feedback_report_detail(feedback_service_t, feedback_op_t, feedback_result_t,
                                       const char*) {}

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
static bool g_eventQueueFull = false;
bool EventBus::publish(EventType, uint32_t) { return !g_eventQueueFull; }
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
/// Longer than every rate window and quiet period a test starts.
constexpr uint32_t kSettleMs = 200000;
/// The longest prompt window; skipped before each test, so it starts fresh.
constexpr uint32_t kLongestPromptWindowMs = cdc::msg::kPromptWindowMs << cdc::msg::kPromptMaxDoublings;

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
/// Peers of the known-badge tests: no session peers.
const Addr kKnownPeer = {{0xD1, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6}, 0};
const Addr kNewPeer = {{0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6}, 0};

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
        bool badge = false;     ///< Marked for a badge pairing.
        bool knownEnc = false;  ///< Encrypted with the stored key of a known badge.
        Addr peer{};
        uint16_t mtu = kSmallMtu;
    };

    struct Known {
        Addr peer;
        std::string name;
        unsigned commits;
        bool recent = false;  ///< Seen within KNOWN_BADGE_RECENT_S.
    };

    Link links[kLinks];
    std::vector<Addr> peerSec;  ///< Host bond store: one peer_sec record per bonded peer.
    std::vector<Addr> pendingBadges;  ///< Badge pairing bonds waiting for their commit.
    std::vector<Known> knownBadges;
    std::vector<Addr> keyFailed;      ///< Known badges noteKnownBadgeKeyFailed() was called for.
    std::vector<cdc::hal::BleScanResult> scan;  ///< Results of the last scan.
    unsigned securityCalls = 0;
    uint32_t connectTimeoutMs = 0;
    bool connectKeepsAdvertising = false;
    bool scanKeepsAdvertising = false;
    uint8_t ownMac[6] = {};  ///< This badge's address, least significant byte first.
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
        pendingBadges.clear();
        knownBadges.clear();
        keyFailed.clear();
        scan.clear();
        securityCalls = 0;
        writes.clear();
        notifications.clear();
        discovered.clear();
        pendingDrops.clear();
        securityConn = kNoLink;
        connectPending = false;
        connectKeepsAdvertising = false;
        std::memset(ownMac, 0, sizeof(ownMac));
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
    bool enabled = true;
    bool isEnabled() const override { return enabled; }
    bool getMacAddress(uint8_t* mac) const override { std::memcpy(mac, ownMac, 6); return true; }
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
    bool connect(const uint8_t* addr, uint8_t type, uint32_t timeoutMs,
                 bool keepAdvertising) override {
        connectTimeoutMs = timeoutMs;
        connectKeepsAdvertising = keepAdvertising;
        connectPending = true;
        std::memcpy(connectTarget.a, addr, 6);
        connectTarget.type = type;
        return true;
    }
    void cancelConnect() override { connectPending = false; }
    bool startScan(uint32_t, bool keepAdvertising) override {
        scanKeepsAdvertising = keepAdvertising;
        return true;
    }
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
    bool initiateSecurity(uint16_t c, bool) override {
        securityConn = c;
        ++securityCalls;
        return true;
    }
    bool setBadgePairing(uint16_t c) override {
        if (!live(c)) return false;
        links[c].badge = true;
        return true;
    }

    // --- known badges
    Known* known(const Addr& a) {
        for (auto& k : knownBadges) {
            if (k.peer == a) return &k;
        }
        return nullptr;
    }
    static Addr addrOf(const uint8_t addr[6], uint8_t type) {
        Addr a{};
        std::memcpy(a.a, addr, 6);
        a.type = type;
        return a;
    }
    static void copyName(const std::string& n, char* out, size_t size) {
        if (!out || size == 0) return;
        std::strncpy(out, n.c_str(), size - 1);
        out[size - 1] = '\0';
    }
    bool isKnownBadgeLink(uint16_t c, char* name, size_t size) const override {
        if (!live(c) || !links[c].knownEnc) return false;
        return const_cast<FakeBle*>(this)->isKnownBadge(links[c].peer.a, links[c].peer.type, name, size);
    }
    bool isKnownBadge(const uint8_t addr[6], uint8_t type, char* name, size_t size) const override {
        const Known* k = const_cast<FakeBle*>(this)->known(addrOf(addr, type));
        if (!k) return false;
        copyName(k->name, name, size);
        return true;
    }
    bool commitKnownBadge(const uint8_t addr[6], uint8_t type, const char* name, int64_t) override {
        const Addr a = addrOf(addr, type);
        if (Known* k = known(a)) {
            ++k->commits;
            return true;
        }
        for (auto it = pendingBadges.begin(); it != pendingBadges.end(); ++it) {
            if (*it == a) {
                pendingBadges.erase(it);
                knownBadges.push_back({a, name ? name : "", 1});
                return true;
            }
        }
        return false;
    }
    uint8_t getKnownBadges(cdc::hal::KnownBadgeInfo* out, uint8_t max) const override {
        uint8_t n = 0;
        for (const auto& k : knownBadges) {
            if (n >= max) break;
            cdc::hal::KnownBadgeInfo& i = out[n++];
            std::memset(&i, 0, sizeof(i));
            std::memcpy(i.addr, k.peer.a, 6);
            i.addrType = k.peer.type;
            copyName(k.name, i.name, sizeof(i.name));
            i.seenRecently = k.recent;
        }
        return n;
    }
    uint8_t getScanResults(cdc::hal::BleScanResult* out, uint8_t max) override {
        uint8_t n = 0;
        for (const auto& r : scan) {
            if (n >= max) break;
            out[n++] = r;
        }
        return n;
    }
    void noteKnownBadgeKeyFailed(const uint8_t addr[6], uint8_t type) override {
        keyFailed.push_back(addrOf(addr, type));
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
            links[c] = Link{true, central, false, false, peer, mtu};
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
        if (links[c].badge) {
            for (auto it = pendingBadges.begin(); it != pendingBadges.end(); ++it) {
                if (*it == links[c].peer) {
                    pendingBadges.erase(it);
                    break;
                }
            }
        }
        onDisconnect(c, 0x13);
    }
    void deliverDrops() {
        std::vector<uint16_t> drops;
        drops.swap(pendingDrops);
        for (uint16_t c : drops) drop(c);
    }
    /// Pairing completes on a link; \p peerBonds is the peer's bonding flag.
    void pair(uint16_t c, bool peerBonds) {
        if (peerBonds) {
            if (links[c].badge) {
                pendingBadges.push_back(links[c].peer);
            } else {
                peerSec.push_back(links[c].peer);
            }
        }
        onEnc(c, 0);
    }
    /// The link is encrypted with the stored key of a known badge.
    void restore(uint16_t c) {
        links[c].knownEnc = true;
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
    TEST_ASSERT_TRUE(mt().respondConsent(mt().pendingConsentId(), true));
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
IRtc* getRtcInstance() { return nullptr; }
namespace BleAdvParser {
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
    cdc::core::g_eventQueueFull = false;
    g_delivered = 0;
    g_payload.assign(600, 0);
    for (size_t i = 0; i < g_payload.size(); ++i) g_payload[i] = static_cast<uint8_t>(i * 7);
    g_nowUs += static_cast<int64_t>(kLongestPromptWindowMs) * 1000;
    tickFor(kSettleMs);
}

void tearDown(void) {}

void test_host_pairing_outside_transfer_bonds(void) {
    const uint16_t c = g_ble.inbound(kHost, kLargeMtu);
    g_ble.pair(c, true);
    TEST_ASSERT_EQUAL(1, static_cast<int>(g_ble.peerSec.size()));
}

void test_receive_keeps_known_badge_not_host_bond(void) {
    const uint16_t c = acceptedInbound();
    TEST_ASSERT_EQUAL(0, static_cast<int>(g_ble.peerSec.size()));
    TEST_ASSERT_EQUAL(1, static_cast<int>(g_ble.pendingBadges.size()));

    g_ble.data(c, chunkFrame(g_payload.data(), kLargeMtu - cdc::msg::kChunkHeaderLen));
    g_ble.data(c, chunkFrame(g_payload.data() + kLargeMtu - cdc::msg::kChunkHeaderLen,
                             g_payload.size() - (kLargeMtu - cdc::msg::kChunkHeaderLen)));
    TEST_ASSERT_EQUAL(0, g_ble.data(c, completeFrame(g_payload)));
    tickFor(1000);

    TEST_ASSERT_EQUAL(1u, g_delivered);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Idle), static_cast<int>(mt().recvState()));
    TEST_ASSERT_FALSE(g_ble.live(c));
    TEST_ASSERT_EQUAL(0, static_cast<int>(g_ble.peerSec.size()));
    TEST_ASSERT_EQUAL(1, static_cast<int>(g_ble.knownBadges.size()));
    TEST_ASSERT_TRUE(g_ble.knownBadges[0].peer == kPeer);
    TEST_ASSERT_EQUAL_STRING("Bob", g_ble.knownBadges[0].name.c_str());
}

void test_aborted_receive_keeps_no_badge(void) {
    const uint16_t c = acceptedInbound();
    g_ble.data(c, chunkFrame(g_payload.data(), 100));
    g_ble.drop(c);
    tickFor(kTickMs);

    TEST_ASSERT_EQUAL(0u, g_delivered);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Idle), static_cast<int>(mt().recvState()));
    TEST_ASSERT_EQUAL(0, static_cast<int>(g_ble.peerSec.size()));
    TEST_ASSERT_EQUAL(0, static_cast<int>(g_ble.pendingBadges.size()));
    TEST_ASSERT_EQUAL(0, static_cast<int>(g_ble.knownBadges.size()));
}

void test_send_keeps_known_badge_not_host_bond(void) {
    TEST_ASSERT_TRUE(mt().sendTo(kPeer.a, kPeer.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size()), true));
    const uint16_t c = g_ble.completeConnect(kLargeMtu);
    completeSend(c);
    g_ble.deliverDrops();
    TEST_ASSERT_FALSE(g_ble.live(c));
    TEST_ASSERT_EQUAL(0, static_cast<int>(g_ble.peerSec.size()));
    TEST_ASSERT_EQUAL(1, static_cast<int>(g_ble.knownBadges.size()));
    TEST_ASSERT_TRUE(g_ble.knownBadges[0].peer == kPeer);
}

void test_known_receive_shows_stored_name_without_pairing(void) {
    g_ble.knownBadges.push_back({kKnownPeer, "Alice", 1});
    const uint16_t c = g_ble.inbound(kKnownPeer, kLargeMtu);
    g_ble.restore(c);
    g_ble.control(c, offerFrame(static_cast<uint32_t>(g_payload.size())));
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::AwaitingConsent), static_cast<int>(mt().recvState()));
    char name[cdc::msg::kNameBufSize] = {};
    char known[cdc::msg::kNameBufSize] = {};
    char mime[cdc::msg::kMimeBufSize] = {};
    const char* desc = nullptr;
    uint32_t size = 0;
    TEST_ASSERT_TRUE(mt().getPendingConsent(name, sizeof(name), mime, sizeof(mime), &desc, &size,
                                            known, sizeof(known), nullptr, 0));
    TEST_ASSERT_EQUAL_STRING("Bob", name);
    TEST_ASSERT_EQUAL_STRING("Alice", known);

    TEST_ASSERT_TRUE(mt().respondConsent(mt().pendingConsentId(), true));
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Receiving), static_cast<int>(mt().recvState()));
    g_ble.data(c, chunkFrame(g_payload.data(), kLargeMtu - cdc::msg::kChunkHeaderLen));
    g_ble.data(c, chunkFrame(g_payload.data() + kLargeMtu - cdc::msg::kChunkHeaderLen,
                             g_payload.size() - (kLargeMtu - cdc::msg::kChunkHeaderLen)));
    g_ble.data(c, completeFrame(g_payload));
    tickFor(1000);
    TEST_ASSERT_EQUAL(1u, g_delivered);
    TEST_ASSERT_EQUAL(2u, g_ble.knownBadges[0].commits);
    TEST_ASSERT_EQUAL_STRING("Alice", g_ble.knownBadges[0].name.c_str());
}

void test_unknown_receive_shows_no_stored_name(void) {
    const uint16_t c = g_ble.inbound(kNewPeer, kLargeMtu);
    g_ble.control(c, offerFrame(static_cast<uint32_t>(g_payload.size())));
    tickFor(kTickMs);
    char name[cdc::msg::kNameBufSize] = {};
    char known[cdc::msg::kNameBufSize] = {'x'};
    char mime[cdc::msg::kMimeBufSize] = {};
    const char* desc = nullptr;
    uint32_t size = 0;
    TEST_ASSERT_TRUE(mt().getPendingConsent(name, sizeof(name), mime, sizeof(mime), &desc, &size,
                                            known, sizeof(known), nullptr, 0));
    TEST_ASSERT_EQUAL_STRING("", known);
    TEST_ASSERT_FALSE(mt().respondConsent(mt().pendingConsentId(), false));
}

void test_consent_counts_only_for_its_offer(void) {
    const auto frame = offerFrame(static_cast<uint32_t>(g_payload.size()));
    const uint16_t a = g_ble.inbound(kNewPeer, kLargeMtu);
    g_ble.control(a, frame);
    tickFor(kTickMs);
    const uint32_t shown = mt().pendingConsentId();
    TEST_ASSERT_NOT_EQUAL(0, shown);
    TEST_ASSERT_FALSE(g_ble.links[a].badge);

    g_ble.drop(a);
    const uint16_t b = g_ble.inbound(kFramer, kLargeMtu);
    g_ble.control(b, frame);
    tickFor(3 * kTickMs);
    const uint32_t next = mt().pendingConsentId();
    TEST_ASSERT_NOT_EQUAL(0, next);
    TEST_ASSERT_FALSE(mt().respondConsent(shown, true));
    TEST_ASSERT_EQUAL(next, mt().pendingConsentId());
    TEST_ASSERT_TRUE(mt().respondConsent(next, true));
    TEST_ASSERT_TRUE(g_ble.links[b].badge);
    g_ble.drop(b);
    tickFor(kTickMs);
}

void test_offer_without_prompt_event_is_busy(void) {
    cdc::core::g_eventQueueFull = true;
    const uint16_t c = g_ble.inbound(kNewPeer, kLargeMtu);
    g_ble.control(c, offerFrame(static_cast<uint32_t>(g_payload.size())));
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(0u, mt().pendingConsentId());
    TEST_ASSERT_EQUAL(static_cast<uint8_t>(StatusOp::Busy), g_ble.notifications.back().bytes[0]);
    TEST_ASSERT_FALSE(g_ble.live(c));
}

void test_known_badge_without_name_shows_no_offer_name_as_stored(void) {
    g_ble.knownBadges.push_back({kKnownPeer, "", 1});
    const uint16_t c = g_ble.inbound(kKnownPeer, kLargeMtu);
    g_ble.restore(c);
    g_ble.control(c, offerFrame(static_cast<uint32_t>(g_payload.size())));
    tickFor(kTickMs);
    char name[cdc::msg::kNameBufSize] = {};
    char known[cdc::msg::kNameBufSize] = {};
    TEST_ASSERT_TRUE(mt().getPendingConsent(name, sizeof(name), nullptr, 0, nullptr, nullptr,
                                            known, sizeof(known), nullptr, 0));
    TEST_ASSERT_EQUAL_STRING("?", known);
    TEST_ASSERT_EQUAL_STRING("Bob", name);
    g_ble.drop(c);
    tickFor(kTickMs);
}

void test_known_send_secures_before_offer(void) {
    g_ble.knownBadges.push_back({kPeer, "Alice", 1});
    TEST_ASSERT_TRUE(mt().sendTo(kPeer.a, kPeer.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size())));
    const uint16_t c = g_ble.completeConnect(kLargeMtu);
    tickFor(kTickMs);
    g_ble.discover(c);
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Securing), static_cast<int>(mt().sendState()));
    TEST_ASSERT_EQUAL(1u, g_ble.securityCalls);
    TEST_ASSERT_TRUE(g_ble.writes.empty());

    g_ble.restore(c);
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Offering), static_cast<int>(mt().sendState()));
    g_ble.notify(c, StatusOp::Accept);
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(1u, g_ble.securityCalls);
    TEST_ASSERT_EQUAL(g_payload.size(), chunkBytesOn(c));
    g_ble.notify(c, StatusOp::Done);
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Idle), static_cast<int>(mt().sendState()));
    TEST_ASSERT_EQUAL(2u, g_ble.knownBadges[0].commits);
}

void test_known_send_failed_key_keeps_badge(void) {
    g_ble.knownBadges.push_back({kPeer, "Alice", 1});
    TEST_ASSERT_TRUE(mt().sendTo(kPeer.a, kPeer.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size())));
    const uint16_t c = g_ble.completeConnect(kLargeMtu);
    tickFor(kTickMs);
    g_ble.discover(c);
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Securing), static_cast<int>(mt().sendState()));
    constexpr int kKeyMissing = 0x206;
    g_ble.onEnc(c, kKeyMissing);
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Idle), static_cast<int>(mt().sendState()));
    TEST_ASSERT_EQUAL(1, static_cast<int>(g_ble.keyFailed.size()));
    TEST_ASSERT_TRUE(g_ble.keyFailed[0] == kPeer);
    TEST_ASSERT_EQUAL(1, static_cast<int>(g_ble.knownBadges.size()));
}

void test_known_send_waits_for_sleeping_badge(void) {
    g_ble.knownBadges.push_back({kKnownPeer, "Alice", 1});
    TEST_ASSERT_TRUE(mt().sendTo(kKnownPeer.a, kKnownPeer.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size())));
    TEST_ASSERT_EQUAL_UINT32(cdc::msg::kKnownConnectTimeoutMs, g_ble.connectTimeoutMs);
    tickFor(cdc::msg::kConnectTimeoutMs + kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Connecting), static_cast<int>(mt().sendState()));
    const uint16_t c = g_ble.completeConnect(kLargeMtu);
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(c, g_ble.discovered[0]);
    mt().cancelSend();
    tickFor(kTickMs);

    TEST_ASSERT_TRUE(mt().sendTo(kNewPeer.a, kNewPeer.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size())));
    TEST_ASSERT_EQUAL_UINT32(cdc::msg::kConnectTimeoutMs, g_ble.connectTimeoutMs);
    tickFor(cdc::msg::kConnectTimeoutMs + kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Idle), static_cast<int>(mt().sendState()));
}

void test_lower_address_keeps_advertising_while_connecting(void) {
    std::memset(g_ble.ownMac, 0x00, sizeof(g_ble.ownMac));
    g_ble.ownMac[5] = 0x11;  // most significant byte equals kPeer's, the next is lower
    TEST_ASSERT_TRUE(mt().sendTo(kPeer.a, kPeer.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size())));
    TEST_ASSERT_TRUE(g_ble.connectKeepsAdvertising);
    mt().cancelSend();
    tickFor(kTickMs);

    std::memset(g_ble.ownMac, 0xFF, sizeof(g_ble.ownMac));
    TEST_ASSERT_TRUE(mt().sendTo(kPeer.a, kPeer.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size())));
    TEST_ASSERT_FALSE(g_ble.connectKeepsAdvertising);
    mt().cancelSend();
    tickFor(kTickMs);
}

void test_send_yields_to_offer_from_its_target(void) {
    TEST_ASSERT_TRUE(mt().sendTo(kNewPeer.a, kNewPeer.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size())));
    // An offer from another badge leaves the send connecting.
    const uint16_t other = g_ble.inbound(kIntruder, kLargeMtu);
    g_ble.control(other, offerFrame(static_cast<uint32_t>(g_payload.size())));
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Connecting), static_cast<int>(mt().sendState()));
    TEST_ASSERT_FALSE(mt().respondConsent(mt().pendingConsentId(), false));
    tickFor(kTickMs);

    // The target connects in and offers first: the send ends, the offer is prompted.
    MessageTransfer::TransferResult res;
    while (mt().consumeResult(&res)) {}
    const uint16_t c = g_ble.inbound(kNewPeer, kLargeMtu);
    g_ble.control(c, offerFrame(static_cast<uint32_t>(g_payload.size())));
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Idle), static_cast<int>(mt().sendState()));
    TEST_ASSERT_FALSE(g_ble.connectPending);
    TEST_ASSERT_TRUE(mt().consumeResult(&res));
    TEST_ASSERT_TRUE(res.wasSend);
    TEST_ASSERT_EQUAL(static_cast<int>(cdc::msg::Reason::PeerSending), static_cast<int>(res.reason));
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::AwaitingConsent), static_cast<int>(mt().recvState()));
    TEST_ASSERT_FALSE(mt().respondConsent(mt().pendingConsentId(), false));
}

void test_open_picker_keeps_interactive_send(void) {
    TEST_ASSERT_TRUE(mt().beginInteractiveSend(kMime, g_payload.data(),
                                               static_cast<uint32_t>(g_payload.size())));
    constexpr uint32_t kPickerRefreshMs = 1500;
    for (uint32_t t = 0; t < 2 * cdc::msg::kQueueWaitTimeoutMs; t += kPickerRefreshMs) {
        mt().keepPicking();
        tickFor(kPickerRefreshMs);
    }
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::PickingPeer), static_cast<int>(mt().sendState()));
    tickFor(cdc::msg::kQueueWaitTimeoutMs + kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Idle), static_cast<int>(mt().sendState()));
}

cdc::hal::BleScanResult scanOf(const Addr& a, const char* name, int8_t rssi) {
    cdc::hal::BleScanResult r{};
    std::strncpy(r.name, name, sizeof(r.name) - 1);
    std::memcpy(r.mac, a.a, 6);
    r.addrType = a.type;
    r.rssi = rssi;
    r.lastSeenMs = static_cast<uint32_t>(g_nowUs / 1000);
    r.badge = true;
    return r;
}

void test_send_targets_list_recent_known_badges_asleep_after_nearby(void) {
    constexpr int8_t kRssi = -50;
    g_ble.knownBadges.push_back({kKnownPeer, "Alice", 1, true});
    g_ble.knownBadges.push_back({kFramer, "Old", 1, false});
    g_ble.knownBadges.push_back({kPeer, "Near", 1, true});
    g_ble.scan.push_back(scanOf(kPeer, "Nearby", kRssi));
    mt().resetPeerList();

    cdc::msg::PeerInfo out[4] = {};
    TEST_ASSERT_EQUAL(2, mt().getSendTargets(out, 4));
    TEST_ASSERT_EQUAL_STRING("Near", out[0].name);
    TEST_ASSERT_FALSE(out[0].asleep);
    TEST_ASSERT_EQUAL(kRssi, out[0].rssi);
    TEST_ASSERT_EQUAL_STRING("Alice", out[1].name);
    TEST_ASSERT_TRUE(out[1].asleep);
    TEST_ASSERT_EQUAL_MEMORY(kKnownPeer.a, out[1].addr, 6);

    // Also when the list has no room for more.
    TEST_ASSERT_EQUAL(1, mt().getSendTargets(out, 1));
    TEST_ASSERT_FALSE(out[0].asleep);
    TEST_ASSERT_EQUAL_STRING("Near", out[0].name);
}

void test_failed_send_names_its_stage(void) {
    MessageTransfer::TransferResult res;
    while (mt().consumeResult(&res)) {}
    g_ble.enabled = false;
    const bool started = mt().beginInteractiveSend(kMime, g_payload.data(),
                                                   static_cast<uint32_t>(g_payload.size()));
    g_ble.enabled = true;
    TEST_ASSERT_FALSE(started);
    TEST_ASSERT_TRUE(mt().consumeResult(&res));
    TEST_ASSERT_TRUE(res.wasSend);
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Idle), static_cast<int>(res.stage));

    TEST_ASSERT_TRUE(mt().sendTo(kPeer.a, kPeer.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size())));
    tickFor(cdc::msg::kConnectTimeoutMs + 2 * kTickMs);
    TEST_ASSERT_TRUE(mt().consumeResult(&res));
    TEST_ASSERT_EQUAL(static_cast<int>(cdc::msg::Reason::Timeout), static_cast<int>(res.reason));
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Connecting), static_cast<int>(res.stage));
    TEST_ASSERT_EQUAL(static_cast<int>(SendState::Connecting), static_cast<int>(mt().sendOutcome().stage));
}

void test_scans_for_a_target_keep_advertising(void) {
    g_ble.scanKeepsAdvertising = false;
    TEST_ASSERT_TRUE(mt().beginInteractiveSend(kMime, g_payload.data(),
                                               static_cast<uint32_t>(g_payload.size())));
    TEST_ASSERT_TRUE(g_ble.scanKeepsAdvertising);
    g_ble.scanKeepsAdvertising = false;
    TEST_ASSERT_TRUE(mt().startDiscovery(1000));
    TEST_ASSERT_TRUE(g_ble.scanKeepsAdvertising);
    mt().cancelSend();
    tickFor(kTickMs);
}

void test_nearest_badge_is_listed_in_a_crowd_of_badges(void) {
    constexpr uint8_t kBadges = 40;
    for (uint8_t i = 0; i < kBadges; ++i) {
        const Addr a = {{i, 1, 2, 3, 4, 5}, 0};
        g_ble.scan.push_back(scanOf(a, i + 1 == kBadges ? "Next to me" : "Far", i + 1 == kBadges ? -40 : -80));
    }
    mt().resetPeerList();
    cdc::msg::PeerInfo out[cdc::msg::kPeerHoldCapacity] = {};
    const uint8_t n = mt().getSendTargets(out, cdc::msg::kPeerHoldCapacity);
    bool found = false;
    for (uint8_t i = 0; i < n; ++i) found = found || std::strcmp(out[i].name, "Next to me") == 0;
    TEST_ASSERT_TRUE(found);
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
    TEST_ASSERT_FALSE(mt().respondConsent(mt().pendingConsentId(), false));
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

void test_peer_list_holds_peer_between_scans(void) {
    mt().resetPeerList();
    g_ble.scan.push_back(scanOf(kPeer, "Nearby", -60));
    cdc::msg::PeerInfo out[2] = {};
    TEST_ASSERT_EQUAL(1, mt().getNearbyPeers(out, 2));
    // The next scan starts empty: the peer stays until kPeerHoldMs after its packet.
    g_ble.scan.clear();
    tickFor(cdc::msg::kPeerHoldMs - kTickMs);
    TEST_ASSERT_EQUAL(1, mt().getNearbyPeers(out, 2));
    TEST_ASSERT_EQUAL(-60, out[0].rssi);
    tickFor(2 * kTickMs);
    TEST_ASSERT_EQUAL(0, mt().getNearbyPeers(out, 2));
}

/// \return the reason of the latest send result.
cdc::msg::Reason sendResultReason() {
    MessageTransfer::TransferResult res;
    TEST_ASSERT_TRUE(mt().consumeResult(&res));
    TEST_ASSERT_TRUE(res.wasSend);
    return res.reason;
}

void test_own_cancel_reports_cancelled(void) {
    offeringSend();
    mt().cancelSend();
    TEST_ASSERT_EQUAL(static_cast<int>(cdc::msg::Reason::Cancelled),
                      static_cast<int>(sendResultReason()));
}

void test_decline_then_drop_reports_declined(void) {
    const uint16_t c = offeringSend();
    const uint8_t decline[2] = {static_cast<uint8_t>(StatusOp::Decline),
                                static_cast<uint8_t>(cdc::msg::Reason::UserDeclined)};
    g_ble.onNotify(c, kStatusHandle, decline, sizeof(decline));
    g_ble.drop(c);
    tickFor(kTickMs);
    TEST_ASSERT_EQUAL(static_cast<int>(cdc::msg::Reason::UserDeclined),
                      static_cast<int>(sendResultReason()));
}

void test_send_outcome_follows_send_and_survives_result_read(void) {
    using State = MessageTransfer::SendOutcome::State;
    const uint32_t seqBefore = mt().sendOutcome().seq;
    const uint16_t c = offeringSend();
    TEST_ASSERT_EQUAL(static_cast<int>(State::Pending), static_cast<int>(mt().sendOutcome().state));
    TEST_ASSERT_EQUAL_UINT32(seqBefore + 1, mt().sendOutcome().seq);
    const uint8_t decline[2] = {static_cast<uint8_t>(StatusOp::Decline),
                                static_cast<uint8_t>(cdc::msg::Reason::UserDeclined)};
    g_ble.onNotify(c, kStatusHandle, decline, sizeof(decline));
    g_ble.drop(c);
    tickFor(kTickMs);
    sendResultReason();
    const auto outcome = mt().sendOutcome();
    TEST_ASSERT_EQUAL(static_cast<int>(State::Failed), static_cast<int>(outcome.state));
    TEST_ASSERT_EQUAL(static_cast<int>(cdc::msg::Reason::UserDeclined),
                      static_cast<int>(outcome.reason));
    TEST_ASSERT_EQUAL_UINT32(seqBefore + 1, outcome.seq);
}

/// \p peer connects and offers, over a link encrypted with its stored key if
/// \p known. \return the link.
uint16_t offerFrom(const Addr& peer, bool known) {
    const uint16_t c = g_ble.inbound(peer, kLargeMtu);
    if (known) g_ble.restore(c);
    g_ble.control(c, offerFrame(static_cast<uint32_t>(g_payload.size())));
    tickFor(kTickMs);
    return c;
}

/// Address of the \p n th stranger.
Addr stranger(uint8_t n) { return Addr{{0x70, 0x71, 0x72, 0x73, 0x74, n}, 1}; }

void test_session_peer_needs_the_stored_key(void) {
    const Addr friendly = {{0x91, 0x92, 0x93, 0x94, 0x95, 0x96}, 0};
    TEST_ASSERT_TRUE(mt().sendTo(friendly.a, friendly.type, kMime, g_payload.data(),
                                 static_cast<uint32_t>(g_payload.size()), true));
    completeSend(g_ble.completeConnect(kLargeMtu));
    g_ble.deliverDrops();

    offerFrom(friendly, false);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::AwaitingConsent), static_cast<int>(mt().recvState()));
    mt().respondConsent(mt().pendingConsentId(), false);
    tickFor(kTickMs);
    // The declined impostor does not quieten the badge itself.
    offerFrom(friendly, true);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Receiving), static_cast<int>(mt().recvState()));
}

void test_strangers_run_out_of_prompts_known_badges_do_not(void) {
    using cdc::msg::kMaxPromptsPerWindow;
    // Within the offer rate of a connection handle.
    constexpr uint32_t kOfferSpacingMs = cdc::msg::kOfferWindowMs / cdc::msg::kMaxOffersPerWindow + kTickMs;
    uint8_t n = 0;
    for (; n < kMaxPromptsPerWindow; ++n) {
        const uint16_t c = offerFrom(stranger(n), false);
        TEST_ASSERT_EQUAL(static_cast<int>(RecvState::AwaitingConsent), static_cast<int>(mt().recvState()));
        g_ble.control(c, {static_cast<uint8_t>(cdc::msg::ControlOp::Abort)});
        tickFor(kOfferSpacingMs);
    }
    // Nothing was accepted: the window is twice as long now.
    tickFor(cdc::msg::kPromptWindowMs + 1000);
    offerFrom(stranger(n++), false);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Idle), static_cast<int>(mt().recvState()));

    g_ble.knownBadges.push_back({kKnownPeer, "Alice", 1});
    offerFrom(kKnownPeer, true);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::AwaitingConsent), static_cast<int>(mt().recvState()));
    TEST_ASSERT_TRUE(mt().respondConsent(mt().pendingConsentId(), true));
    tickFor(kSettleMs);

    offerFrom(stranger(n), false);
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::AwaitingConsent), static_cast<int>(mt().recvState()));
    mt().respondConsent(mt().pendingConsentId(), false);
}

void test_payload_goes_only_to_the_named_handler(void) {
    constexpr const char* kSharedMime = "text/x-shared";
    static unsigned taken = 0;
    const auto deliver = [](const uint8_t*, uint32_t, const char*, const char*) {
        ++taken;
        return true;
    };
    // The id decides, not the display name another plugin may share.
    const cdc::msg::HandlerOwner messenger = {"messenger", "Messenger"};
    for (const cdc::msg::HandlerOwner& owner : {cdc::msg::HandlerOwner{"other", "Messenger"}, messenger}) {
        taken = 0;
        TEST_ASSERT_TRUE(mt().registerHandler(kSharedMime, "x", deliver, {}, {}, messenger));
        const uint16_t c = g_ble.inbound(kFramer, kLargeMtu);
        g_ble.control(c, offerFrame(10, kSharedMime));
        tickFor(kTickMs);
        TEST_ASSERT_TRUE(mt().respondConsent(mt().pendingConsentId(), true));
        g_ble.pair(c, true);
        TEST_ASSERT_TRUE(mt().registerHandler(kSharedMime, "x", deliver, {}, {}, owner));
        const std::vector<uint8_t> data(10, 1);
        g_ble.data(c, chunkFrame(data.data(), data.size()));
        g_ble.data(c, completeFrame(data));
        tickFor(1000);
        TEST_ASSERT_EQUAL(std::strcmp(owner.id, messenger.id) == 0 ? 1u : 0u, taken);
        mt().unregisterHandler(kSharedMime);
    }
}

void test_quiet_peer_is_declined(void) {
    const Addr quietPeer = {{0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6}, 0};
    const uint16_t c = g_ble.inbound(quietPeer, kLargeMtu);
    g_ble.control(c, offerFrame(static_cast<uint32_t>(g_payload.size())));
    tickFor(kTickMs);
    TEST_ASSERT_FALSE(mt().respondConsent(mt().pendingConsentId(), false));
    g_ble.deliverDrops();
    const uint16_t again = g_ble.inbound(quietPeer, kLargeMtu);
    g_ble.control(again, offerFrame(static_cast<uint32_t>(g_payload.size())));
    tickFor(kTickMs);
    TEST_ASSERT_TRUE(declinedWith(again, cdc::msg::Reason::UserDeclined));
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Idle), static_cast<int>(mt().recvState()));
}

/// MIME types of the deferred resolver: a confirmed and an unconfirmed plugin.
constexpr const char* kReadyMime = "text/x-ready";
constexpr const char* kUnconfirmedMime = "text/x-unconfirmed";
constexpr const char* kPluginName = "Messenger";
constexpr const char* kPluginId = "messenger";
std::string g_deferredTo;
uint32_t g_deliveryId = 0;
cdc::msg::SenderInfo g_sender = {};
bool g_senderRead = false;

void installResolver() {
    using Match = MessageTransfer::DeferredMatch;
    mt().setDeferredHandler(
        [](const char* mime, cdc::msg::HandlerOwner& owner) {
            const bool ready = std::strcmp(mime, kReadyMime) == 0;
            const bool unconfirmed = std::strcmp(mime, kUnconfirmedMime) == 0;
            if (ready || unconfirmed) {
                std::strcpy(owner.id, kPluginId);
                std::strcpy(owner.name, kPluginName);
            }
            return ready ? Match::Ready : unconfirmed ? Match::Unconfirmed : Match::None;
        },
        [](const uint8_t*, uint32_t, const char*, const char* pluginId, uint32_t deliveryId) {
            g_deferredTo = pluginId;
            g_deliveryId = deliveryId;
            g_senderRead = mt().deliveringSender(&g_sender);
            return true;
        });
}

void test_unconfirmed_plugin_declined_before_consent(void) {
    installResolver();
    const uint16_t c = g_ble.inbound(kIntruder, kLargeMtu);
    g_ble.control(c, offerFrame(static_cast<uint32_t>(g_payload.size()), kUnconfirmedMime));
    tickFor(kTickMs);
    TEST_ASSERT_TRUE(declinedWith(c, cdc::msg::Reason::Unconfirmed));
    TEST_ASSERT_EQUAL(static_cast<int>(RecvState::Idle), static_cast<int>(mt().recvState()));
    char owner[cdc::msg::kNameBufSize] = {};
    TEST_ASSERT_TRUE(mt().takeUnconfirmedOffer(owner, sizeof(owner)));
    TEST_ASSERT_EQUAL_STRING(kPluginName, owner);
    TEST_ASSERT_FALSE(mt().takeUnconfirmedOffer(owner, sizeof(owner)));

    // Within the interval a further offer raises no new hint, after it one.
    g_ble.control(c, offerFrame(static_cast<uint32_t>(g_payload.size()), kUnconfirmedMime));
    TEST_ASSERT_FALSE(mt().takeUnconfirmedOffer(owner, sizeof(owner)));
    tickFor(cdc::msg::kUnconfirmedHintIntervalMs);
    g_ble.control(c, offerFrame(static_cast<uint32_t>(g_payload.size()), kUnconfirmedMime));
    TEST_ASSERT_TRUE(mt().takeUnconfirmedOffer(owner, sizeof(owner)));
}

void test_plugin_offer_names_plugin_and_sender(void) {
    installResolver();
    g_senderRead = false;
    const uint16_t c = g_ble.inbound(kNewPeer, kLargeMtu);
    g_ble.control(c, offerFrame(static_cast<uint32_t>(g_payload.size()), kReadyMime));
    tickFor(kTickMs);
    char name[cdc::msg::kNameBufSize] = {};
    char mime[cdc::msg::kMimeBufSize] = {};
    char owner[cdc::msg::kNameBufSize] = {};
    const char* desc = nullptr;
    uint32_t size = 0;
    TEST_ASSERT_TRUE(mt().getPendingConsent(name, sizeof(name), mime, sizeof(mime), &desc, &size,
                                            nullptr, 0, owner, sizeof(owner)));
    TEST_ASSERT_EQUAL_STRING(kPluginName, owner);

    TEST_ASSERT_TRUE(mt().respondConsent(mt().pendingConsentId(), true));
    g_ble.pair(c, true);
    g_ble.data(c, chunkFrame(g_payload.data(), kLargeMtu - cdc::msg::kChunkHeaderLen));
    g_ble.data(c, chunkFrame(g_payload.data() + kLargeMtu - cdc::msg::kChunkHeaderLen,
                             g_payload.size() - (kLargeMtu - cdc::msg::kChunkHeaderLen)));
    g_ble.data(c, completeFrame(g_payload));
    tickFor(kTickMs * 2);
    TEST_ASSERT_TRUE(g_senderRead);
    TEST_ASSERT_EQUAL_STRING(kPluginId, g_deferredTo.c_str());
    TEST_ASSERT_EQUAL_STRING("Bob", g_sender.name);
    TEST_ASSERT_EQUAL_MEMORY(kNewPeer.a, g_sender.addr, 6);
    TEST_ASSERT_FALSE(g_sender.known);

    // The late report of an earlier delivery does not count for this one.
    MessageTransfer::TransferResult res;
    while (mt().consumeResult(&res)) {}
    mt().completeDeferredDelivery(g_deliveryId - 1, true);
    tickFor(kTickMs);
    TEST_ASSERT_FALSE(mt().consumeResult(&res));

    mt().completeDeferredDelivery(g_deliveryId, true);
    tickFor(kTickMs);
    TEST_ASSERT_TRUE(mt().consumeResult(&res));
    TEST_ASSERT_TRUE(res.ok);
    TEST_ASSERT_FALSE(res.wasSend);
    TEST_ASSERT_EQUAL_STRING(kPluginName, res.owner);
    cdc::msg::SenderInfo after = {};
    TEST_ASSERT_FALSE(mt().deliveringSender(&after));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_host_pairing_outside_transfer_bonds);
    RUN_TEST(test_receive_keeps_known_badge_not_host_bond);
    RUN_TEST(test_aborted_receive_keeps_no_badge);
    RUN_TEST(test_send_keeps_known_badge_not_host_bond);
    RUN_TEST(test_known_receive_shows_stored_name_without_pairing);
    RUN_TEST(test_unknown_receive_shows_no_stored_name);
    RUN_TEST(test_consent_counts_only_for_its_offer);
    RUN_TEST(test_offer_without_prompt_event_is_busy);
    RUN_TEST(test_known_badge_without_name_shows_no_offer_name_as_stored);
    RUN_TEST(test_known_send_secures_before_offer);
    RUN_TEST(test_known_send_failed_key_keeps_badge);
    RUN_TEST(test_known_send_waits_for_sleeping_badge);
    RUN_TEST(test_lower_address_keeps_advertising_while_connecting);
    RUN_TEST(test_send_yields_to_offer_from_its_target);
    RUN_TEST(test_open_picker_keeps_interactive_send);
    RUN_TEST(test_failed_send_names_its_stage);
    RUN_TEST(test_scans_for_a_target_keep_advertising);
    RUN_TEST(test_nearest_badge_is_listed_in_a_crowd_of_badges);
    RUN_TEST(test_send_targets_list_recent_known_badges_asleep_after_nearby);
    RUN_TEST(test_sender_uses_only_its_own_link);
    RUN_TEST(test_accept_check_refuses_offer_before_consent);
    RUN_TEST(test_offer_framing);
    RUN_TEST(test_data_reserved_byte_rejected);
    RUN_TEST(test_cancel_sends_abort);
    RUN_TEST(test_timeout_sends_abort);
    RUN_TEST(test_cancel_before_discovery_sends_no_abort);
    RUN_TEST(test_peer_decline_sends_no_abort);
    RUN_TEST(test_peer_list_holds_peer_between_scans);
    RUN_TEST(test_own_cancel_reports_cancelled);
    RUN_TEST(test_decline_then_drop_reports_declined);
    RUN_TEST(test_send_outcome_follows_send_and_survives_result_read);
    RUN_TEST(test_quiet_peer_is_declined);
    RUN_TEST(test_session_peer_needs_the_stored_key);
    RUN_TEST(test_strangers_run_out_of_prompts_known_badges_do_not);
    RUN_TEST(test_payload_goes_only_to_the_named_handler);
    RUN_TEST(test_unconfirmed_plugin_declined_before_consent);
    RUN_TEST(test_plugin_offer_names_plugin_and_sender);
    return UNITY_END();
}
