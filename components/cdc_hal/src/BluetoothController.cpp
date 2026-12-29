/**
 * ESP32 Bluetooth (BLE) Controller Implementation
 * Full BLE stack management with NimBLE (when available)
 *
 * Requires CONFIG_BT_ENABLED and CONFIG_BT_NIMBLE_ENABLED in sdkconfig
 */

#include "cdc_hal/IBluetoothController.h"
#include "cdc_hal/BleListeners.h"
#include "cdc_hal/BlePairingRequest.h"
#include "cdc_hal/BondGate.h"
#include "cdc_hal/GattSubscriptions.h"
#include "cdc_hal/KnownBadgeTable.h"
#include "cdc_hal/LinkClaim.h"
#include "cdc_hal/hw_config.h"
#include "cdc_core/EventBus.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/Raii.h"
#include "cdc_log.h"
#include "sdkconfig.h"
#include "esp_attr.h"

static const char* TAG = "BT-Ctrl";

// Full implementation is compiled only when NimBLE support is enabled.
#if defined(CONFIG_BT_ENABLED) && defined(CONFIG_BT_NIMBLE_ENABLED)

#include "esp_bt.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "host/ble_uuid.h"
#include "host/ble_att.h"
#include "host/util/util.h"
#include "host/ble_store.h"
#include "store/config/ble_store_config.h"

/** \brief Forward declaration for NimBLE NVS-backed bond store initializer. */
extern "C" void ble_store_config_init(void);
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <cstdio>
#include <atomic>
#include <cstring>
#include <algorithm>
#include <new>

namespace cdc::hal {

/**
 * \brief Forward declaration of the NimBLE host task entry point.
 */
static void bleHostTask(void* param);

/**
 * \brief Forward declarations for central-role GATT client callbacks.
 */
static int gattcSvcDiscCb(uint16_t connHandle, const struct ble_gatt_error* error,
                           const struct ble_gatt_svc* service, void* arg);
static int gattcChrDiscCb(uint16_t connHandle, const struct ble_gatt_error* error,
                           const struct ble_gatt_chr* chr, void* arg);
static int gattcReadCb(uint16_t connHandle, const struct ble_gatt_error* error,
                        struct ble_gatt_attr* attr, void* arg);
static int gattcWriteCb(uint16_t connHandle, const struct ble_gatt_error* error,
                          struct ble_gatt_attr* attr, void* arg);
static int gattcDscDiscCb(uint16_t connHandle, const struct ble_gatt_error* error,
                           uint16_t chr_val_handle, const struct ble_gatt_dsc* dsc, void* arg);
static int gattcReadLongCb(uint16_t connHandle, const struct ble_gatt_error* error,
                            struct ble_gatt_attr* attr, void* arg);

/**
 * \brief Internal limits for dynamic GATT service registration.
 */

static constexpr uint8_t MAX_REGISTERED_SERVICES = IBluetoothController::MAX_REGISTERED_SERVICES;
/// \brief Last service slot, reserved exclusively for a plugin-registered service.
static constexpr uint8_t PLUGIN_SERVICE_SLOT = MAX_REGISTERED_SERVICES - 1;
static constexpr uint8_t MAX_CHARS_PER_SERVICE = IBluetoothController::MAX_CHARS_PER_SERVICE;
static constexpr uint8_t MAX_DESCRIPTORS_PER_CHAR = 2;
static constexpr uint8_t MAX_ADV_UUIDS = 4;
static constexpr uint8_t MAX_CONN_CALLBACKS = 8;
static constexpr uint8_t MAX_CONNECTIONS = 2;
// NimBLE in ESP-IDF 5.5.0 indexes per-connection arrays (ble_gap.c slave_conn)
// by the controller's connection handle, which ranges up to BLE_MAX_ACT - 1.
static_assert(CONFIG_BT_NIMBLE_MAX_CONNECTIONS >= CONFIG_BT_CTRL_BLE_MAX_ACT,
              "NimBLE connection arrays must cover every controller connection handle");
static constexpr uint8_t MAX_SUBSCRIBE_ENTRIES = 16;
/// Bulk notifications need at least 1/BULK_NOTIFY_POOL_SHARE of the msys pool free.
static constexpr int BULK_NOTIFY_POOL_SHARE = 4;
static constexpr uint8_t MAX_BONDS = 5;
/// Subscription records the bond store keeps per bonded host.
static constexpr uint8_t kStoredSubscriptionsPerBond = 8;
static_assert(CONFIG_BT_NIMBLE_MAX_CCCDS >= MAX_BONDS * kStoredSubscriptionsPerBond,
              "the subscription store must hold the share of every bonded host");

/// \brief Slow advertising interval, TGAP(adv_slow_interval) 1 s to 1.2 s
///        (Core Spec Vol 3, Part C, Appendix A); the fast interval is
///        TGAP(adv_fast_interval1), BLE_GAP_ADV_FAST_INTERVAL1_MIN/MAX.
static constexpr uint16_t kSlowAdvIntervalMin = BLE_GAP_ADV_ITVL_MS(1000);
static constexpr uint16_t kSlowAdvIntervalMax = BLE_GAP_ADV_ITVL_MS(1200);

/// \brief Delay after stopping advertising so an in-flight connect surfaces in the connection table.
static constexpr uint32_t kConnectSettleMs = 50;
/// \brief Poll interval and bound while a cancelled background connect winds down.
static constexpr uint32_t kConnectCancelPollMs = 10;
static constexpr uint32_t kConnectCancelTimeoutMs = 300;
/// \brief Age from which a stranger's link gives way to a background connect;
///        a younger one may be about to pair or to send an offer.
static constexpr uint32_t kBackgroundEvictMinAgeMs = 10 * 1000;
/// \brief Longest attribute value (Core Spec Vol 3, Part F, 3.2.9).
static constexpr uint16_t kMaxAttrValueLen = 512;
/// \brief Poll interval while draining disconnects before NimBLE shutdown.
static constexpr uint32_t kDisconnectDrainPollMs = 20;
/// \brief Upper bound for the disconnect drain before shutdown proceeds anyway.
static constexpr uint32_t kDisconnectDrainTimeoutMs = 1000;
/// \brief Time a peripheral link may stay unencrypted before it is dropped,
///        unless a pairing waits for the user or a link-in-use callback keeps
///        it. ATT activity does not extend it.
static constexpr uint64_t kUnencryptedLinkTimeoutUs = 40ULL * 1000 * 1000;

/// \brief Identity keys are exchanged only with hosts; a badge pairing exchanges none.
static constexpr uint8_t kHostKeyDist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
static constexpr uint8_t kBadgeKeyDist = BLE_SM_PAIR_KEY_DIST_ENC;

/// \brief NVS namespace of the known badges; key kKnownBadgeKeyFmt per table slot.
static constexpr const char* kKnownBadgeNs = "cdc_kbadge";
static constexpr const char* kKnownBadgeKeyFmt = "kb%02u";
static constexpr size_t kKnownBadgeKeyLen = NVS_KEY_NAME_MAX_SIZE;

/// \brief BLE_ADDR_ANY as an object: a store key with it names no peer.
static const ble_addr_t kAddrAny = {};

/// \brief Monotonic seconds since boot, the clock of known-badge sightings.
static uint32_t monoSeconds() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000000);
}

/// \brief Monotonic milliseconds since boot, the clock of RSSI tracking.
static uint32_t monoMillis() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

/**
 * \brief Known-badge store: bonds of badge-to-badge transfer peers, one pending
 *        entry per connection slot with a badge pairing. Guarded by
 *        BluetoothController::knownBadgeMutex_.
 */
using KnownBadges = KnownBadgeTable<ble_store_value_sec, IBluetoothController::MAX_KNOWN_BADGES,
                                    MAX_CONNECTIONS>;
EXT_RAM_BSS_ATTR static KnownBadges s_knownBadges;

/**
 * \brief Persistent NimBLE-side storage for one registered service definition.
 */
struct InternalService {
    bool active = false;

    // NimBLE-native UUID storage
    ble_uuid_any_t svcUuid;
    ble_uuid_any_t charUuids[MAX_CHARS_PER_SERVICE];

    // NimBLE characteristic + service definitions (must persist)
    ble_gatt_chr_def nimbleChars[MAX_CHARS_PER_SERVICE + 1]; // +1 terminator
    ble_gatt_svc_def nimbleSvcs[2];                          // +1 terminator

    // Per-characteristic descriptor backing storage (e.g. HID Report Reference).
    // Packed layout per descriptor slot: [0] = data length, [1..4] = data bytes.
    ble_uuid_any_t dscUuids[MAX_CHARS_PER_SERVICE][MAX_DESCRIPTORS_PER_CHAR];
    ble_gatt_dsc_def dscDefs[MAX_CHARS_PER_SERVICE][MAX_DESCRIPTORS_PER_CHAR + 1];
    uint8_t dscPacked[MAX_CHARS_PER_SERVICE][MAX_DESCRIPTORS_PER_CHAR][5];

    // Callbacks registered by the module
    GattWriteCallback writeCallbacks[MAX_CHARS_PER_SERVICE];
    GattReadCallback readCallbacks[MAX_CHARS_PER_SERVICE];
    bool hostOnly[MAX_CHARS_PER_SERVICE] = {};  // registered with GattPerm::HOST_ONLY
    uint8_t numChars = 0;
};

EXT_RAM_BSS_ATTR static InternalService s_services[MAX_REGISTERED_SERVICES];

/**
 * \brief GATT client procedure state of one connection slot: the service
 *        discovery, the subscribe descriptor search and the long read. The
 *        NimBLE callbacks get the slot's entry as their argument; NimBLE ends
 *        every procedure of a link before the slot is freed.
 */
struct GattClientProc {
    IBluetoothController::DiscoveredService svc;
    uint16_t svcStart = 0;
    uint16_t svcEnd = 0;
    uint16_t subValueHandle = 0;
    uint16_t subCccdHandle = 0;
    uint16_t readLongHandle = 0;   ///< 0 = no long read runs
    uint16_t readLongLen = 0;
    bool readLongOverflow = false;
    uint8_t readLongBuf[kMaxAttrValueLen];
};

EXT_RAM_BSS_ATTR static GattClientProc s_clientProcs[MAX_CONNECTIONS];

/**
 * \brief Returns a service slot to its empty state. NimBLE must not use the
 *        slot meanwhile: the stack is down or the slot was never committed.
 * \param s Slot to clear.
 */
static void resetService(InternalService& s) {
    s.~InternalService();
    new (&s) InternalService();
}

/**
 * \brief Converts a generic BLE UUID into NimBLE's `ble_uuid_any_t` format.
 * \param src Source UUID representation.
 * \param dst Destination NimBLE UUID structure.
 * \return void
 */
static void convertUuid(const BleUuid& src, ble_uuid_any_t& dst) {
    if (src.type == BleUuid::UUID_16) {
        dst.u.type = BLE_UUID_TYPE_16;
        dst.u16.u.type = BLE_UUID_TYPE_16;
        dst.u16.value = src.u16;
    } else {
        dst.u.type = BLE_UUID_TYPE_128;
        dst.u128.u.type = BLE_UUID_TYPE_128;
        memcpy(dst.u128.value, src.u128, 16);
    }
}

/**
 * \brief Maps CDC GATT property/permission bits to NimBLE characteristic flags.
 * \param props Characteristic property bitmask (`GattProp`).
 * \param perms Characteristic permission bitmask (`GattPerm`).
 * \return NimBLE `ble_gatt_chr_flags` value.
 */
static ble_gatt_chr_flags mapProperties(uint8_t props, uint8_t perms) {
    ble_gatt_chr_flags flags = 0;
    if (props & GattProp::READ)         flags |= BLE_GATT_CHR_F_READ;
    if (props & GattProp::WRITE)        flags |= BLE_GATT_CHR_F_WRITE;
    if (props & GattProp::WRITE_NO_RSP) flags |= BLE_GATT_CHR_F_WRITE_NO_RSP;
    if (props & GattProp::NOTIFY)       flags |= BLE_GATT_CHR_F_NOTIFY;
    if (props & GattProp::INDICATE)     flags |= BLE_GATT_CHR_F_INDICATE;

    // Encryption requirements
    if (perms & GattPerm::READ_ENC)     flags |= BLE_GATT_CHR_F_READ_ENC;
    if (perms & GattPerm::WRITE_ENC)    flags |= BLE_GATT_CHR_F_WRITE_ENC;

    return flags;
}

/**
 * \brief Dispatches GATT read/write requests to registered characteristic callbacks.
 * \param connHandle Active BLE connection handle.
 * \param attrHandle Accessed attribute handle.
 * \param ctxt NimBLE access context.
 * \param arg Pointer to the owning internal service descriptor.
 * \return NimBLE ATT status code.
 */
/**
 * \brief Shared 512-byte access buffer used in the NimBLE host task only.
 *
 * NimBLE runs all GATT access callbacks on a single host task, so this buffer
 * cannot race with itself. Hoisting it out of `gattServiceAccessCb` reclaims
 * roughly 1 KB of host-task stack per call.
 */
EXT_RAM_BSS_ATTR static uint8_t s_gattAccessBuf[512];

/** \brief Whether a link is an encrypted, authenticated link to a bonded host. */
static bool isHostLink(uint16_t connHandle);

static int gattServiceAccessCb(uint16_t connHandle, uint16_t attrHandle,
                                struct ble_gatt_access_ctxt* ctxt, void* arg) {
    auto* svc = static_cast<InternalService*>(arg);
    if (!svc) return BLE_ATT_ERR_UNLIKELY;

    // Find which characteristic was accessed by matching UUID
    for (uint8_t i = 0; i < svc->numChars; i++) {
        if (ble_uuid_cmp(ctxt->chr->uuid, &svc->charUuids[i].u) == 0) {
            if (svc->hostOnly[i] && !isHostLink(connHandle)) {
                return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
            }
            if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR && svc->writeCallbacks[i]) {
                uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
                if (len > sizeof(s_gattAccessBuf)) len = sizeof(s_gattAccessBuf);
                ble_hs_mbuf_to_flat(ctxt->om, s_gattAccessBuf, len, nullptr);
                return svc->writeCallbacks[i](connHandle, attrHandle, s_gattAccessBuf, len);
            }
            if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR && svc->readCallbacks[i]) {
                uint16_t len = sizeof(s_gattAccessBuf);
                int rc = svc->readCallbacks[i](connHandle, attrHandle, s_gattAccessBuf, &len);
                if (rc == 0 && len > 0) {
                    os_mbuf_append(ctxt->om, s_gattAccessBuf, len);
                }
                return rc;
            }
            return 0; // No callback = allow silently
        }
    }

    return BLE_ATT_ERR_UNLIKELY;
}

/**
 * \brief Read callback for static descriptors (e.g. HID Report Reference).
 *
 * The `arg` is interpreted as packed (data length << 8) | (data byte 0..3 word).
 * We rely on the descriptor data being copied into `InternalService::dscData`
 * and referenced by a `void*` pointer stored in `ble_gatt_dsc_def::arg`.
 */
static int gattStaticDescriptorAccessCb(uint16_t connHandle, uint16_t attrHandle,
                                          struct ble_gatt_access_ctxt* ctxt, void* arg) {
    (void)attrHandle;
    (void)connHandle;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_DSC) return BLE_ATT_ERR_UNLIKELY;
    if (!arg) return BLE_ATT_ERR_UNLIKELY;

    // Layout: [0] = length, [1..4] = bytes
    const uint8_t* packed = static_cast<const uint8_t*>(arg);
    uint8_t len = packed[0];
    return os_mbuf_append(ctxt->om, packed + 1, len) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

/**
 * ESP32 Bluetooth Controller Implementation using NimBLE
 */
class BluetoothController : public IBluetoothController {
public:
    BluetoothController() {
        instance_ = this;
        lifecycleMutex_ = xSemaphoreCreateRecursiveMutex();
        stateMutex_ = xSemaphoreCreateRecursiveMutex();
        pairingMutex_ = xSemaphoreCreateMutex();
        knownBadgeMutex_ = xSemaphoreCreateMutex();
    }

    /**
     * \name IService implementation
     * \{
     */
    bool init() override;
    bool start() override;
    void stop() override;
    core::ServiceState getState() const override { return state_; }
    const char* getName() const override { return "bluetooth"; }
    /** \} */

    /**
     * \name IBluetoothController implementation
     * \{
     */
    bool enable() override;
    void disable() override;
    void notifySystemReady() override;
    bool isEnabled() const override { return enabled_; }
    bool getMacAddress(uint8_t* mac) const override;
    void setDeviceName(const char* name) override;
    const char* getDeviceName() const override { return deviceName_; }
    bool isConnected() const override;
    void disconnect() override;
    int8_t getRssi() const override;

    /**
     * \name Advertising
     * \{
     */
    void startAdvertising() override;
    void stopAdvertising() override;
    bool isAdvertising() const override { return ble_gap_adv_active() != 0; }
    void setFastAdvertising(uint8_t reason, bool on) override;
    bool addAdvertisingUuid(const BleUuid& uuid) override;
    void removeAdvertisingUuid(const BleUuid& uuid) override;
    bool setAdvertisingManufacturerData(uint16_t companyId,
                                         const uint8_t* data, uint16_t len) override;
    void clearAdvertisingManufacturerData() override;
    void setAppearance(uint16_t appearance) override;
    /** \} */

    /**
     * \name Scanning
     * \{
     */
    bool startScan(uint32_t durationMs, bool keepAdvertising) override;
    bool startBackgroundScan(uint32_t durationMs) override;
    void stopScan() override;
    void stopBackgroundScan() override;
    bool isScanComplete() const override { return !scanning_; }
    uint8_t getScanResults(BleScanResult* results, uint8_t maxResults) override;
    void trackStart(const uint8_t addr[6]) override;
    void trackStop() override;
    size_t trackTake(RssiSample* out, size_t maxCount) override;
    /** \} */

    /**
     * \name GATT Server
     * \{
     */
    bool registerGattService(const GattServiceDef& service,
                             bool pluginReserved = false) override;
    bool unregisterGattService(const BleUuid& serviceUuid) override;
    bool sendNotification(uint16_t connHandle, uint16_t attrHandle,
                          const uint8_t* data, uint16_t len) override;
    bool sendIndication(uint16_t connHandle, uint16_t attrHandle,
                        const uint8_t* data, uint16_t len) override;
    uint16_t getSecureSubscriber(uint16_t attrHandle) const override;
    bool isSecureSubscriber(uint16_t connHandle, uint16_t attrHandle) const override;
    uint16_t getMtu(uint16_t connHandle) const override;
    bool bulkNotifyAllowed() const override;
    uint16_t getConnectionHandle() const override { return primaryConnHandle(); }
    void clearAllBonds() override;
#if FEATURE_AGENT_DEBUG
    void debugDescribe(core::JsonWriter& w) const override;
#endif
    /** \} */

    /**
     * \name GATT Client (Central Role)
     * \{
     */
    bool connect(const uint8_t* addr, uint8_t addrType, uint32_t timeoutMs,
                 bool keepAdvertising) override;
    bool connectInBackground(const uint8_t* addr, uint8_t addrType, uint32_t timeoutMs) override;
    void cancelConnect() override;
    uint32_t connectAttempt() const override { return connectAttempt_.load(); }
    bool discoverServiceByUuid(uint16_t connHandle, const BleUuid& uuid) override;
    bool writeCharacteristic(uint16_t connHandle, uint16_t attrHandle,
                             const uint8_t* data, uint16_t len,
                             bool withResponse) override;
    bool readCharacteristic(uint16_t connHandle, uint16_t attrHandle) override;
    bool readLongCharacteristic(uint16_t connHandle, uint16_t attrHandle) override;
    bool enableNotifications(uint16_t connHandle, uint16_t cccdHandle) override;
    bool subscribeToCharacteristic(uint16_t connHandle, uint16_t valueHandle) override;
    void disconnectHandle(uint16_t connHandle) override;
    ListenerToken addServiceDiscoveryCallback(ServiceDiscoveryCallback cb) override;
    ListenerToken addCharacteristicReadCallback(CharacteristicReadCallback cb) override;
    ListenerToken addNotificationCallback(NotificationCallback cb) override;
    ListenerToken addWriteCompleteCallback(WriteCompleteCallback cb) override;
    void removeServiceDiscoveryCallback(ListenerToken token) override;
    void removeCharacteristicReadCallback(ListenerToken token) override;
    void removeNotificationCallback(ListenerToken token) override;
    void removeWriteCompleteCallback(ListenerToken token) override;
    void setServiceDiscoveryCallback(ServiceDiscoveryCallback cb) override;
    void setCharacteristicReadCallback(CharacteristicReadCallback cb) override;
    void setNotificationCallback(NotificationCallback cb) override;
    void setWriteCompleteCallback(WriteCompleteCallback cb) override;
    /** \} */

    /**
     * \name Connection callbacks
     * \{
     */
    ListenerToken addConnectionCallback(ConnectionCallback cb) override;
    ListenerToken addDisconnectionCallback(DisconnectionCallback cb) override;
    void removeConnectionCallback(ListenerToken token) override;
    void removeDisconnectionCallback(ListenerToken token) override;
    /** \} */

    /**
     * \name Pairing
     * \{
     */
    ListenerToken addNumericComparisonCallback(NumericComparisonCallback cb) override;
    void removeNumericComparisonCallback(ListenerToken token) override;
    void setNumericComparisonCallback(NumericComparisonCallback cb) override;
    void respondToPairing(uint16_t connHandle, uint32_t code, bool accept) override;
    bool isPairingPending(uint16_t connHandle, uint32_t code) const override;
    void setPasskeyCallback(PasskeyCallback cb) override;
    void setAuthCompleteCallback(AuthCompleteCallback cb) override;
    ListenerToken addEncryptionChangeCallback(EncChangeCallback cb) override;
    void removeEncryptionChangeCallback(ListenerToken token) override;
    ListenerToken addLinkInUseCallback(LinkInUseCallback cb) override;
    void removeLinkInUseCallback(ListenerToken token) override;
    void setClientDeviceCheck(ClientDeviceCheck check) override;
    bool initiateSecurity(uint16_t connHandle, bool passkeyOnly) override;
    bool setBadgePairing(uint16_t connHandle) override;
    bool isBadgePairing(uint16_t connHandle) const override;
    void setHostPairing(uint8_t reason, bool on) override;
    bool isHostPairing(uint8_t reason) const override;
    bool isCentralLinkTo(uint16_t connHandle, const uint8_t addr[6],
                         uint8_t addrType) const override;
    bool getPeerIdAddr(uint16_t connHandle, uint8_t addr[6], uint8_t* addrType) const override;
    void forgetBond(const uint8_t addr[6], uint8_t addrType) override;
    uint8_t getBondedDevices(BleBondInfo* out, uint8_t maxCount) const override;
    /** \} */

    /**
     * \name Known badges
     * \{
     */
    bool isKnownBadgeLink(uint16_t connHandle, char* name, size_t nameSize) const override;
    bool isKnownBadge(const uint8_t addr[6], uint8_t addrType, char* name,
                      size_t nameSize) const override;
    bool commitKnownBadge(const uint8_t addr[6], uint8_t addrType, const char* name,
                          int64_t nowS) override;
    uint8_t getKnownBadges(KnownBadgeInfo* out, uint8_t maxCount) const override;
    void noteKnownBadgeSeen(const uint8_t addr[6], uint8_t addrType) override;
    void noteKnownBadgeKeyFailed(const uint8_t addr[6], uint8_t addrType) override;
    void forgetKnownBadge(const uint8_t addr[6], uint8_t addrType) override;
    void forgetAllKnownBadges() override;
    /** \} */

    /**
     * \name Bond store callbacks (NimBLE host task and callers of NimBLE
     *       store functions, with the NimBLE host lock held)
     *
     * A new security record is stored only for a pairing the user accepted,
     * see storeSecurity(). Security records of known badges and of links with
     * a badge pairing go to the known-badge store; their CCCD, CSFC and RPA
     * records are not kept. Everything else, including every iteration over
     * all peers, goes to the NimBLE NVS store of the host bonds.
     * \{
     */
    int storeRead(int objType, const union ble_store_key* key, union ble_store_value* value);
    int storeWrite(int objType, const union ble_store_value* value);
    int storeDelete(int objType, const union ble_store_key* key);
    /** \} */

    /**
     * \name Connection event handlers (called from NimBLE callbacks)
     * \{
     */
    void onConnect(uint16_t connHandle, bool isPeripheral);
    void onConnectFailed(int status);
    void onDisconnect(uint16_t connHandle, int reason);
    void onSync();
    void onScanResult(const ble_gap_disc_desc* disc);
    void onScanComplete();
    void onAdvComplete();
    void onPasskeyAction(uint16_t connHandle, const ble_gap_passkey_params* params);
    void onPairingComplete(uint16_t connHandle, int status);
    void onEncChange(uint16_t connHandle, int status);
    void onSubscribe(const struct ble_gap_event* event);
    void onIndicationDone(uint16_t connHandle);
    void onMtuExchange(uint16_t connHandle, uint16_t mtu);
    /** \} */

    /**
     * \brief Tracks per-connection metadata.
     */
    struct ConnectionState {
        bool active = false;
        uint16_t handle = BLE_HS_CONN_HANDLE_NONE;
        bool isPeripheral = false;   // true = we are peripheral, false = central
        uint16_t mtu = 23;            // ATT MTU including 3-byte header
        bool badgePairing = false;    // pairing on this link bonds into the known-badge store
        bool securityRequested = false;  // initiateSecurity() ran on this link
        bool passkeyOnly = false;     // only Passkey Entry pairs on this link
        uint32_t connectedMs = 0;     // monoMillis() at the connect
        bool indicationPending = false;  // an indication awaits its confirmation
    };

    uint16_t primaryConnHandle() const;
    int8_t findConnectionSlot(uint16_t handle) const;

private:
    /// \brief Starts a central connect; see connect() and connectInBackground().
    bool beginConnect(const uint8_t* addr, uint8_t addrType, uint32_t timeoutMs, bool background,
                      bool keepAdvertising);
    /// \brief Cancels a pending background connect and waits until it ended.
    ///        Called without stateMutex_ held, never on the NimBLE host task.
    /// \return false if a central connect still runs.
    bool yieldBackgroundConnect();
    /// \brief Frees a connection slot for an own connect: drops the oldest
    ///        link of a stranger (oldestStrangerLink()), see connect() and
    ///        connectInBackground(). Called without stateMutex_ held.
    /// \return false if every link stays.
    bool evictStranger(bool background);
    /// \brief Clears a connection slot whose link ended or gives way. The
    ///        caller holds stateMutex_.
    void releaseSlot(int8_t slot);
    /// \brief GATT client state of a connection, or nullptr for no connection.
    GattClientProc* clientProc(uint16_t connHandle) const;
    /// \brief Starts a scan; see startScan() and startBackgroundScan().
    bool beginScan(uint32_t durationMs, bool keepAdvertising, bool background);
    /// \brief Security state of a connection as NimBLE reports it.
    static BleLinkSecurity linkSecurity(uint16_t connHandle);
    /// \brief Whether a value handle belongs to a characteristic registered with READ_ENC.
    static bool requiresSecureLink(uint16_t attrHandle);
    /// \brief Sends a notification or an indication under the subscription rule.
    bool sendValue(uint16_t connHandle, uint16_t attrHandle, const uint8_t* data,
                   uint16_t len, bool indication);
    /// \brief Fails a pairing that waited for the user's answer.
    static void refusePairing(uint16_t connHandle, BlePairingMethod method);
    /// \brief Handle of the connection to a peer identity address, or BLE_HS_CONN_HANDLE_NONE.
    uint16_t connHandleOf(const ble_addr_t& peer) const;
    /// \brief Terminates the connection to a peer identity address, if one exists.
    void disconnectPeer(const ble_addr_t& peer);
    /// \brief Deletes a peer's bond, its resolving-list entry and its link.
    int deleteBond(const ble_addr_t& peer);
    /// \brief Deletes the oldest bond to make room for a new one.
    int evictOldestBond();
    /// \brief Stores a security record of the pairing that completes, or refuses it.
    int storeSecurity(int objType, const ble_store_value_sec& sec);
    /// \brief Whether the host bond store holds a security record of an address.
    static bool isHostBonded(const ble_addr_t& peer);
    /// \brief Whether an address belongs to a client device (setClientDeviceCheck()).
    bool isClientDevice(const ble_addr_t& peer) const;

    /// \brief Sets the stack-wide key distribution: no identity keys while a
    ///        link with a badge pairing is connected. The caller holds stateMutex_.
    void applyKeyDistribution();
    /// \brief Whether a pairing on a connection is refused: another connection
    ///        carries a badge pairing, a central started it outside the host
    ///        pairing mode (setHostPairing()), a peripheral started it on a
    ///        link without initiateSecurity(), or the link admits Passkey Entry
    ///        only and \p method is another one.
    bool hostPairingBlocked(uint16_t connHandle, BlePairingMethod method) const;
    /// \brief Records the user's answer to the pairing on a connection for the bond store.
    void setPairingAccepted(uint16_t connHandle, bool accepted);
    /// \brief Whether an identity address belongs to a known badge or a link
    ///        with a badge pairing.
    static bool isBadgePeer(const ble_addr_t& peer);
    /// \brief Lets a known badge pair again over a link with a badge pairing;
    ///        its stored key stays until the new pairing is committed.
    /// \return false for any other bonded peer, whose pairing request is ignored.
    bool allowKnownBadgeRepairing(uint16_t connHandle, const ble_addr_t& peer);
    /// \brief Reads the persisted known badges into s_knownBadges.
    void loadKnownBadges();
    /// \brief Writes a slot of s_knownBadges to NVS, or erases it when the
    ///        slot holds no committed known badge. The caller holds
    ///        knownBadgeMutex_ and logs a failure after releasing it.
    /// \return ESP_OK, also for a slot below 0, which names none.
    static esp_err_t persistKnownBadge(int slot);

    /// \brief Number of active connections.
    uint8_t connectionCount() const;
    /// \brief Copies the handles of the active connections.
    /// \return Number of handles written to \p out.
    uint8_t activeHandles(uint16_t (&out)[MAX_CONNECTIONS]) const;
    /// \brief Asks NimBLE to terminate every active connection.
    /// \return Number of connections that were active.
    uint8_t terminateAll();
    /// \brief Brings advertising to the wanted state: it runs while BLE is up,
    ///        advertising is wanted, no scan or central connect pauses it and a
    ///        connection slot is free.
    void applyAdvertising();
    /// \brief Restarts running advertising with the current payload, or starts it
    ///        when it should run.
    void refreshAdvertising();
    /// \brief Configures the advertising payload and starts advertising.
    ///        The caller holds stateMutex_.
    void beginAdvertising();

    /// \brief Starts the encryption deadline of a connection slot.
    void armLinkDeadline(uint8_t slot);
    /// \brief Stops the encryption deadline of a connection slot.
    void stopLinkDeadline(uint8_t slot);
    /// \brief esp_timer callback: the encryption deadline of a connection slot expired.
    static void onLinkDeadline(void* arg);
    /// \brief Drops the idle link of a slot if it is still unsecured, no pairing
    ///        waits for the user and no link-in-use callback keeps it;
    ///        otherwise checks it again later.
    void checkLinkDeadline(uint8_t slot);

    /// \brief Performs the actual NimBLE bring-up. Deferred until system ready.
    bool enableNow();
    /// \brief Shuts the NimBLE stack down.
    /// \return false if the stack failed to stop; the service is then in ERROR.
    bool shutDown();

    core::ServiceState state_ = core::ServiceState::UNINITIALIZED;

    // Serializes stack lifecycle transitions (enable/disable and the GATT
    // register/unregister rebuild) across caller tasks. NimBLE host-task
    // callbacks never take it, so holding it across the blocking teardown
    // cannot deadlock against the host task. Recursive: register -> disable ->
    // enable re-enter on the same task.
    SemaphoreHandle_t lifecycleMutex_ = nullptr;

    // Guards the connection, subscription and scan tables and the advertising
    // configuration, and serializes advertising and scan transitions, across
    // the host task, the esp_timer task and caller tasks. Held only briefly and
    // never while a listener runs or across a NimBLE call that can dispatch a
    // GAP or GATT event synchronously. Recursive: the advertising and scan
    // helpers nest, and a log line written under it can reach sendNotification()
    // through the BLE console hook.
    SemaphoreHandle_t stateMutex_ = nullptr;

    bool enabled_ = false;
    bool synced_ = false;
    bool systemReady_ = false;
    bool pendingEnable_ = false;
    bool advertisingWanted_ = true;
    bool scanning_ = false;
    /** \brief The running scan is a background scan that startScan() ends. */
    bool backgroundScan_ = false;
    bool scanPausesAdvertising_ = false;
    /** \brief The pending central connect gives way to connect() and every scan. */
    bool backgroundConnect_ = false;
    std::atomic<uint32_t> connectAttempt_{0};
    /** \brief Advertising pauses while the pending connect() is initiated. */
    bool connectPausesAdvertising_ = true;
    /** \brief FastAdvertisingReason bits that currently apply. */
    uint8_t fastAdvReasons_ = 0;
    uint8_t hostPairingReasons_ = 0;  // HostPairingReason bits, see setHostPairing()
    char deviceName_[32] = "CDC Badge";
    uint8_t ownAddrType_ = BLE_OWN_ADDR_PUBLIC;

    /** \brief Active connection slots. */
    ConnectionState connections_[MAX_CONNECTIONS] = {};
    /** \brief Idle deadline per connection slot (esp_timer task). */
    esp_timer_handle_t linkTimers_[MAX_CONNECTIONS] = {};

    /** \brief Per-connection CCCD subscription table. */
    GattSubscriptions<MAX_SUBSCRIBE_ENTRIES> subscriptions_;

    /** \brief Scan result cache. */
    BleScanResult scanResults_[MAX_SCAN_RESULTS] = {};
    // Per-result flag: name came from a Complete Local Name (0x09). Prevents
    // downgrading it to a Shortened name (0x08) on later advertising events.
    bool scanNameComplete_[MAX_SCAN_RESULTS] = {};
    uint8_t scanResultCount_ = 0;
    /** \brief RSSI history of the tracked address, fed by every scan packet. */
    RssiTrack rssiTrack_;

    /** \brief Advertised service UUID list for scan responses. */
    BleUuid advUuids_[MAX_ADV_UUIDS] = {};
    uint8_t advUuidCount_ = 0;

    /** \brief GAP Appearance advertised in the primary PDU (0 = none). */
    uint16_t appearance_ = 0;

    /** \brief Guards every listener table below. */
    std::mutex listenerMutex_;
    BleListeners<ConnectionCallback, MAX_CONN_CALLBACKS> connCallbacks_{listenerMutex_};
    BleListeners<DisconnectionCallback, MAX_CONN_CALLBACKS> disconnCallbacks_{listenerMutex_};
    BleListeners<NumericComparisonCallback, MAX_CONN_CALLBACKS> numCmpCallbacks_{listenerMutex_};
    BleListeners<ServiceDiscoveryCallback, MAX_CONN_CALLBACKS> svcDiscoveryCallbacks_{listenerMutex_};
    BleListeners<CharacteristicReadCallback, MAX_CONN_CALLBACKS> charReadCallbacks_{listenerMutex_};
    BleListeners<NotificationCallback, MAX_CONN_CALLBACKS> notifyCallbacks_{listenerMutex_};
    BleListeners<WriteCompleteCallback, MAX_CONN_CALLBACKS> writeCompleteCallbacks_{listenerMutex_};
    BleListeners<EncChangeCallback, MAX_CONN_CALLBACKS> encChangeCallbacks_{listenerMutex_};
    BleListeners<LinkInUseCallback, MAX_CONN_CALLBACKS> linkInUseCallbacks_{listenerMutex_};

    /** \brief Single pairing callback handlers. */
    BleListeners<PasskeyCallback, 1> passkeyCb_{listenerMutex_};
    BleListeners<AuthCompleteCallback, 1> authCompleteCb_{listenerMutex_};

    /** \brief Pairing waiting for the user; guarded by pairingMutex_ (host task and UI task). */
    BlePairingRequest pairing_;
    SemaphoreHandle_t pairingMutex_ = nullptr;

    // Guards s_knownBadges and bondGate_ across the NimBLE host task (store callbacks, with
    // the NimBLE host lock held), the main task and caller tasks. A leaf
    // lock: while it is held no NimBLE call is made, no other lock is taken
    // and no log line is written (one can reach sendNotification() through
    // the BLE console hook). NVS writes of the known badges run under it.
    SemaphoreHandle_t knownBadgeMutex_ = nullptr;

    /** \brief Which link may store a bond; by connection slot, guarded by knownBadgeMutex_. */
    BondGate<MAX_CONNECTIONS> bondGate_;

    /** \brief Tells client devices from hosts; set once at boot, before BLE is up. */
    ClientDeviceCheck clientDeviceCheck_;

    // Manufacturer data for advertising
    uint8_t mfgData_[31] = {};
    uint16_t mfgDataLen_ = 0;
    uint16_t mfgCompanyId_ = 0;
    bool mfgDataSet_ = false;

    // Singleton access for callbacks
public:
    static BluetoothController* instance_;
    friend void bleHostTask(void* param);
    friend bool isHostLink(uint16_t connHandle);
    friend int bleGapEventCallback(struct ble_gap_event* event, void* arg);
    friend int bleStoreStatusCallback(struct ble_store_status_event* event, void* arg);
    friend int gattcSvcDiscCb(uint16_t, const struct ble_gatt_error*,
                               const struct ble_gatt_svc*, void*);
    friend int gattcChrDiscCb(uint16_t, const struct ble_gatt_error*,
                               const struct ble_gatt_chr*, void*);
    friend int gattcReadCb(uint16_t, const struct ble_gatt_error*,
                            struct ble_gatt_attr*, void*);
    friend int gattcWriteCb(uint16_t, const struct ble_gatt_error*,
                              struct ble_gatt_attr*, void*);
    friend int gattcDscDiscCb(uint16_t, const struct ble_gatt_error*,
                               uint16_t, const struct ble_gatt_dsc*, void*);
    friend int gattcReadLongCb(uint16_t, const struct ble_gatt_error*,
                                struct ble_gatt_attr*, void*);
};

/**
 * \brief Static controller instance pointer used by C-style NimBLE callbacks.
 */
BluetoothController* BluetoothController::instance_ = nullptr;

/**
 * \brief Publishes BLE_CONNECTED or BLE_DISCONNECTED with the connection
 *        handle as value.
 */
static void publishLinkEvent(cdc::core::EventType type, uint16_t connHandle) {
    if (!cdc::core::EventBus::instance().publish(type, connHandle)) {
        LOG_W(TAG, "Event queue full, link event for handle %d dropped", connHandle);
    }
}

static bool isHostLink(uint16_t connHandle) {
    return BluetoothController::linkSecurity(connHandle).isSecure();
}

/**
 * \brief Global NimBLE GAP event callback dispatcher.
 * \param event Pointer to the GAP event payload from NimBLE.
 * \param arg Optional user argument (unused).
 * \return `0` to indicate the event was handled.
 */
int bleGapEventCallback(struct ble_gap_event* event, void* arg) {
    (void)arg;
    auto* ctrl = BluetoothController::instance_;
    if (!ctrl) return 0;

    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                struct ble_gap_conn_desc desc;
                bool isPeripheral = true;
                if (ble_gap_conn_find(event->connect.conn_handle, &desc) == 0) {
                    isPeripheral = (desc.role == BLE_GAP_ROLE_SLAVE);
                }
                ctrl->onConnect(event->connect.conn_handle, isPeripheral);
            } else {
                ctrl->onConnectFailed(event->connect.status);
            }
            break;

        case BLE_GAP_EVENT_DISCONNECT:
            ctrl->onDisconnect(event->disconnect.conn.conn_handle,
                              event->disconnect.reason);
            break;

        case BLE_GAP_EVENT_CONN_UPDATE:
            LOG_I(TAG, "Connection updated");
            break;

        case BLE_GAP_EVENT_ADV_COMPLETE:
            LOG_D(TAG, "Advertising complete");
            ctrl->onAdvComplete();
            break;

        case BLE_GAP_EVENT_MTU:
            LOG_I(TAG, "MTU updated: handle=%d value=%d",
                  event->mtu.conn_handle, event->mtu.value);
            ctrl->onMtuExchange(event->mtu.conn_handle, event->mtu.value);
            break;

        case BLE_GAP_EVENT_DISC:
            ctrl->onScanResult(&event->disc);
            break;

        case BLE_GAP_EVENT_DISC_COMPLETE:
            LOG_D(TAG, "Scan complete");
            ctrl->onScanComplete();
            break;

        case BLE_GAP_EVENT_PASSKEY_ACTION:
            ctrl->onPasskeyAction(event->passkey.conn_handle,
                                  &event->passkey.params);
            break;

        case BLE_GAP_EVENT_PARING_COMPLETE:
            ctrl->onPairingComplete(event->pairing_complete.conn_handle,
                                    event->pairing_complete.status);
            break;

        case BLE_GAP_EVENT_ENC_CHANGE:
            ctrl->onEncChange(event->enc_change.conn_handle,
                              event->enc_change.status);
            break;

        case BLE_GAP_EVENT_REPEAT_PAIRING: {
            // A known badge that pairs again over a badge pairing link lost
            // its key: the pairing proceeds with a code, and the stored key
            // stays until a transfer over the new one succeeds. A bonded host
            // keeps its bond: pairing it again needs the bond deleted in the
            // Bluetooth menu first.
            const uint16_t conn = event->repeat_pairing.conn_handle;
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(conn, &desc) == 0 &&
                ctrl->allowKnownBadgeRepairing(conn, desc.peer_id_addr)) {
                LOG_I(TAG, "Known badge on handle %d pairs again", conn);
                return BLE_GAP_REPEAT_PAIRING_RETRY;
            }
            LOG_W(TAG, "Pairing request from bonded peer on handle %d ignored", conn);
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }

        case BLE_GAP_EVENT_SUBSCRIBE:
            ctrl->onSubscribe(event);
            break;

        case BLE_GAP_EVENT_NOTIFY_TX:
            // Status 0 reports a transmitted indication; any other status ends it.
            if (event->notify_tx.indication && event->notify_tx.status != 0) {
                ctrl->onIndicationDone(event->notify_tx.conn_handle);
            }
            break;

        case BLE_GAP_EVENT_NOTIFY_RX:
            if (event->notify_rx.om) {
                uint16_t len = OS_MBUF_PKTLEN(event->notify_rx.om);
                if (len > sizeof(s_gattAccessBuf)) len = sizeof(s_gattAccessBuf);
                ble_hs_mbuf_to_flat(event->notify_rx.om, s_gattAccessBuf, len, nullptr);
                ctrl->notifyCallbacks_.notify(event->notify_rx.conn_handle,
                                              event->notify_rx.attr_handle,
                                              s_gattAccessBuf, len);
            }
            break;

        default:
            break;
    }

    return 0;
}

/**
 * \brief NimBLE bond store status callback.
 *
 * A security record that does not fit into the full store evicts the oldest
 * bond; storeSecurity() admits only records of a pairing the user accepted.
 * No other record deletes a bond. Returning 0 makes NimBLE retry the write, so
 * it is returned only after room was made.
 * \param event Store status event.
 * \param arg Optional user argument (unused).
 * \return 0 when the write may proceed, otherwise a NimBLE error code.
 */
int bleStoreStatusCallback(struct ble_store_status_event* event, void* arg) {
    (void)arg;
    auto* ctrl = BluetoothController::instance_;
    if (!ctrl) return BLE_HS_EUNKNOWN;
    if (event->event_code != BLE_STORE_EVENT_OVERFLOW) {
        return 0;  // BLE_STORE_EVENT_FULL: the write that overflows evicts
    }
    switch (event->overflow.obj_type) {
        case BLE_STORE_OBJ_TYPE_OUR_SEC:
        case BLE_STORE_OBJ_TYPE_PEER_SEC:
            return ctrl->evictOldestBond();
        default:
            return BLE_HS_ENOMEM;
    }
}

/** \brief NimBLE store read callback, see BluetoothController::storeRead(). */
static int bleStoreRead(int objType, const union ble_store_key* key, union ble_store_value* value) {
    auto* ctrl = BluetoothController::instance_;
    return ctrl ? ctrl->storeRead(objType, key, value) : ble_store_config_read(objType, key, value);
}

/** \brief NimBLE store write callback, see BluetoothController::storeWrite(). */
static int bleStoreWrite(int objType, const union ble_store_value* value) {
    auto* ctrl = BluetoothController::instance_;
    return ctrl ? ctrl->storeWrite(objType, value) : ble_store_config_write(objType, value);
}

/** \brief NimBLE store delete callback, see BluetoothController::storeDelete(). */
static int bleStoreDelete(int objType, const union ble_store_key* key) {
    auto* ctrl = BluetoothController::instance_;
    return ctrl ? ctrl->storeDelete(objType, key) : ble_store_config_delete(objType, key);
}

/**
 * \brief Called by NimBLE when the host and controller are synchronized.
 * \return void
 */
static void bleSyncCallback() {
    if (BluetoothController::instance_) {
        BluetoothController::instance_->onSync();
    }
}

/**
 * \brief Called when the NimBLE host resets.
 * \param reason Reset reason code provided by NimBLE.
 * \return void
 */
static void bleResetCallback(int reason) {
    LOG_E(TAG, "BLE host reset, reason=%d", reason);
}

/**
 * \brief FreeRTOS task entry that runs the NimBLE host loop.
 * \param param Task parameter (unused).
 * \return void
 */
static void bleHostTask(void* param) {
    (void)param;
    LOG_I(TAG, "NimBLE host task started");
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/**
 * \brief Initializes controller state and releases unused classic BT memory.
 * \return `true` when initialization completed or was already done.
 */
bool BluetoothController::init() {
    if (state_ != core::ServiceState::UNINITIALIZED) {
        return state_ == core::ServiceState::INITIALIZED ||
               state_ == core::ServiceState::STARTED;
    }

    // instance_ is set in the constructor, but reaffirm here in case multiple
    // instances are ever created (only the most recently initialized wins).
    instance_ = this;

    // Release classic BT memory (we only use BLE)
    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT));

    for (uint8_t i = 0; i < MAX_CONNECTIONS; i++) {
        const esp_timer_create_args_t args = {
            .callback = onLinkDeadline,
            .arg = reinterpret_cast<void*>(static_cast<uintptr_t>(i)),
            .dispatch_method = ESP_TIMER_TASK,
            .name = "ble_link",
            .skip_unhandled_events = true,
        };
        esp_err_t err = esp_timer_create(&args, &linkTimers_[i]);
        if (err != ESP_OK) {
            LOG_E(TAG, "Link deadline timer failed: %s", esp_err_to_name(err));
            state_ = core::ServiceState::ERROR;
            return false;
        }
    }

    loadKnownBadges();

    state_ = core::ServiceState::INITIALIZED;
    LOG_I(TAG, "Bluetooth controller initialized");
    return true;
}

/**
 * \brief Transitions the service to started state.
 * \return `true` when the controller is started or already running.
 */
bool BluetoothController::start() {
    if (state_ == core::ServiceState::INITIALIZED ||
        state_ == core::ServiceState::STOPPED) {
        state_ = core::ServiceState::STARTED;
        return true;
    }
    return state_ == core::ServiceState::STARTED;
}

/**
 * \brief Stops the service and disables BLE if currently active.
 */
void BluetoothController::stop() {
    cdc::core::RecursiveMutexGuard guard(lifecycleMutex_);
    if (state_ == core::ServiceState::STARTED && shutDown()) {
        state_ = core::ServiceState::STOPPED;
    }
}

/**
 * \brief Records an enable request, deferring the actual bring-up until the
 *        system signals readiness.
 *
 * During boot this only sets a pending flag so that all GATT services
 * registered while modules initialize commit together in a single NimBLE start
 * (see notifySystemReady()). After readiness it brings the stack up immediately.
 * \return `true` if BLE is enabled or the request was accepted for deferral.
 */
bool BluetoothController::enable() {
    cdc::core::RecursiveMutexGuard guard(lifecycleMutex_);
    if (enabled_) {
        return true;
    }
    if (!systemReady_) {
        pendingEnable_ = true;
        LOG_I(TAG, "BLE enable deferred until system ready");
        return true;
    }
    return enableNow();
}

/**
 * \brief Signals startup completion and performs any deferred BLE bring-up.
 */
void BluetoothController::notifySystemReady() {
    cdc::core::RecursiveMutexGuard guard(lifecycleMutex_);
    systemReady_ = true;
    if (pendingEnable_ && !enabled_) {
        pendingEnable_ = false;
        enableNow();
    }
}

/**
 * \brief Enables NimBLE host stack and starts host task execution.
 * \return `true` if BLE was enabled successfully.
 */
bool BluetoothController::enableNow() {
    cdc::core::RecursiveMutexGuard guard(lifecycleMutex_);
    if (enabled_) {
        return true;
    }

    if (state_ != core::ServiceState::STARTED) {
        LOG_E(TAG, "Cannot enable - service %s",
              state_ == core::ServiceState::ERROR ? "failed, restart the badge" : "not started");
        return false;
    }

    // Initialize NimBLE
    esp_err_t ret = nimble_port_init();
    if (ret != ESP_OK) {
        LOG_E(TAG, "nimble_port_init failed: %d", ret);
        return false;
    }

    // Configure NimBLE host
    ble_hs_cfg.reset_cb = bleResetCallback;
    ble_hs_cfg.sync_cb = bleSyncCallback;
    ble_hs_cfg.gatts_register_cb = nullptr;
    // A full bond store evicts the oldest bond instead of rejecting new pairings.
    ble_hs_cfg.store_status_cb = bleStoreStatusCallback;

    // Security: Display+YesNo for numeric comparison pairing. LE Secure
    // Connections only (CONFIG_BT_NIMBLE_SM_SC_ONLY, no SM_LEGACY).
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_YES_NO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    // Identity keys are off while a badge pairing link is connected.
    ble_hs_cfg.sm_our_key_dist = kHostKeyDist;
    ble_hs_cfg.sm_their_key_dist = kHostKeyDist;

    // Initialize mandatory GAP and GATT services
    ble_svc_gap_init();
    ble_svc_gatt_init();

    // Commit module GATT services registered before BLE was enabled (and restore
    // those from a previous session, since disable() tears down the GATT DB).
    for (int i = 0; i < MAX_REGISTERED_SERVICES; i++) {
        if (!s_services[i].active) continue;
        int grc = ble_gatts_count_cfg(s_services[i].nimbleSvcs);
        if (grc == 0) grc = ble_gatts_add_svcs(s_services[i].nimbleSvcs);
        if (grc != 0) {
            LOG_E(TAG, "Deferred GATT service slot %d commit failed: %d", i, grc);
        } else {
            LOG_I(TAG, "Committed GATT service slot %d", i);
        }
    }

    // Wire up the NVS-backed bond store of the hosts, behind the callbacks
    // that keep known badges apart.
    ble_store_config_init();
    ble_hs_cfg.store_read_cb = bleStoreRead;
    ble_hs_cfg.store_write_cb = bleStoreWrite;
    ble_hs_cfg.store_delete_cb = bleStoreDelete;

    // Set device name
    int nrc = ble_svc_gap_device_name_set(deviceName_);
    if (nrc != 0) {
        LOG_E(TAG, "Setting the GAP device name failed: %d", nrc);
    }

    // Start NimBLE host task
    nimble_port_freertos_init(bleHostTask);

    enabled_ = true;
    LOG_I(TAG, "Bluetooth enabled");
    return true;
}

/**
 * \brief Disables BLE stack and clears runtime connection state.
 */
void BluetoothController::disable() {
    shutDown();
}

bool BluetoothController::shutDown() {
    cdc::core::RecursiveMutexGuard guard(lifecycleMutex_);
    if (!enabled_) {
        return true;
    }

    // Down before teardown: GAP callbacks dispatched while the host task drains
    // gate advertising restarts and link deadlines on these flags.
    enabled_ = false;
    synced_ = false;
    for (uint8_t i = 0; i < MAX_CONNECTIONS; i++) stopLinkDeadline(i);

    // Stop advertising before touching connections so a bonded peer cannot
    // (re)connect into the teardown window.
    ble_gap_adv_stop();

    // A GAP procedure with a duration timer (scan, pending connection) must be
    // cancelled before nimble_port_deinit() releases the event queue its callout
    // is bound to.
    {
        cdc::core::RecursiveMutexGuard state(stateMutex_);
        if (scanning_) {
            ble_gap_disc_cancel();
            scanning_ = false;
            backgroundScan_ = false;
            scanPausesAdvertising_ = false;
        }
        backgroundConnect_ = false;
        ++connectAttempt_;
    }
    ble_gap_conn_cancel();

    // nimble_port_stop() must not run while a connection is live: in the
    // STOPPING state the host deinits the ble_hs_timer callout while queued
    // timer events (e.g. the 30 s SM timer of an encryption re-establishment)
    // still dereference it - LoadProhibited in npl_freertos_callout_is_active.
    // Let an in-flight connect surface in the connection table, then terminate
    // everything and wait until the host task has processed every disconnect.
    vTaskDelay(pdMS_TO_TICKS(kConnectSettleMs));
    uint32_t waited = 0;
    for (;; waited += kDisconnectDrainPollMs) {
        if (terminateAll() == 0) break;
        if (waited >= kDisconnectDrainTimeoutMs) {
            LOG_W(TAG, "Disconnect drain timed out, forcing BLE shutdown");
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(kDisconnectDrainPollMs));
    }

    // Shutdown NimBLE and wait for the host task to actually exit before deinit.
    // A stack that fails to stop or deinit cannot be brought up again until
    // the badge restarts: the service reports ERROR and enable() refuses.
    int rc = nimble_port_stop();
    if (rc != 0) {
        LOG_E(TAG, "nimble_port_stop failed: %d", rc);
        state_ = core::ServiceState::ERROR;
        return false;
    }
    // nimble_port_stop signals the host task; give it time to drain
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_err_t err = nimble_port_deinit();
    if (err != ESP_OK) {
        LOG_E(TAG, "nimble_port_deinit failed: %s", esp_err_to_name(err));
        state_ = core::ServiceState::ERROR;
        return false;
    }

    {
        cdc::core::RecursiveMutexGuard state(stateMutex_);
        for (uint8_t i = 0; i < MAX_CONNECTIONS; i++) connections_[i].active = false;
        subscriptions_.clear();
        cdc::core::MutexGuard badges(knownBadgeMutex_);
        for (uint8_t i = 0; i < MAX_CONNECTIONS; i++) s_knownBadges.unmarkPairing(i);
        bondGate_.clear();
    }

    LOG_I(TAG, "Bluetooth disabled");
    return true;
}

/**
 * \brief Retrieves the local Bluetooth MAC address, least significant byte
 *        first.
 * \param mac Output buffer for 6-byte MAC address.
 * \return `true` if the address was written.
 */
bool BluetoothController::getMacAddress(uint8_t* mac) const {
    if (!mac) return false;

    if (enabled_ && synced_) {
        int rc = ble_hs_id_copy_addr(ownAddrType_, mac, nullptr);
        return rc == 0;
    }

    // The eFuse BT MAC is the public address, most significant byte first.
    esp_err_t err = esp_read_mac(mac, ESP_MAC_BT);
    if (err != ESP_OK) return false;
    std::reverse(mac, mac + BLE_DEV_ADDR_LEN);
    return true;
}

/**
 * \brief Updates the GAP device name used for advertising.
 * \param name New device name string.
 */
void BluetoothController::setDeviceName(const char* name) {
    if (!name) return;

    cdc::core::RecursiveMutexGuard state(stateMutex_);
    strncpy(deviceName_, name, sizeof(deviceName_) - 1);
    deviceName_[sizeof(deviceName_) - 1] = '\0';

    if (enabled_ && synced_) {
        ble_svc_gap_device_name_set(deviceName_);
    }
}

/**
 * \brief Terminates every active connection.
 */
void BluetoothController::disconnect() {
    terminateAll();
}

uint8_t BluetoothController::terminateAll() {
    uint16_t handles[MAX_CONNECTIONS];
    const uint8_t count = activeHandles(handles);
    for (uint8_t i = 0; i < count; i++) {
        int rc = ble_gap_terminate(handles[i], BLE_ERR_REM_USER_CONN_TERM);
        if (rc != 0 && rc != BLE_HS_EALREADY && rc != BLE_HS_ENOTCONN) {
            LOG_W(TAG, "ble_gap_terminate failed: %d", rc);
        }
    }
    return count;
}

uint8_t BluetoothController::activeHandles(uint16_t (&out)[MAX_CONNECTIONS]) const {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    uint8_t count = 0;
    for (uint8_t i = 0; i < MAX_CONNECTIONS; i++) {
        if (connections_[i].active) out[count++] = connections_[i].handle;
    }
    return count;
}

bool BluetoothController::isConnected() const {
    return connectionCount() > 0;
}

uint8_t BluetoothController::connectionCount() const {
    uint16_t handles[MAX_CONNECTIONS];
    return activeHandles(handles);
}

uint16_t BluetoothController::primaryConnHandle() const {
    uint16_t handles[MAX_CONNECTIONS];
    return activeHandles(handles) > 0 ? handles[0] : BLE_HS_CONN_HANDLE_NONE;
}

int8_t BluetoothController::findConnectionSlot(uint16_t handle) const {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    for (int8_t i = 0; i < (int8_t)MAX_CONNECTIONS; i++) {
        if (connections_[i].active && connections_[i].handle == handle) return i;
    }
    return -1;
}

void BluetoothController::clearAllBonds() {
    if (!enabled_) return;
    ble_addr_t peers[MAX_BONDS] = {};
    int numPeers = 0;
    int rc = ble_store_util_bonded_peers(peers, &numPeers, MAX_BONDS);
    if (rc != 0) {
        LOG_E(TAG, "ble_store_util_bonded_peers failed: %d", rc);
    }
    for (int i = 0; i < numPeers; i++) {
        disconnectPeer(peers[i]);
    }
    rc = ble_store_clear();
    if (rc != 0) {
        LOG_E(TAG, "ble_store_clear failed: %d", rc);
    } else {
        LOG_I(TAG, "All bonds cleared");
    }
}

/**
 * \brief Names the link whose keys NimBLE stores next, before it reports the
 *        encryption change; a failed pairing stores none.
 * \param connHandle Connection handle.
 * \param status SMP error code, 0 on success.
 */
void BluetoothController::onPairingComplete(uint16_t connHandle, int status) {
    cdc::core::MutexGuard badges(knownBadgeMutex_);
    if (status != 0) bondGate_.setAccepted(connHandle, false);
    bondGate_.begin(connHandle);
}

void BluetoothController::onEncChange(uint16_t connHandle, int status) {
    {
        cdc::core::MutexGuard guard(pairingMutex_);
        pairing_.end(connHandle);
    }
    // Every encrypted link must be MITM-authenticated (numeric comparison or
    // an authenticated bond). A Just-Works downgrade by a peer claiming no I/O
    // capability is dropped, and so is a link whose bond the store refused;
    // the pairing is reported as failed. The address of such a link is the
    // peer's claim, so no record is deleted for it.
    bool refused;
    bool paired;
    {
        cdc::core::MutexGuard badges(knownBadgeMutex_);
        paired = bondGate_.isAccepted(connHandle);
        refused = bondGate_.end(connHandle);
    }
    if (status == 0) {
        struct ble_gap_conn_desc desc;
        const bool found = ble_gap_conn_find(connHandle, &desc) == 0;
        if (refused || (found && !desc.sec_state.authenticated)) {
            LOG_W(TAG, "Encryption on handle %d rejected: %s", connHandle,
                  refused ? "bond refused" : "unauthenticated");
            ble_gap_terminate(connHandle, BLE_ERR_REM_USER_CONN_TERM);
            status = BLE_HS_EAUTHEN;
        } else if (found && isBadgePeer(desc.peer_id_addr)) {
            cdc::core::MutexGuard badges(knownBadgeMutex_);
            bondGate_.noteBadge(connHandle);
        } else if (paired && found && desc.role == BLE_GAP_ROLE_SLAVE) {
            // The BLE keyboard presents itself until one new host is paired.
            setHostPairing(HOST_PAIRING_HID, false);
        }
    }
    LOG_I(TAG, "Encryption %s on handle %d (status=%d)",
          status == 0 ? "established" : "failed", connHandle, status);
    authCompleteCb_.notify(status == 0);
    encChangeCallbacks_.notify(connHandle, status);
}

void BluetoothController::onMtuExchange(uint16_t connHandle, uint16_t mtu) {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    int8_t slot = findConnectionSlot(connHandle);
    if (slot >= 0) {
        connections_[slot].mtu = mtu;
    }
}

void BluetoothController::onSubscribe(const struct ble_gap_event* event) {
    if (!event) return;
    LOG_I(TAG, "Subscribe: handle=%d attr=%d notify=%d indicate=%d",
          event->subscribe.conn_handle, event->subscribe.attr_handle,
          event->subscribe.cur_notify, event->subscribe.cur_indicate);

    cdc::core::RecursiveMutexGuard state(stateMutex_);
    if (!subscriptions_.update(event->subscribe.conn_handle, event->subscribe.attr_handle,
                               event->subscribe.cur_notify != 0,
                               event->subscribe.cur_indicate != 0)) {
        LOG_W(TAG, "Subscribe table full");
    }
}

/**
 * \brief Reads RSSI for the active connection.
 * \return Current RSSI in dBm, or `0` if unavailable.
 */
int8_t BluetoothController::getRssi() const {
    uint16_t handle = primaryConnHandle();
    if (handle == BLE_HS_CONN_HANDLE_NONE) {
        return 0;
    }

    int8_t rssi = 0;
    int rc = ble_gap_conn_rssi(handle, &rssi);
    return (rc == 0) ? rssi : 0;
}

/**
 * \brief Handles successful connection establishment.
 * \param connHandle Established connection handle.
 */
void BluetoothController::onConnect(uint16_t connHandle, bool isPeripheral) {
    LOG_I(TAG, "Device connected (handle=%d, role=%s)",
          connHandle, isPeripheral ? "peripheral" : "central");
    if (!isPeripheral) {
        cdc::core::RecursiveMutexGuard state(stateMutex_);
        backgroundConnect_ = false;
    }

    // Track in connection table
    {
        cdc::core::RecursiveMutexGuard state(stateMutex_);
        int slot = -1;
        for (int i = 0; i < MAX_CONNECTIONS; i++) {
            if (!connections_[i].active) { slot = i; break; }
        }
        if (slot >= 0) {
            connections_[slot].active = true;
            connections_[slot].handle = connHandle;
            connections_[slot].isPeripheral = isPeripheral;
            connections_[slot].mtu = 23;
            connections_[slot].badgePairing = false;
            connections_[slot].securityRequested = false;
            connections_[slot].passkeyOnly = false;
            connections_[slot].connectedMs = monoMillis();
            connections_[slot].indicationPending = false;
            {
                cdc::core::MutexGuard badges(knownBadgeMutex_);
                bondGate_.open(static_cast<size_t>(slot), connHandle, isPeripheral);
            }
            s_clientProcs[slot] = GattClientProc();
            if (isPeripheral) {
                armLinkDeadline(static_cast<uint8_t>(slot));
            }
        } else {
            LOG_W(TAG, "Connection table full, dropping handle %d", connHandle);
            ble_gap_terminate(connHandle, BLE_ERR_REM_USER_CONN_TERM);
        }
    }

    // As central, negotiate a larger ATT MTU up front. Service/characteristic
    // discovery that follows gives it time to complete before the first write,
    // so offers (which carry the sender name) and data chunks are not capped at
    // the 23-byte default.
    if (!isPeripheral) {
        ble_gattc_exchange_mtu(connHandle, nullptr, nullptr);
    }

    connCallbacks_.notify(connHandle);
    publishLinkEvent(cdc::core::EventType::BLE_CONNECTED, connHandle);

    // Keep advertising while a connection slot is free.
    applyAdvertising();
}

/**
 * \brief Handles a central connection attempt that failed or was cancelled.
 * \param status NimBLE status code.
 */
void BluetoothController::onConnectFailed(int status) {
    LOG_W(TAG, "Connection failed, status=%d", status);
    ++connectAttempt_;
    {
        cdc::core::RecursiveMutexGuard state(stateMutex_);
        backgroundConnect_ = false;
    }
    applyAdvertising();
}

/**
 * \brief Handles disconnect events and restarts advertising.
 * \param connHandle Disconnected handle.
 * \param reason NimBLE disconnect reason code.
 */
void BluetoothController::onDisconnect(uint16_t connHandle, int reason) {
    LOG_I(TAG, "Device disconnected (handle=%d reason=%d)", connHandle, reason);

    {
        cdc::core::RecursiveMutexGuard state(stateMutex_);
        int8_t slot = findConnectionSlot(connHandle);
        if (slot >= 0) releaseSlot(slot);
        subscriptions_.dropConnection(connHandle);
    }
    {
        cdc::core::MutexGuard guard(pairingMutex_);
        pairing_.end(connHandle);
    }

    disconnCallbacks_.notify(connHandle, reason);
    publishLinkEvent(cdc::core::EventType::BLE_DISCONNECTED, connHandle);

    applyAdvertising();
}

void BluetoothController::releaseSlot(int8_t slot) {
    ConnectionState& conn = connections_[slot];
    stopLinkDeadline(static_cast<uint8_t>(slot));
    conn.active = false;
    {
        cdc::core::MutexGuard badges(knownBadgeMutex_);
        bondGate_.close(static_cast<size_t>(slot));
    }
    if (conn.badgePairing) {
        conn.badgePairing = false;
        bool dropped;
        {
            cdc::core::MutexGuard badges(knownBadgeMutex_);
            dropped = s_knownBadges.unmarkPairing(static_cast<size_t>(slot));
        }
        if (dropped) {
            LOG_I(TAG, "Badge pairing on handle %d ended without a transfer", conn.handle);
        }
    }
    applyKeyDistribution();
}

/**
 * \brief Starts the encryption deadline of a connection slot.
 * \param slot Connection slot index.
 */
void BluetoothController::armLinkDeadline(uint8_t slot) {
    stopLinkDeadline(slot);
    esp_err_t err = esp_timer_start_once(linkTimers_[slot], kUnencryptedLinkTimeoutUs);
    if (err != ESP_OK) {
        LOG_E(TAG, "Link deadline start failed: %s", esp_err_to_name(err));
    }
}

/**
 * \brief Stops the encryption deadline of a connection slot.
 * \param slot Connection slot index.
 */
void BluetoothController::stopLinkDeadline(uint8_t slot) {
    esp_err_t err = esp_timer_stop(linkTimers_[slot]);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {  // INVALID_STATE: not running
        LOG_E(TAG, "Link deadline stop failed: %s", esp_err_to_name(err));
    }
}

/**
 * \brief esp_timer callback of the encryption deadline.
 * \param arg Connection slot index.
 */
void BluetoothController::onLinkDeadline(void* arg) {
    if (instance_) {
        instance_->checkLinkDeadline(static_cast<uint8_t>(reinterpret_cast<uintptr_t>(arg)));
    }
}

/**
 * \brief Drops a peripheral link that is still unencrypted, or encrypted
 *        without authentication, when its idle deadline expires, unless a
 *        pairing on it waits for the user or a link-in-use callback keeps it.
 * \param slot Connection slot index.
 */
void BluetoothController::checkLinkDeadline(uint8_t slot) {
    uint16_t connHandle;
    {
        // A running timer was re-armed for new activity or a new link after
        // this expiry was dispatched.
        cdc::core::RecursiveMutexGuard state(stateMutex_);
        const ConnectionState& conn = connections_[slot];
        if (!enabled_ || !conn.active || !conn.isPeripheral ||
            esp_timer_is_active(linkTimers_[slot])) {
            return;
        }
        connHandle = conn.handle;
    }
    const BleLinkSecurity sec = linkSecurity(connHandle);
    if (sec.encrypted && sec.authenticated) return;
    bool keep;
    {
        cdc::core::MutexGuard guard(pairingMutex_);
        keep = pairing_.waitsOn(connHandle);
    }
    keep = keep || linkInUseCallbacks_.anyTrue(connHandle);
    if (keep) {
        cdc::core::RecursiveMutexGuard state(stateMutex_);
        if (findConnectionSlot(connHandle) == static_cast<int8_t>(slot)) {
            armLinkDeadline(slot);
        }
        return;
    }
    LOG_W(TAG, "Unsecured link on handle %d dropped", connHandle);
    int rc = ble_gap_terminate(connHandle, BLE_ERR_REM_USER_CONN_TERM);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        LOG_W(TAG, "ble_gap_terminate failed: %d", rc);
    }
}

/**
 * \brief Finalizes BLE sync state and starts advertising.
 */
void BluetoothController::onSync() {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    synced_ = true;

    // Determine best address type
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        LOG_E(TAG, "Failed to ensure address: %d", rc);
        return;
    }

    rc = ble_hs_id_infer_auto(0, &ownAddrType_);
    if (rc != 0) {
        LOG_E(TAG, "Failed to infer address type: %d", rc);
        ownAddrType_ = BLE_OWN_ADDR_PUBLIC;
    }

    uint8_t addr[6];
    ble_hs_id_copy_addr(ownAddrType_, addr, nullptr);
    LOG_I(TAG, "BLE synced, addr=%02X:%02X:%02X:%02X:%02X:%02X",
             addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);

    applyAdvertising();
}

/**
 * \brief Advertising lifecycle and payload configuration.
 *
 * Advertising is a wanted state: startAdvertising() and stopAdvertising() set
 * it, applyAdvertising() establishes it after every GAP event and API call that
 * can change it.
 */

/**
 * \brief Wants advertising and (re)starts it with the configured UUIDs and
 *        manufacturer payload.
 */
void BluetoothController::startAdvertising() {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    advertisingWanted_ = true;
    refreshAdvertising();
}

void BluetoothController::applyAdvertising() {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    if (!enabled_ || !synced_) return;
    const bool run = advertisingWanted_ && !scanPausesAdvertising_ &&
                     !(ble_gap_conn_active() && connectPausesAdvertising_) &&
                     connectionCount() < MAX_CONNECTIONS;
    const bool active = ble_gap_adv_active() != 0;
    if (run && !active) {
        beginAdvertising();
    } else if (!run && active) {
        int rc = ble_gap_adv_stop();
        if (rc != 0) {
            LOG_W(TAG, "Stopping advertising failed: %d", rc);
        } else {
            LOG_I(TAG, "Advertising stopped");
        }
    }
}

void BluetoothController::refreshAdvertising() {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    if (!enabled_ || !synced_) return;
    if (ble_gap_adv_active()) {
        ble_gap_adv_stop();
    }
    applyAdvertising();
}

void BluetoothController::beginAdvertising() {
    struct ble_gap_adv_params advParams = {};
    advParams.conn_mode = BLE_GAP_CONN_MODE_UND;
    advParams.disc_mode = BLE_GAP_DISC_MODE_GEN;
    advParams.itvl_min = fastAdvReasons_ ? BLE_GAP_ADV_FAST_INTERVAL1_MIN : kSlowAdvIntervalMin;
    advParams.itvl_max = fastAdvReasons_ ? BLE_GAP_ADV_FAST_INTERVAL1_MAX : kSlowAdvIntervalMax;

    // Split advertised UUIDs by width. Both 16-bit (e.g. HID 0x1812) and 128-bit
    // service UUIDs go into the primary PDU when they fit, so HOGP hosts recognize
    // the device and UUID-filtering scanners (which read only the primary payload)
    // match it. Overflowing fields spill into the scan response below.
    ble_uuid16_t uuid16s[MAX_ADV_UUIDS];
    ble_uuid128_t uuid128s[MAX_ADV_UUIDS];
    uint8_t num16 = 0, num128 = 0;
    for (uint8_t i = 0; i < advUuidCount_; i++) {
        if (advUuids_[i].type == BleUuid::UUID_16 && num16 < MAX_ADV_UUIDS) {
            uuid16s[num16].u.type = BLE_UUID_TYPE_16;
            uuid16s[num16].value = advUuids_[i].u16;
            num16++;
        } else if (advUuids_[i].type == BleUuid::UUID_128 && num128 < MAX_ADV_UUIDS) {
            uuid128s[num128].u.type = BLE_UUID_TYPE_128;
            memcpy(uuid128s[num128].value, advUuids_[i].u128, 16);
            num128++;
        }
    }

    // Primary advertising data: flags + appearance + 16-bit + 128-bit UUIDs + name.
    struct ble_hs_adv_fields fields = {};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.tx_pwr_lvl_is_present = 1;
    fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
    if (appearance_ != 0) {
        fields.appearance = appearance_;
        fields.appearance_is_present = 1;
    }
    if (num16 > 0) {
        fields.uuids16 = uuid16s;
        fields.num_uuids16 = num16;
        fields.uuids16_is_complete = 1;
    }
    if (num128 > 0) {
        fields.uuids128 = uuid128s;
        fields.num_uuids128 = num128;
        fields.uuids128_is_complete = 1;
    }
    fields.name = (uint8_t*)deviceName_;
    fields.name_len = strlen(deviceName_);
    fields.name_is_complete = 1;

    // The 31-byte primary PDU can overflow. Spill into the scan response in order
    // of decreasing importance: first the name (an active scanner fetches it from
    // the scan response anyway), then the 128-bit service UUIDs from the last
    // registered one, so the primary PDU keeps as many leading UUIDs as fit.
    bool nameInScanRsp = false;
    uint8_t primary128 = num128;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc == BLE_HS_EMSGSIZE) {
        fields.name = nullptr;
        fields.name_len = 0;
        fields.name_is_complete = 0;
        nameInScanRsp = true;
        rc = ble_gap_adv_set_fields(&fields);
    }
    while (rc == BLE_HS_EMSGSIZE && primary128 > 0) {
        primary128--;
        fields.uuids128 = primary128 > 0 ? uuid128s : nullptr;
        fields.num_uuids128 = primary128;
        fields.uuids128_is_complete = 0;
        rc = ble_gap_adv_set_fields(&fields);
    }
    if (rc != 0) {
        LOG_E(TAG, "Failed to set adv fields: %d", rc);
        return;
    }
    const uint8_t rsp128 = num128 - primary128;

    // Scan response carries whatever did not fit into the primary PDU plus
    // manufacturer data.
    if (nameInScanRsp || rsp128 > 0 || mfgDataSet_) {
        struct ble_hs_adv_fields rsp = {};

        if (nameInScanRsp) {
            rsp.name = (uint8_t*)deviceName_;
            rsp.name_len = strlen(deviceName_);
            rsp.name_is_complete = 1;
        }
        if (rsp128 > 0) {
            rsp.uuids128 = uuid128s + primary128;
            rsp.num_uuids128 = rsp128;
            rsp.uuids128_is_complete = primary128 == 0 ? 1 : 0;
        }

        // Manufacturer-specific data (company ID + payload)
        uint8_t mfgAdvBuf[33];
        if (mfgDataSet_) {
            mfgAdvBuf[0] = mfgCompanyId_ & 0xFF;
            mfgAdvBuf[1] = (mfgCompanyId_ >> 8) & 0xFF;
            memcpy(mfgAdvBuf + 2, mfgData_, mfgDataLen_);
            rsp.mfg_data = mfgAdvBuf;
            rsp.mfg_data_len = mfgDataLen_ + 2;
        }

        rc = ble_gap_adv_rsp_set_fields(&rsp);
        if (rc == BLE_HS_EMSGSIZE && rsp128 > 0) {
            LOG_W(TAG, "%u service UUIDs do not fit, not advertised", static_cast<unsigned>(rsp128));
            rsp.uuids128 = nullptr;
            rsp.num_uuids128 = 0;
            rsp.uuids128_is_complete = 0;
            rc = ble_gap_adv_rsp_set_fields(&rsp);
        }
        if (rc != 0) {
            LOG_W(TAG, "Failed to set scan response: %d (continuing without)", rc);
        }
    }

    rc = ble_gap_adv_start(ownAddrType_, nullptr, BLE_HS_FOREVER,
                           &advParams, bleGapEventCallback, nullptr);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        LOG_E(TAG, "Failed to start advertising: %d", rc);
        return;
    }

    LOG_I(TAG, "Advertising started (%d service UUIDs)", advUuidCount_);
}

/**
 * \brief Sets or clears one fast advertising reason; when the interval class
 *        changes, running advertising restarts with the new interval.
 */
void BluetoothController::setFastAdvertising(uint8_t reason, bool on) {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    const uint8_t reasons = on ? (fastAdvReasons_ | reason) : (fastAdvReasons_ & ~reason);
    const bool classChanged = (reasons != 0) != (fastAdvReasons_ != 0);
    fastAdvReasons_ = reasons;
    if (classChanged && enabled_ && synced_ && ble_gap_adv_active()) refreshAdvertising();
}

/**
 * \brief Stops BLE advertising and keeps it off until startAdvertising().
 */
void BluetoothController::stopAdvertising() {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    advertisingWanted_ = false;
    applyAdvertising();
}

/**
 * \brief Restores advertising after it ended without a connection, for
 *        example when NimBLE paused it to change the resolving list.
 */
void BluetoothController::onAdvComplete() {
    applyAdvertising();
}

/**
 * \brief Sets the advertised GAP Appearance and refreshes advertising if active.
 * \param appearance Appearance value, or 0 to advertise none.
 */
void BluetoothController::setAppearance(uint16_t appearance) {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    if (appearance_ == appearance) return;
    appearance_ = appearance;
    refreshAdvertising();
}

/**
 * \brief Scanning lifecycle and discovery result caching.
 */

/**
 * \brief Starts an active BLE scan for the requested duration; a running
 *        background scan ends first.
 * \param durationMs Scan duration in milliseconds.
 * \return `true` if scan start succeeded.
 */
bool BluetoothController::startScan(uint32_t durationMs, bool keepAdvertising) {
    if (!yieldBackgroundConnect()) return false;
    return beginScan(durationMs, keepAdvertising, false);
}

/**
 * \brief Starts an active BLE scan that keeps advertising and gives way to
 *        startScan().
 * \param durationMs Scan duration in milliseconds, greater than 0.
 * \return `true` if scan start succeeded.
 */
bool BluetoothController::startBackgroundScan(uint32_t durationMs) {
    if (durationMs == 0) return false;
    if (!yieldBackgroundConnect()) return false;
    return beginScan(durationMs, true, true);
}

/**
 * \brief Starts an active BLE scan.
 * \param durationMs Scan duration in milliseconds, 0 until stopScan().
 * \param keepAdvertising Advertising keeps running during the scan.
 * \param background The scan gives way to a later foreground scan.
 * \return `true` if scan start succeeded.
 */
bool BluetoothController::beginScan(uint32_t durationMs, bool keepAdvertising, bool background) {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    if (!enabled_ || !synced_) return false;
    if (scanning_) {
        if (background || !backgroundScan_) return false;
        const int rc = ble_gap_disc_cancel();
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            LOG_W(TAG, "ble_gap_disc_cancel failed: %d", rc);
            return false;
        }
        scanning_ = false;
        backgroundScan_ = false;
        LOG_I(TAG, "Background scan ended for a foreground scan");
    }

    // ESP32-S3 NimBLE supports Peripheral + Observer multi-role, so advertising
    // and scanning can run concurrently. keepAdvertising leaves the beacon up so
    // two scanning badges still see each other; otherwise advertising pauses
    // until the scan ends.
    scanPausesAdvertising_ = !keepAdvertising;
    applyAdvertising();

    // Clear previous results
    scanResultCount_ = 0;
    memset(scanResults_, 0, sizeof(scanResults_));
    memset(scanNameComplete_, 0, sizeof(scanNameComplete_));

    struct ble_gap_disc_params discParams = {};
    discParams.filter_duplicates = 0;  // Allow duplicates to get scan responses with names
    discParams.passive = 0;  // Active scan to get names
    discParams.itvl = 0;     // Use defaults
    discParams.window = 0;
    discParams.filter_policy = 0;
    discParams.limited = 0;

    // durationMs 0 means scan continuously until stopScan().
    int32_t duration = (durationMs == 0) ? BLE_HS_FOREVER
                                         : static_cast<int32_t>(durationMs);
    int rc = ble_gap_disc(ownAddrType_, duration, &discParams,
                          bleGapEventCallback, nullptr);
    if (rc != 0) {
        LOG_E(TAG, "Failed to start scan: %d", rc);
        scanPausesAdvertising_ = false;
        applyAdvertising();
        return false;
    }

    // onScanComplete() waits for stateMutex_, so it sees the scan as running.
    scanning_ = true;
    backgroundScan_ = background;
    LOG_I(TAG, "Scan started (%lu ms%s%s)", (unsigned long)durationMs,
          keepAdvertising ? ", adv kept" : "", background ? ", background" : "");
    return true;
}

/**
 * \brief Cancels an ongoing BLE scan.
 */
void BluetoothController::stopScan() {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    if (!scanning_) return;

    int rc = ble_gap_disc_cancel();
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        LOG_W(TAG, "ble_gap_disc_cancel failed: %d", rc);
    }
    scanning_ = false;
    backgroundScan_ = false;
    scanPausesAdvertising_ = false;
    LOG_I(TAG, "Scan stopped");
    applyAdvertising();
}

/**
 * \brief Cancels the running scan only if it is a background scan.
 */
void BluetoothController::stopBackgroundScan() {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    if (backgroundScan_) stopScan();
}

/**
 * \brief Records the advertising data of an advertising PDU in \p result; a
 *        scan response leaves it, since it carries other AD structures.
 */
static void storeAdvData(BleScanResult& result, const ble_gap_disc_desc* disc) {
    if (disc->event_type == BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP) return;
    result.advDataLen = (disc->length_data <= sizeof(result.advData))
                         ? disc->length_data : sizeof(result.advData);
    memcpy(result.advData, disc->data, result.advDataLen);
}

/**
 * \brief Fills a scan-result slot from a discovery descriptor.
 *
 * Stores MAC/address-type/RSSI, the time and the advertising data, then sets
 * the name from the payload, falling back to the formatted MAC when no name
 * is advertised. \p outNameComplete reports whether the stored name came from
 * a Complete Local Name (0x09) so callers can avoid downgrading it.
 */
static void fillScanResult(BleScanResult& result, const ble_gap_disc_desc* disc,
                           bool* outNameComplete) {
    memcpy(result.mac, disc->addr.val, 6);
    result.addrType = disc->addr.type;
    result.rssi = disc->rssi;
    result.lastSeenMs = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    result.name[0] = '\0';
    result.advDataLen = 0;
    storeAdvData(result, disc);

    bool isComplete = false;
    BleAdvParser::findName(disc->data, disc->length_data, result.name, sizeof(result.name),
                           &isComplete);
    const bool haveName = (result.name[0] != '\0');
    if (outNameComplete) *outNameComplete = haveName && isComplete;
    if (!haveName) {
        snprintf(result.name, sizeof(result.name), "%02X:%02X:%02X:%02X:%02X:%02X",
                 result.mac[5], result.mac[4], result.mac[3],
                 result.mac[2], result.mac[1], result.mac[0]);
    }
}

void BluetoothController::onScanResult(const ble_gap_disc_desc* disc) {
    if (!disc) return;
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    rssiTrack_.record(disc->addr.val, disc->rssi, monoMillis());

    // Update an existing entry (same MAC): signal, time and advertising data
    // follow the latest packet. Scan responses often carry the name.
    for (uint8_t i = 0; i < scanResultCount_; i++) {
        if (memcmp(scanResults_[i].mac, disc->addr.val, 6) == 0) {
            scanResults_[i].rssi = disc->rssi;
            scanResults_[i].lastSeenMs = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            storeAdvData(scanResults_[i], disc);
            // Replace the name only with a non-empty one, and never downgrade a
            // Complete Local Name (0x09) to a Shortened one (0x08): devices that
            // advertise a short name in the primary PDU and the full name in the
            // scan response would otherwise flip-flop every interval.
            char parsedName[32];
            bool isComplete = false;
            if (BleAdvParser::findName(disc->data, disc->length_data, parsedName,
                                       sizeof(parsedName), &isComplete) &&
                parsedName[0] != '\0' &&
                (isComplete || !scanNameComplete_[i]) &&
                strcmp(parsedName, scanResults_[i].name) != 0) {
                strncpy(scanResults_[i].name, parsedName, sizeof(scanResults_[i].name) - 1);
                scanResults_[i].name[sizeof(scanResults_[i].name) - 1] = '\0';
                scanNameComplete_[i] = isComplete;
                LOG_D(TAG, "Name updated: %s (evt=0x%02X)", parsedName, disc->event_type);
            }
            return;
        }
    }

    // New device. Append while there is room; once full, keep the strongest by
    // replacing the weakest entry only when the newcomer has a higher RSSI.
    uint8_t slot;
    if (scanResultCount_ < MAX_SCAN_RESULTS) {
        slot = scanResultCount_++;
    } else {
        uint8_t weakest = 0;
        for (uint8_t i = 1; i < scanResultCount_; i++) {
            if (scanResults_[i].rssi < scanResults_[weakest].rssi) weakest = i;
        }
        if (disc->rssi <= scanResults_[weakest].rssi) return;
        slot = weakest;
    }

    bool nameComplete = false;
    fillScanResult(scanResults_[slot], disc, &nameComplete);
    scanNameComplete_[slot] = nameComplete;
    LOG_D(TAG, "Found: %s (RSSI %d) evt=0x%02X dlen=%d",
          scanResults_[slot].name, scanResults_[slot].rssi,
          disc->event_type, disc->length_data);
}

/**
 * \brief Finalizes scanning state and restores prior advertising mode.
 */
void BluetoothController::onScanComplete() {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    scanning_ = false;
    backgroundScan_ = false;
    scanPausesAdvertising_ = false;
    LOG_I(TAG, "Scan complete, found %d devices", scanResultCount_);
    applyAdvertising();
}

/**
 * \brief Copies cached scan results to caller-provided storage.
 * \param results Output array for scan results.
 * \param maxResults Maximum number of entries to copy.
 * \return Number of copied scan results.
 */
uint8_t BluetoothController::getScanResults(BleScanResult* results, uint8_t maxResults) {
    if (!results || maxResults == 0) return 0;

    cdc::core::RecursiveMutexGuard state(stateMutex_);
    uint8_t count = (scanResultCount_ < maxResults) ? scanResultCount_ : maxResults;
    memcpy(results, scanResults_, count * sizeof(BleScanResult));
    return count;
}

/**
 * \brief Tracks the RSSI of \p addr; drops the samples of the previous address.
 */
void BluetoothController::trackStart(const uint8_t addr[6]) {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    rssiTrack_.start(addr);
}

/**
 * \brief Ends RSSI tracking and drops the recorded samples.
 */
void BluetoothController::trackStop() {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    rssiTrack_.stop();
}

/**
 * \brief Moves up to \p maxCount recorded samples to \p out, oldest first.
 * \return Number of samples written.
 */
size_t BluetoothController::trackTake(RssiSample* out, size_t maxCount) {
    if (!out || maxCount == 0) return 0;
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    return rssiTrack_.take(out, maxCount, monoMillis());
}

/**
 * \brief Dynamic GATT server registration and notification helpers.
 */

/**
 * \brief Registers a module-provided GATT service with NimBLE.
 * \param service High-level service definition.
 * \return `true` if registration succeeded.
 */
bool BluetoothController::registerGattService(const GattServiceDef& service,
                                              bool pluginReserved) {
    cdc::core::RecursiveMutexGuard guard(lifecycleMutex_);
    // Reuse the slot already holding this service UUID (idempotent re-register),
    // otherwise take a free slot. Registration is allowed while BLE is disabled:
    // the slot is stored and committed to NimBLE later from enable().
    // System modules draw from slots [0, PLUGIN_SERVICE_SLOT); a plugin service
    // always takes the reserved PLUGIN_SERVICE_SLOT and replaces the one there,
    // so neither can starve the other.
    int slot = pluginReserved ? PLUGIN_SERVICE_SLOT : -1;
    if (!pluginReserved) {
        ble_uuid_any_t wantUuid;
        convertUuid(service.uuid, wantUuid);
        for (int i = 0; i < PLUGIN_SERVICE_SLOT; i++) {
            if (s_services[i].active && ble_uuid_cmp(&s_services[i].svcUuid.u, &wantUuid.u) == 0) {
                slot = i; break;
            }
        }
        for (int i = 0; slot < 0 && i < PLUGIN_SERVICE_SLOT; i++) {
            if (!s_services[i].active) slot = i;
        }
    }
    if (slot < 0) {
        LOG_E(TAG, "No free GATT service slots (max %d)", MAX_REGISTERED_SERVICES);
        return false;
    }

    // NimBLE reads a committed slot while the stack runs: the slot changes only
    // while the stack is down, and the stack comes back up to commit it.
    const bool restart = enabled_;
    if (restart && !shutDown()) {
        LOG_E(TAG, "GATT service register: BLE shutdown failed (slot %d)", slot);
        return false;
    }

    auto& s = s_services[slot];
    resetService(s);

    // Convert service UUID
    convertUuid(service.uuid, s.svcUuid);

    // Convert characteristics
    uint8_t numChars = std::min(service.numCharacteristics, (uint8_t)MAX_CHARS_PER_SERVICE);
    s.numChars = numChars;

    for (uint8_t i = 0; i < numChars; i++) {
        const auto& src = service.characteristics[i];
        auto& dst = s.nimbleChars[i];

        convertUuid(src.uuid, s.charUuids[i]);

        dst.uuid = &s.charUuids[i].u;
        dst.access_cb = gattServiceAccessCb;
        dst.arg = &s;
        dst.descriptors = nullptr;
        dst.flags = mapProperties(src.properties, src.permissions);
        dst.min_key_size = 0;
        dst.val_handle = src.valueHandle;

        // Build per-characteristic descriptor list (e.g. HID Report Reference).
        uint8_t numDsc = src.numDescriptors;
        if (numDsc > MAX_DESCRIPTORS_PER_CHAR) numDsc = MAX_DESCRIPTORS_PER_CHAR;
        for (uint8_t d = 0; d < numDsc; d++) {
            const GattDescriptor& gd = src.descriptors[d];
            uint16_t uuid16 = 0;
            switch (gd.kind) {
                case GattDescriptorKind::REPORT_REFERENCE: uuid16 = 0x2908; break;
                default: uuid16 = 0; break;
            }
            if (uuid16 == 0) continue;

            s.dscUuids[i][d].u.type = BLE_UUID_TYPE_16;
            s.dscUuids[i][d].u16.u.type = BLE_UUID_TYPE_16;
            s.dscUuids[i][d].u16.value = uuid16;

            // Pack as [len][bytes]
            uint8_t copyLen = (gd.dataLen <= 4) ? gd.dataLen : 4;
            s.dscPacked[i][d][0] = copyLen;
            memcpy(&s.dscPacked[i][d][1], gd.data, copyLen);

            s.dscDefs[i][d].uuid = &s.dscUuids[i][d].u;
            s.dscDefs[i][d].att_flags = BLE_ATT_F_READ;
            s.dscDefs[i][d].min_key_size = 0;
            s.dscDefs[i][d].access_cb = gattStaticDescriptorAccessCb;
            s.dscDefs[i][d].arg = s.dscPacked[i][d];
        }
        if (numDsc > 0) {
            // Terminator descriptor
            memset(&s.dscDefs[i][numDsc], 0, sizeof(ble_gatt_dsc_def));
            dst.descriptors = s.dscDefs[i];
        }

        s.writeCallbacks[i] = src.onWrite;
        s.readCallbacks[i] = src.onRead;
        s.hostOnly[i] = (src.permissions & GattPerm::HOST_ONLY) != 0;
    }

    // Terminator
    memset(&s.nimbleChars[numChars], 0, sizeof(ble_gatt_chr_def));

    // Build NimBLE service definition
    s.nimbleSvcs[0].type = BLE_GATT_SVC_TYPE_PRIMARY;
    s.nimbleSvcs[0].uuid = &s.svcUuid.u;
    s.nimbleSvcs[0].includes = nullptr;
    s.nimbleSvcs[0].characteristics = s.nimbleChars;
    memset(&s.nimbleSvcs[1], 0, sizeof(ble_gatt_svc_def));

    // Commit the slot; enable() (re)adds every active service through the one
    // correct init path.
    s.active = true;

    // BLE not enabled yet: enable() commits this slot later.
    if (!restart) {
        LOG_I(TAG, "GATT service stored, deferred until BLE enable (slot %d)", slot);
        return true;
    }

    // BLE was running: NimBLE cannot add a service to a started GATT server in
    // place (ble_svc_gap_init is not re-entrant and asserts on a second call),
    // so the whole stack is rebuilt. This drops any active BLE connection.
    if (!enable()) {
        s.active = false;
        LOG_E(TAG, "GATT service register: BLE restart failed (slot %d)", slot);
        return false;
    }
    LOG_I(TAG, "GATT service registered via BLE restart (slot %d, %d chars)", slot, numChars);
    return true;
}

bool BluetoothController::unregisterGattService(const BleUuid& serviceUuid) {
    cdc::core::RecursiveMutexGuard guard(lifecycleMutex_);
    ble_uuid_any_t wantUuid;
    convertUuid(serviceUuid, wantUuid);
    int slot = -1;
    for (int i = 0; i < MAX_REGISTERED_SERVICES; i++) {
        if (s_services[i].active && ble_uuid_cmp(&s_services[i].svcUuid.u, &wantUuid.u) == 0) {
            slot = i; break;
        }
    }
    if (slot < 0) return false;

    // NimBLE reads a committed slot while the stack runs: the slot is cleared
    // only while the stack is down.
    const bool restart = enabled_;
    if (restart && !shutDown()) {
        LOG_E(TAG, "GATT service unregister: BLE shutdown failed (slot %d)", slot);
        return false;
    }
    resetService(s_services[slot]);

    // While disabled there is no live GATT DB to rebuild; the slot is simply
    // dropped before the next enable() commits the remaining services.
    if (!restart) {
        LOG_I(TAG, "GATT service unregistered (slot %d, deferred)", slot);
        return true;
    }

    // Rebuild the live GATT DB (an in-place ble_gatts_reset + ble_svc_gap_init
    // re-init asserts in NimBLE). This drops any active BLE connection.
    if (!enable()) {
        LOG_E(TAG, "GATT service unregister: BLE restart failed (slot %d)", slot);
        return false;
    }
    LOG_I(TAG, "GATT service unregistered via BLE restart (slot %d)", slot);
    return true;
}

BleLinkSecurity BluetoothController::linkSecurity(uint16_t connHandle) {
    BleLinkSecurity sec;
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(connHandle, &desc) == 0) {
        sec.encrypted = desc.sec_state.encrypted;
        sec.authenticated = desc.sec_state.authenticated;
        // Only a central that connected to the badge is a host: the bond of a
        // known badge and of a client device does not count, whatever the
        // role of this link.
        sec.bonded = desc.sec_state.bonded && desc.role == BLE_GAP_ROLE_SLAVE &&
                     !isBadgePeer(desc.peer_id_addr) && instance_ &&
                     !instance_->isClientDevice(desc.peer_id_addr);
        if (sec.bonded) {
            cdc::core::MutexGuard badges(instance_->knownBadgeMutex_);
            sec.bonded = instance_->bondGate_.mayBeHost(connHandle);
        }
    }
    return sec;
}

bool BluetoothController::requiresSecureLink(uint16_t attrHandle) {
    for (const auto& svc : s_services) {
        if (!svc.active) continue;
        for (uint8_t i = 0; i < svc.numChars; i++) {
            const auto& chr = svc.nimbleChars[i];
            if (chr.val_handle && *chr.val_handle == attrHandle) {
                return (chr.flags & BLE_GATT_CHR_F_READ_ENC) != 0;
            }
        }
    }
    return false;
}

uint16_t BluetoothController::getSecureSubscriber(uint16_t attrHandle) const {
    if (!enabled_) return BLE_HS_CONN_HANDLE_NONE;
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    return subscriptions_.secureSubscriber(attrHandle, linkSecurity);
}

bool BluetoothController::isSecureSubscriber(uint16_t connHandle, uint16_t attrHandle) const {
    if (!enabled_) return false;
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    return subscriptions_.mayNotify(connHandle, attrHandle, true, linkSecurity);
}

void BluetoothController::onIndicationDone(uint16_t connHandle) {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    int8_t slot = findConnectionSlot(connHandle);
    if (slot >= 0) connections_[slot].indicationPending = false;
}

/**
 * \brief Sends a GATT notification to a connected peer.
 *
 * A connection receives it only with notifications enabled in its CCCD. For a
 * characteristic registered with `GattPerm::READ_ENC` the link must also be
 * encrypted, MITM-authenticated and bonded.
 * \param connHandle Connection handle, `0xFFFF` for every permitted connection.
 * \param attrHandle Characteristic value handle.
 * \param data Notification payload.
 * \param len Payload length in bytes.
 * \return `true` if notification was queued successfully.
 */
bool BluetoothController::sendNotification(uint16_t connHandle, uint16_t attrHandle,
                                            const uint8_t* data, uint16_t len) {
    return sendValue(connHandle, attrHandle, data, len, false);
}

/**
 * \brief Sends a GATT indication to a connected peer.
 *
 * Same rule as sendNotification() with indications enabled in the CCCD; a
 * connection takes the next indication only after it confirmed the previous one.
 * \param connHandle Connection handle, `0xFFFF` for every permitted connection.
 * \param attrHandle Characteristic value handle.
 * \param data Indication payload.
 * \param len Payload length in bytes.
 * \return `true` if the indication was queued to at least one connection.
 */
bool BluetoothController::sendIndication(uint16_t connHandle, uint16_t attrHandle,
                                          const uint8_t* data, uint16_t len) {
    return sendValue(connHandle, attrHandle, data, len, true);
}

bool BluetoothController::sendValue(uint16_t connHandle, uint16_t attrHandle,
                                    const uint8_t* data, uint16_t len, bool indication) {
    if (!enabled_ || !data || len == 0) {
        return false;
    }

    const bool secureOnly = requiresSecureLink(attrHandle);
    auto sendOne = [&](uint16_t handle) -> bool {
        int8_t slot = -1;
        {
            cdc::core::RecursiveMutexGuard state(stateMutex_);
            const bool allowed = indication
                ? subscriptions_.mayIndicate(handle, attrHandle, secureOnly, linkSecurity)
                : subscriptions_.mayNotify(handle, attrHandle, secureOnly, linkSecurity);
            if (!allowed) return false;
            if (indication) {
                slot = findConnectionSlot(handle);
                if (slot < 0 || connections_[slot].indicationPending) return false;
                connections_[slot].indicationPending = true;
            }
        }

        struct os_mbuf* om = ble_hs_mbuf_from_flat(data, len);
        // ble_gatts_notify_custom and ble_gatts_indicate_custom consume om on
        // success and on failure.
        const int rc = !om ? BLE_HS_ENOMEM
                     : indication ? ble_gatts_indicate_custom(handle, attrHandle, om)
                                  : ble_gatts_notify_custom(handle, attrHandle, om);
        if (rc != 0) {
            if (!om) LOG_E(TAG, "Failed to allocate mbuf for notification");
            if (indication) onIndicationDone(handle);
            return false;
        }
        return true;
    };

    if (connHandle == 0xFFFF || connHandle == BLE_HS_CONN_HANDLE_NONE) {
        uint16_t handles[MAX_CONNECTIONS];
        const uint8_t count = activeHandles(handles);
        bool any = false;
        for (uint8_t i = 0; i < count; i++) {
            if (sendOne(handles[i])) any = true;
        }
        return any;
    }
    return sendOne(connHandle);
}

/**
 * \brief Returns the ATT payload MTU of a connection.
 * \param connHandle Connection handle.
 * \return Effective application payload size in bytes, 20 (ATT MTU 23 - 3
 *         header bytes) when the connection does not exist.
 */
#if FEATURE_AGENT_DEBUG
/**
 * \brief Writes the radio state and every active connection for DBG BLE.
 *
 * The connection and subscription tables are copied under stateMutex_; the
 * link security comes from NimBLE afterwards, without the mutex.
 * \param w Writer positioned inside an open JSON object.
 */
void BluetoothController::debugDescribe(core::JsonWriter& w) const {
    struct Sub {
        uint16_t attr;
        bool notify;
    };
    struct Link {
        ConnectionState conn;
        Sub subs[MAX_SUBSCRIBE_ENTRIES];
        uint8_t subCount;
    };
    Link links[MAX_CONNECTIONS] = {};
    uint8_t linkCount = 0;
    {
        cdc::core::RecursiveMutexGuard state(stateMutex_);
        for (const ConnectionState& c : connections_) {
            if (!c.active) continue;
            Link& link = links[linkCount++];
            link.conn = c;
            subscriptions_.forEachOf(c.handle, [&link](uint16_t attr, bool notify) {
                if (link.subCount < MAX_SUBSCRIBE_ENTRIES) link.subs[link.subCount++] = {attr, notify};
            });
        }
    }

    w.key("enabled");
    w.boolean(enabled_);
    w.key("advertising");
    w.boolean(enabled_ && isAdvertising());
    w.key("adv_fast_reasons");
    w.num(fastAdvReasons_);
    w.key("adv_interval_us");
    w.beginArray();
    w.num(static_cast<int64_t>(fastAdvReasons_ ? BLE_GAP_ADV_FAST_INTERVAL1_MIN : kSlowAdvIntervalMin) * BLE_HCI_ADV_ITVL);
    w.num(static_cast<int64_t>(fastAdvReasons_ ? BLE_GAP_ADV_FAST_INTERVAL1_MAX : kSlowAdvIntervalMax) * BLE_HCI_ADV_ITVL);
    w.endArray();
    int bonds = 0;
    if (enabled_ && ble_store_util_count(BLE_STORE_OBJ_TYPE_OUR_SEC, &bonds) != 0) bonds = -1;
    w.key("bonds");
    w.num(bonds);
    size_t knownBadges;
    {
        cdc::core::MutexGuard badges(knownBadgeMutex_);
        knownBadges = s_knownBadges.committedCount();
    }
    w.key("known_badges");
    w.num(static_cast<int64_t>(knownBadges));
    w.key("connections");
    w.beginArray();
    for (uint8_t i = 0; i < linkCount; ++i) {
        const Link& link = links[i];
        struct ble_gap_conn_desc desc = {};
        const bool found = ble_gap_conn_find(link.conn.handle, &desc) == 0;
        w.beginObject();
        w.key("handle");
        w.num(link.conn.handle);
        w.key("role");
        w.str(link.conn.isPeripheral ? "peripheral" : "central");
        w.key("mtu");
        w.num(link.conn.mtu);
        w.key("encrypted");
        w.boolean(found && desc.sec_state.encrypted);
        w.key("authenticated");
        w.boolean(found && desc.sec_state.authenticated);
        w.key("bonded");
        w.boolean(found && desc.sec_state.bonded);
        w.key("key_size");
        w.num(found ? desc.sec_state.key_size : 0);
        w.key("badge_pairing");
        w.boolean(link.conn.badgePairing);
        w.key("subs");
        w.beginArray();
        for (uint8_t s = 0; s < link.subCount; ++s) {
            w.beginObject();
            w.key("attr");
            w.num(link.subs[s].attr);
            w.key("notify");
            w.boolean(link.subs[s].notify);
            w.endObject();
        }
        w.endArray();
        w.endObject();
    }
    w.endArray();
}
#endif

uint16_t BluetoothController::getMtu(uint16_t connHandle) const {
    if (!enabled_) return 20;
    uint16_t mtu = ble_att_mtu(connHandle);
    return (mtu > 3) ? (mtu - 3) : 20;
}

/**
 * \brief Reports whether the msys buffer pool has room for bulk notifications.
 * \return `true` while at least a quarter of the pool is free.
 */
bool BluetoothController::bulkNotifyAllowed() const {
    return enabled_ && os_msys_num_free() * BULK_NOTIFY_POOL_SHARE >= os_msys_count();
}

/**
 * \brief Management of advertised service UUIDs.
 */

/**
 * \brief Adds a service UUID to advertising scan response data.
 * \param uuid UUID to advertise.
 * \return `true` if UUID is present after the call.
 */
bool BluetoothController::addAdvertisingUuid(const BleUuid& uuid) {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    // Check if already registered
    for (uint8_t i = 0; i < advUuidCount_; i++) {
        if (advUuids_[i] == uuid) return true;
    }

    if (advUuidCount_ >= MAX_ADV_UUIDS) {
        LOG_E(TAG, "Max advertising UUIDs reached (%d)", MAX_ADV_UUIDS);
        return false;
    }

    advUuids_[advUuidCount_++] = uuid;
    LOG_I(TAG, "Advertising UUID registered (%d total)", advUuidCount_);

    refreshAdvertising();
    return true;
}

/**
 * \brief Removes a service UUID from advertising data.
 * \param uuid UUID to remove.
 */
void BluetoothController::removeAdvertisingUuid(const BleUuid& uuid) {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    for (uint8_t i = 0; i < advUuidCount_; i++) {
        if (advUuids_[i] == uuid) {
            // Shift remaining UUIDs
            for (uint8_t j = i; j < advUuidCount_ - 1; j++) {
                advUuids_[j] = advUuids_[j + 1];
            }
            advUuidCount_--;
            LOG_I(TAG, "Advertising UUID removed (%d remaining)", advUuidCount_);
            refreshAdvertising();
            return;
        }
    }
}

/**
 * \brief Registration of connection/disconnection event callbacks.
 */

IBluetoothController::ListenerToken
BluetoothController::addConnectionCallback(ConnectionCallback cb) {
    return connCallbacks_.add(cb);
}

IBluetoothController::ListenerToken
BluetoothController::addDisconnectionCallback(DisconnectionCallback cb) {
    return disconnCallbacks_.add(cb);
}

void BluetoothController::removeConnectionCallback(ListenerToken token) {
    connCallbacks_.remove(token);
}

void BluetoothController::removeDisconnectionCallback(ListenerToken token) {
    disconnCallbacks_.remove(token);
}

/**
 * \brief Pairing callback setup and interactive confirmation handling.
 */

/**
 * \brief Sets callback for displayed passkeys.
 * \param cb Passkey callback.
 */
void BluetoothController::setPasskeyCallback(PasskeyCallback cb) {
    passkeyCb_.replace(cb);
}

/**
 * \brief Sets callback for authentication completion.
 * \param cb Authentication completion callback.
 */
void BluetoothController::setAuthCompleteCallback(AuthCompleteCallback cb) {
    authCompleteCb_.replace(cb);
}

IBluetoothController::ListenerToken
BluetoothController::addNumericComparisonCallback(NumericComparisonCallback cb) {
    return numCmpCallbacks_.add(cb);
}

void BluetoothController::removeNumericComparisonCallback(ListenerToken token) {
    numCmpCallbacks_.remove(token);
}

void BluetoothController::setNumericComparisonCallback(NumericComparisonCallback cb) {
    numCmpCallbacks_.replace(cb);
}

IBluetoothController::ListenerToken
BluetoothController::addEncryptionChangeCallback(EncChangeCallback cb) {
    return encChangeCallbacks_.add(cb);
}

void BluetoothController::removeEncryptionChangeCallback(ListenerToken token) {
    encChangeCallbacks_.remove(token);
}

IBluetoothController::ListenerToken
BluetoothController::addLinkInUseCallback(LinkInUseCallback cb) {
    return linkInUseCallbacks_.add(cb);
}

void BluetoothController::removeLinkInUseCallback(ListenerToken token) {
    linkInUseCallbacks_.remove(token);
}

void BluetoothController::setClientDeviceCheck(ClientDeviceCheck check) {
    clientDeviceCheck_ = std::move(check);
}

bool BluetoothController::isClientDevice(const ble_addr_t& peer) const {
    return clientDeviceCheck_ && clientDeviceCheck_(peer.val, peer.type);
}

/**
 * \brief Initiates link encryption / pairing as central on a connection.
 * \param connHandle Connection handle.
 * \param passkeyOnly `true` to refuse any pairing method but Passkey Entry.
 * \return `true` if the security procedure was started or already in progress.
 */
bool BluetoothController::initiateSecurity(uint16_t connHandle, bool passkeyOnly) {
    if (!enabled_) return false;
    {
        cdc::core::RecursiveMutexGuard state(stateMutex_);
        const int8_t slot = findConnectionSlot(connHandle);
        if (slot >= 0) {
            connections_[slot].securityRequested = true;
            connections_[slot].passkeyOnly = passkeyOnly;
        }
    }
    int rc = ble_gap_security_initiate(connHandle);
    // BLE_HS_EALREADY: encryption already established or in progress.
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        LOG_W(TAG, "ble_gap_security_initiate failed: %d", rc);
        return false;
    }
    return true;
}

/**
 * \brief Marks a connection so that pairing on it bonds into the known-badge
 *        store. A known badge whose stored key failed pairs again on it,
 *        unless the link is already encrypted.
 * \param connHandle Connection handle.
 * \return `true` if the connection exists.
 */
bool BluetoothController::setBadgePairing(uint16_t connHandle) {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    if (!enabled_) return false;
    int8_t slot = findConnectionSlot(connHandle);
    struct ble_gap_conn_desc desc = {};
    if (slot < 0 || ble_gap_conn_find(connHandle, &desc) != 0) return false;
    connections_[slot].badgePairing = true;
    {
        cdc::core::MutexGuard badges(knownBadgeMutex_);
        s_knownBadges.markPairing(static_cast<size_t>(slot), desc.peer_id_addr.val,
                                  desc.peer_id_addr.type);
        if (!desc.sec_state.encrypted &&
            s_knownBadges.keyFailed(desc.peer_id_addr.val, desc.peer_id_addr.type)) {
            s_knownBadges.startReplacing(static_cast<size_t>(slot));
        }
    }
    applyKeyDistribution();
    return true;
}

void BluetoothController::applyKeyDistribution() {
    bool badgeLink = false;
    for (const auto& conn : connections_) {
        if (conn.active && conn.badgePairing) badgeLink = true;
    }
    // NimBLE reads the key distribution when it builds a pairing request or
    // response. Without an identity key a badge bond takes no entry in the
    // controller's resolving list.
    const uint8_t dist = badgeLink ? kBadgeKeyDist : kHostKeyDist;
    ble_hs_cfg.sm_our_key_dist = dist;
    ble_hs_cfg.sm_their_key_dist = dist;
}

bool BluetoothController::hostPairingBlocked(uint16_t connHandle, BlePairingMethod method) const {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    bool otherBadgeLink = false;
    bool unwanted = true;  // a link without a slot is about to end
    for (const auto& conn : connections_) {
        if (!conn.active) continue;
        if (conn.handle == connHandle && conn.badgePairing) return false;
        if (conn.handle == connHandle) {
            unwanted = (conn.isPeripheral ? hostPairingReasons_ == 0 : !conn.securityRequested) ||
                       (conn.passkeyOnly && method != BlePairingMethod::PASSKEY_DISPLAY);
        }
        if (conn.handle != connHandle && conn.badgePairing) otherBadgeLink = true;
    }
    return otherBadgeLink || unwanted;
}

void BluetoothController::setHostPairing(uint8_t reason, bool on) {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    hostPairingReasons_ = on ? (hostPairingReasons_ | reason) : (hostPairingReasons_ & ~reason);
}

bool BluetoothController::isHostPairing(uint8_t reason) const {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    return (hostPairingReasons_ & reason) != 0;
}

bool BluetoothController::isBadgePeer(const ble_addr_t& peer) {
    if (!instance_) return false;
    cdc::core::MutexGuard badges(instance_->knownBadgeMutex_);
    return s_knownBadges.isBadge(peer.val, peer.type);
}

bool BluetoothController::isBadgePairing(uint16_t connHandle) const {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    const int8_t slot = findConnectionSlot(connHandle);
    return slot >= 0 && connections_[slot].badgePairing;
}

bool BluetoothController::allowKnownBadgeRepairing(uint16_t connHandle, const ble_addr_t& peer) {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    const int8_t slot = findConnectionSlot(connHandle);
    if (slot < 0) return false;
    cdc::core::MutexGuard badges(knownBadgeMutex_);
    return s_knownBadges.isMarkedFor(static_cast<size_t>(slot), peer.val, peer.type) &&
           s_knownBadges.startReplacing(static_cast<size_t>(slot));
}

// ---------------------------------------------------------------------------
// Known badges
// ---------------------------------------------------------------------------

/**
 * \brief Routes a store read: a security record of a known badge or of a
 *        pending badge pairing comes from the known-badge store.
 */
int BluetoothController::storeRead(int objType, const union ble_store_key* key,
                                   union ble_store_value* value) {
    const bool sec = objType == BLE_STORE_OBJ_TYPE_OUR_SEC || objType == BLE_STORE_OBJ_TYPE_PEER_SEC;
    if (sec && key->sec.idx == 0 && ble_addr_cmp(&key->sec.peer_addr, &kAddrAny) != 0) {
        const auto kind = objType == BLE_STORE_OBJ_TYPE_OUR_SEC ? KnownBadges::SecKind::OUR
                                                                 : KnownBadges::SecKind::PEER;
        cdc::core::MutexGuard badges(knownBadgeMutex_);
        if (s_knownBadges.readSec(kind, key->sec.peer_addr.val, key->sec.peer_addr.type, &value->sec)) {
            return 0;
        }
    }
    return ble_store_config_read(objType, key, value);
}

/**
 * \brief Keeps a peer within its share of the subscription store: a further
 *        subscription replaces its oldest one.
 */
static void trimSubscriptions(const ble_store_value_cccd& cccd) {
    union ble_store_key key = {};
    union ble_store_value value;
    key.cccd.peer_addr = cccd.peer_addr;
    key.cccd.chr_val_handle = cccd.chr_val_handle;
    if (ble_store_config_read(BLE_STORE_OBJ_TYPE_CCCD, &key, &value) == 0) return;
    key.cccd.chr_val_handle = 0;
    key.cccd.idx = kStoredSubscriptionsPerBond - 1;
    if (ble_store_config_read(BLE_STORE_OBJ_TYPE_CCCD, &key, &value) != 0) return;
    key.cccd.idx = 0;
    ble_store_config_delete(BLE_STORE_OBJ_TYPE_CCCD, &key);
}

/**
 * \brief Routes a store write: security records go through storeSecurity(),
 *        other records of a known badge or of a refused link are not kept.
 */
int BluetoothController::storeWrite(int objType, const union ble_store_value* value) {
    const ble_addr_t* peer = nullptr;
    switch (objType) {
        case BLE_STORE_OBJ_TYPE_OUR_SEC:
        case BLE_STORE_OBJ_TYPE_PEER_SEC: return storeSecurity(objType, value->sec);
        case BLE_STORE_OBJ_TYPE_CCCD:     peer = &value->cccd.peer_addr; break;
        case BLE_STORE_OBJ_TYPE_CSFC:     peer = &value->csfc.peer_addr; break;
        case BLE_STORE_OBJ_TYPE_PEER_ADDR: peer = &value->rpa_rec.peer_addr; break;
        default: break;
    }
    if (peer) {
        cdc::core::MutexGuard badges(knownBadgeMutex_);
        if (bondGate_.isRefusedPeer(peer->val, peer->type)) return BLE_HS_EAUTHEN;
        if (s_knownBadges.isBadge(peer->val, peer->type)) return 0;
    }
    if (objType == BLE_STORE_OBJ_TYPE_CCCD) trimSubscriptions(value->cccd);
    return ble_store_config_write(objType, value);
}

/**
 * NimBLE stores the keys of a pairing under the identity address the peer
 * sent, whether the pairing was authenticated or not, and ignores the result.
 * A record is stored only when the user accepted the pairing, the pairing was
 * authenticated and the address has no bond yet:
 * - On a link with a badge pairing it goes to the known-badge store, and only
 *   for the address the link is marked for, without an identity key.
 * - On any other link it goes to the host bond store, unless the address
 *   belongs to a known badge, or to a client device and the peer connected as
 *   a host.
 *
 * A refusal answers BLE_HS_EAUTHEN and a full known-badge store
 * BLE_HS_ENOMEM, never BLE_HS_ESTORE_CAP, which would evict a host bond;
 * onEncChange() then drops the link.
 */
int BluetoothController::storeSecurity(int objType, const ble_store_value_sec& sec) {
    const ble_addr_t& peer = sec.peer_addr;
    const bool our = objType == BLE_STORE_OBJ_TYPE_OUR_SEC;
    // NimBLE writes the own record first, so the peer record finds that one.
    const bool taken = our && isHostBonded(peer);
    const bool client = isClientDevice(peer);
    {
        cdc::core::MutexGuard badges(knownBadgeMutex_);
        const int link = bondGate_.completing();
        const size_t slot = static_cast<size_t>(link);
        const bool badge = link >= 0 && s_knownBadges.isMarked(slot);
        const bool acceptable =
            sec.authenticated && !taken &&
            (badge ? s_knownBadges.isMarkedFor(slot, peer.val, peer.type) && !sec.irk_present
                   : !s_knownBadges.isBadge(peer.val, peer.type) &&
                         !(client && bondGate_.isPeripheral(slot)));
        if (!bondGate_.admit(acceptable, peer.val, peer.type)) return BLE_HS_EAUTHEN;
        if (badge) {
            const auto kind = our ? KnownBadges::SecKind::OUR : KnownBadges::SecKind::PEER;
            return s_knownBadges.writeSec(kind, slot, sec) == KnownBadges::WriteResult::STORED
                       ? 0 : BLE_HS_ENOMEM;
        }
    }
    union ble_store_value value = {};
    value.sec = sec;
    return ble_store_config_write(objType, &value);
}

bool BluetoothController::isHostBonded(const ble_addr_t& peer) {
    union ble_store_key key = {};
    union ble_store_value value;
    key.sec.peer_addr = peer;
    return ble_store_config_read(BLE_STORE_OBJ_TYPE_OUR_SEC, &key, &value) == 0 ||
           ble_store_config_read(BLE_STORE_OBJ_TYPE_PEER_SEC, &key, &value) == 0;
}

/**
 * \brief Routes a store delete: a security record of a known badge or of a
 *        pending badge pairing is deleted from the known-badge store.
 */
int BluetoothController::storeDelete(int objType, const union ble_store_key* key) {
    const bool sec = objType == BLE_STORE_OBJ_TYPE_OUR_SEC || objType == BLE_STORE_OBJ_TYPE_PEER_SEC;
    if (sec && key->sec.idx == 0 && ble_addr_cmp(&key->sec.peer_addr, &kAddrAny) != 0) {
        const auto kind = objType == BLE_STORE_OBJ_TYPE_OUR_SEC ? KnownBadges::SecKind::OUR
                                                                 : KnownBadges::SecKind::PEER;
        bool deleted;
        esp_err_t err = ESP_OK;
        {
            cdc::core::MutexGuard badges(knownBadgeMutex_);
            int slot = -1;
            deleted = s_knownBadges.deleteSec(kind, key->sec.peer_addr.val, key->sec.peer_addr.type,
                                              &slot);
            if (deleted) err = persistKnownBadge(slot);
        }
        if (err != ESP_OK) LOG_E(TAG, "Deleting a known badge failed: %s", esp_err_to_name(err));
        if (deleted) return 0;
    }
    if (objType == BLE_STORE_OBJ_TYPE_CCCD) {
        cdc::core::MutexGuard badges(knownBadgeMutex_);
        const ble_addr_t& peer = key->cccd.peer_addr;
        if (bondGate_.isRefusedPeer(peer.val, peer.type)) return BLE_HS_ENOENT;
    }
    return ble_store_config_delete(objType, key);
}

esp_err_t BluetoothController::persistKnownBadge(int slot) {
    if (slot < 0) return ESP_OK;
    cdc::core::NvsScope nvs(kKnownBadgeNs, NVS_READWRITE);
    if (!nvs) return nvs.status();
    char key[kKnownBadgeKeyLen];
    snprintf(key, sizeof(key), kKnownBadgeKeyFmt, static_cast<unsigned>(slot));
    esp_err_t err;
    if (s_knownBadges.isCommitted(static_cast<size_t>(slot))) {
        err = cdc::core::nvsSetBulkBlob(nvs, key, &s_knownBadges.slot(static_cast<size_t>(slot)),
                                        sizeof(KnownBadges::Record));
    } else {
        err = nvs_erase_key(nvs, key);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    return err == ESP_OK ? nvs.commit() : err;
}

void BluetoothController::loadKnownBadges() {
    uint8_t loaded = 0;
    uint8_t refused = 0;
    {
        cdc::core::MutexGuard badges(knownBadgeMutex_);
        s_knownBadges.clear();
        cdc::core::NvsScope nvs(kKnownBadgeNs, NVS_READWRITE);
        if (nvs) {
            KnownBadges::Record rec;
            for (size_t i = 0; i < KnownBadges::kSlots; ++i) {
                char key[kKnownBadgeKeyLen];
                snprintf(key, sizeof(key), kKnownBadgeKeyFmt, static_cast<unsigned>(i));
                size_t len = sizeof(rec);
                const esp_err_t err = nvs_get_blob(nvs, key, &rec, &len);
                if (err == ESP_ERR_NVS_NOT_FOUND) continue;
                if (err == ESP_OK && len == sizeof(rec) && s_knownBadges.load(i, rec)) {
                    ++loaded;
                } else if (nvs_erase_key(nvs, key) == ESP_OK) {
                    ++refused;
                }
            }
            if (refused > 0) nvs.commit();
        }
    }
    LOG_I(TAG, "Known badges: %u loaded, %u unreadable records erased", loaded, refused);
}

bool BluetoothController::isKnownBadgeLink(uint16_t connHandle, char* name, size_t nameSize) const {
    if (!enabled_) return false;
    struct ble_gap_conn_desc desc = {};
    if (ble_gap_conn_find(connHandle, &desc) != 0 || !desc.sec_state.encrypted ||
        !desc.sec_state.authenticated || !desc.sec_state.bonded) {
        return false;
    }
    cdc::core::MutexGuard badges(knownBadgeMutex_);
    return bondGate_.isTrusted(connHandle) &&
           s_knownBadges.knownName(desc.peer_id_addr.val, desc.peer_id_addr.type, name, nameSize);
}

bool BluetoothController::isKnownBadge(const uint8_t addr[6], uint8_t addrType, char* name,
                                       size_t nameSize) const {
    if (!addr) return false;
    cdc::core::MutexGuard badges(knownBadgeMutex_);
    return s_knownBadges.knownName(addr, addrType, name, nameSize);
}

bool BluetoothController::commitKnownBadge(const uint8_t addr[6], uint8_t addrType,
                                           const char* name, int64_t nowS) {
    if (!addr) return false;
    KnownBadges::CommitResult res;
    esp_err_t err = ESP_OK;
    {
        cdc::core::MutexGuard badges(knownBadgeMutex_);
        res = s_knownBadges.commit(addr, addrType, name, nowS);
        s_knownBadges.sight(addr, addrType, monoSeconds());
        err = persistKnownBadge(res.evicted);
        if (err == ESP_OK) err = persistKnownBadge(res.slot);
    }
    if (res.evicted >= 0) LOG_I(TAG, "Known badges full, the one seen longest ago is forgotten");
    if (err != ESP_OK) LOG_E(TAG, "Storing a known badge failed: %s", esp_err_to_name(err));
    return res.slot >= 0 && err == ESP_OK;
}

uint8_t BluetoothController::getKnownBadges(KnownBadgeInfo* out, uint8_t maxCount) const {
    if (!out || maxCount == 0) return 0;
    size_t slots[KnownBadges::kSlots];
    const uint32_t nowS = monoSeconds();
    cdc::core::MutexGuard badges(knownBadgeMutex_);
    const size_t n = s_knownBadges.byRecency(slots, std::min<size_t>(maxCount, KnownBadges::kSlots));
    for (size_t i = 0; i < n; ++i) {
        const KnownBadges::Record& r = s_knownBadges.slot(slots[i]);
        std::memcpy(out[i].addr, r.addr, sizeof(out[i].addr));
        out[i].addrType = r.addrType;
        std::memcpy(out[i].name, r.name, sizeof(out[i].name));
        out[i].name[sizeof(out[i].name) - 1] = '\0';
        out[i].lastSeen = r.lastSeen;
        out[i].seenRecently = s_knownBadges.sightedWithin(slots[i], nowS, KNOWN_BADGE_RECENT_S);
    }
    return static_cast<uint8_t>(n);
}

void BluetoothController::noteKnownBadgeSeen(const uint8_t addr[6], uint8_t addrType) {
    if (!addr) return;
    const uint32_t nowS = monoSeconds();
    cdc::core::MutexGuard badges(knownBadgeMutex_);
    s_knownBadges.sight(addr, addrType, nowS);
}

void BluetoothController::noteKnownBadgeKeyFailed(const uint8_t addr[6], uint8_t addrType) {
    if (!addr) return;
    cdc::core::MutexGuard badges(knownBadgeMutex_);
    s_knownBadges.noteKeyFailed(addr, addrType);
}

void BluetoothController::forgetKnownBadge(const uint8_t addr[6], uint8_t addrType) {
    if (!addr) return;
    esp_err_t err;
    {
        cdc::core::MutexGuard badges(knownBadgeMutex_);
        err = persistKnownBadge(s_knownBadges.erase(addr, addrType));
    }
    if (err != ESP_OK) LOG_E(TAG, "Forgetting a known badge failed: %s", esp_err_to_name(err));
    if (!enabled_) return;
    ble_addr_t peer = {};
    peer.type = addrType;
    std::memcpy(peer.val, addr, 6);
    disconnectPeer(peer);
    LOG_I(TAG, "Known badge forgotten");
}

void BluetoothController::forgetAllKnownBadges() {
    size_t slots[KnownBadges::kSlots];
    ble_addr_t peers[KnownBadges::kSlots];
    size_t n;
    esp_err_t err = ESP_OK;
    {
        cdc::core::MutexGuard badges(knownBadgeMutex_);
        n = s_knownBadges.byRecency(slots, KnownBadges::kSlots);
        for (size_t i = 0; i < n; ++i) {
            const KnownBadges::Record& r = s_knownBadges.slot(slots[i]);
            peers[i].type = r.addrType;
            std::memcpy(peers[i].val, r.addr, sizeof(peers[i].val));
            const esp_err_t e = persistKnownBadge(s_knownBadges.erase(peers[i].val, peers[i].type));
            if (e != ESP_OK) err = e;
        }
    }
    if (err != ESP_OK) LOG_E(TAG, "Forgetting the known badges failed: %s", esp_err_to_name(err));
    LOG_I(TAG, "%u known badges forgotten", static_cast<unsigned>(n));
    if (!enabled_) return;
    for (size_t i = 0; i < n; ++i) disconnectPeer(peers[i]);
}

/**
 * \brief Checks that a connection is a central link to a peer address.
 * \param connHandle Connection handle.
 * \param addr 6-byte peer address.
 * \param addrType Address type.
 * \return `true` if this badge is central on the link and the peer's
 *         over-the-air or identity address matches.
 */
bool BluetoothController::isCentralLinkTo(uint16_t connHandle, const uint8_t addr[6],
                                          uint8_t addrType) const {
    if (!enabled_ || !addr) return false;
    struct ble_gap_conn_desc desc = {};
    if (ble_gap_conn_find(connHandle, &desc) != 0) return false;
    if (desc.role != BLE_GAP_ROLE_MASTER) return false;
    ble_addr_t peer = {};
    peer.type = addrType;
    std::memcpy(peer.val, addr, 6);
    return ble_addr_cmp(&desc.peer_ota_addr, &peer) == 0 ||
           ble_addr_cmp(&desc.peer_id_addr, &peer) == 0;
}

/**
 * \brief Resolves the identity address of a connected peer.
 * \param connHandle Connection handle.
 * \param addr Output 6-byte address.
 * \param addrType Output address type.
 * \return `true` if resolved.
 */
bool BluetoothController::getPeerIdAddr(uint16_t connHandle, uint8_t addr[6],
                                        uint8_t* addrType) const {
    if (!enabled_ || !addr || !addrType) return false;
    struct ble_gap_conn_desc desc = {};
    if (ble_gap_conn_find(connHandle, &desc) != 0) return false;
    std::memcpy(addr, desc.peer_id_addr.val, 6);
    *addrType = desc.peer_id_addr.type;
    return true;
}

/**
 * \brief Forgets (unpairs) a single bonded peer by identity address.
 * \param addr 6-byte identity address.
 * \param addrType Address type.
 */
void BluetoothController::forgetBond(const uint8_t addr[6], uint8_t addrType) {
    if (!enabled_ || !addr) return;
    ble_addr_t peer = {};
    peer.type = addrType;
    std::memcpy(peer.val, addr, 6);
    if (deleteBond(peer) == 0) {
        LOG_I(TAG, "Bond forgotten");
    }
}

/**
 * \brief Deletes a peer's bond records, its resolving-list entry and its link.
 *
 * The controller changes its resolving list only while no advertising or scan
 * runs (Core Spec Vol 4, Part E, 7.8.39); for a peer with an IRK both stop for
 * the deletion, a stopped scan ends. Should the resolving list still refuse,
 * the bond records are deleted anyway and the entry stays until the next boot.
 * \param peer Identity address of the peer.
 * \return 0 when the bond records are gone, otherwise a NimBLE error code.
 */
int BluetoothController::deleteBond(const ble_addr_t& peer) {
    int rc = ble_gap_unpair(&peer);
    if (rc == BLE_HS_EBUSY) {
        cdc::core::RecursiveMutexGuard state(stateMutex_);
        stopScan();
        if (ble_gap_adv_active()) {
            ble_gap_adv_stop();
        }
        rc = ble_gap_unpair(&peer);
        applyAdvertising();
    }
    if (rc != 0) {
        LOG_W(TAG, "ble_gap_unpair failed: %d", rc);
        rc = ble_store_util_delete_peer(&peer);
        if (rc != 0) {
            LOG_E(TAG, "ble_store_util_delete_peer failed: %d", rc);
        }
        disconnectPeer(peer);
    }
    return rc;
}

/**
 * \brief Deletes the oldest bond to make room in a full bond store.
 * \return 0 when a bond was deleted, otherwise a NimBLE error code.
 */
int BluetoothController::evictOldestBond() {
    ble_addr_t peers[MAX_BONDS] = {};
    int numPeers = 0;
    int rc = ble_store_util_bonded_peers(peers, &numPeers, MAX_BONDS);
    if (rc != 0) {
        LOG_E(TAG, "ble_store_util_bonded_peers failed: %d", rc);
        return rc;
    }
    if (numPeers == 0) {
        LOG_E(TAG, "Bond store full, no bond to evict");
        return BLE_HS_ENOMEM;
    }
    // The store lists bonds oldest first.
    LOG_I(TAG, "Bond store full, evicting the oldest bond");
    return deleteBond(peers[0]);
}

uint16_t BluetoothController::connHandleOf(const ble_addr_t& peer) const {
    uint16_t handles[MAX_CONNECTIONS];
    const uint8_t count = activeHandles(handles);
    for (uint8_t c = 0; c < count; c++) {
        struct ble_gap_conn_desc desc = {};
        if (ble_gap_conn_find(handles[c], &desc) != 0) continue;
        if (ble_addr_cmp(&desc.peer_id_addr, &peer) == 0) return handles[c];
    }
    return BLE_HS_CONN_HANDLE_NONE;
}

void BluetoothController::disconnectPeer(const ble_addr_t& peer) {
    const uint16_t connHandle = connHandleOf(peer);
    if (connHandle == BLE_HS_CONN_HANDLE_NONE) return;
    int rc = ble_gap_terminate(connHandle, BLE_ERR_REM_USER_CONN_TERM);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        LOG_W(TAG, "ble_gap_terminate failed: %d", rc);
    }
}

/**
 * \brief Enumerates bonded peers, flagging those in an active connection.
 * \param out Output array.
 * \param maxCount Capacity of the output array.
 * \return Number of bonds written.
 */
uint8_t BluetoothController::getBondedDevices(BleBondInfo* out, uint8_t maxCount) const {
    if (!enabled_ || !out || maxCount == 0) return 0;

    ble_addr_t peers[MAX_BONDS] = {};
    int numPeers = 0;
    if (ble_store_util_bonded_peers(peers, &numPeers, MAX_BONDS) != 0) {
        return 0;
    }

    uint8_t count = 0;
    for (int i = 0; i < numPeers && count < maxCount; i++) {
        std::memcpy(out[count].addr, peers[i].val, 6);
        out[count].addrType = peers[i].type;
        out[count].connected = connHandleOf(peers[i]) != BLE_HS_CONN_HANDLE_NONE;
        count++;
    }
    return count;
}

void BluetoothController::setPairingAccepted(uint16_t connHandle, bool accepted) {
    cdc::core::MutexGuard badges(knownBadgeMutex_);
    bondGate_.setAccepted(connHandle, accepted);
}

/**
 * \brief Answers the waiting pairing of a connection if it was shown with this code.
 * \param connHandle Connection handle.
 * \param code Code shown to the user.
 * \param accept `true` to accept, `false` to reject.
 */
void BluetoothController::respondToPairing(uint16_t connHandle, uint32_t code, bool accept) {
    if (!enabled_) return;
    BlePairingMethod method;
    {
        cdc::core::MutexGuard guard(pairingMutex_);
        method = pairing_.take(connHandle, code);
    }
    if (method == BlePairingMethod::NONE) {
        LOG_W(TAG, "Answer for a pairing that no longer waits ignored");
        return;
    }
    if (!accept) {
        refusePairing(connHandle, method);
        LOG_I(TAG, "Pairing rejected");
        return;
    }
    setPairingAccepted(connHandle, true);

    struct ble_sm_io io = {};
    if (method == BlePairingMethod::NUMERIC_COMPARISON) {
        io.action = BLE_SM_IOACT_NUMCMP;
        io.numcmp_accept = 1;
    } else {
        io.action = BLE_SM_IOACT_DISP;
        io.passkey = code;
    }
    int rc = ble_sm_inject_io(connHandle, &io);
    if (rc != 0) {
        LOG_E(TAG, "ble_sm_inject_io failed: %d", rc);
        setPairingAccepted(connHandle, false);
        return;
    }
    LOG_I(TAG, "Pairing accepted");
}

bool BluetoothController::isPairingPending(uint16_t connHandle, uint32_t code) const {
    cdc::core::MutexGuard guard(pairingMutex_);
    return pairing_.isPending(connHandle, code);
}

/**
 * \brief Fails a pairing: a numeric comparison is answered with "no match",
 *        a passkey pairing, which has no negative answer, loses its link.
 * \param connHandle Connection handle.
 * \param method Method the pairing waited on.
 */
void BluetoothController::refusePairing(uint16_t connHandle, BlePairingMethod method) {
    int rc;
    if (method == BlePairingMethod::NUMERIC_COMPARISON) {
        struct ble_sm_io io = {};
        io.action = BLE_SM_IOACT_NUMCMP;
        io.numcmp_accept = 0;
        rc = ble_sm_inject_io(connHandle, &io);
    } else {
        rc = ble_gap_terminate(connHandle, BLE_ERR_AUTH_FAIL);
    }
    if (rc != 0) {
        LOG_E(TAG, "Refusing pairing on handle %d failed: %d", connHandle, rc);
    }
}

/**
 * \brief Handles passkey and numeric-comparison pairing events: the pairing
 *        waits for the user unless another one already does.
 * \param connHandle Connection handle.
 * \param params Pairing action parameters.
 */
void BluetoothController::onPasskeyAction(uint16_t connHandle,
                                            const ble_gap_passkey_params* params) {
    if (!params) return;

    BlePairingMethod method;
    uint32_t code;
    switch (params->action) {
        case BLE_SM_IOACT_NUMCMP:
            method = BlePairingMethod::NUMERIC_COMPARISON;
            code = params->numcmp;
            LOG_I(TAG, "Numeric comparison: %06lu", (unsigned long)code);
            LOG_I(TAG, "%s stack free: %lu words", pcTaskGetName(nullptr),
                  (unsigned long)uxTaskGetStackHighWaterMark(nullptr));
            break;
        case BLE_SM_IOACT_DISP:
            method = BlePairingMethod::PASSKEY_DISPLAY;
            code = esp_random() % PASSKEY_RANGE;
            LOG_I(TAG, "Passkey entry on handle %d", connHandle);
            break;
        default:
            LOG_W(TAG, "Unhandled passkey action: %d", params->action);
            return;
    }

    setPairingAccepted(connHandle, false);
    if (hostPairingBlocked(connHandle, method)) {
        LOG_W(TAG, "Pairing on handle %d refused: not in pairing mode, not requested, not by passkey entry or a badge pairing link is connected", connHandle);
        refusePairing(connHandle, method);
        return;
    }

    bool waiting;
    {
        cdc::core::MutexGuard guard(pairingMutex_);
        waiting = pairing_.begin(connHandle, method, code);
    }
    if (!waiting) {
        LOG_W(TAG, "Pairing on handle %d refused, another pairing waits", connHandle);
        refusePairing(connHandle, method);
        return;
    }

    const bool dispatched = (method == BlePairingMethod::NUMERIC_COMPARISON)
                                ? numCmpCallbacks_.notify(connHandle, code)
                                : passkeyCb_.notify(connHandle, code);
    if (!dispatched) {
        LOG_W(TAG, "No pairing callback registered, rejecting");
        respondToPairing(connHandle, code, false);
    }
}

/**
 * \brief Manufacturer-specific advertising data management.
 */

/**
 * \brief Configures manufacturer-specific advertising payload.
 * \param companyId Bluetooth SIG company identifier.
 * \param data Manufacturer payload bytes.
 * \param len Payload length.
 * \return `true` if payload was stored successfully.
 */
bool BluetoothController::setAdvertisingManufacturerData(uint16_t companyId,
                                                          const uint8_t* data, uint16_t len) {
    if (!data || len > sizeof(mfgData_)) return false;

    cdc::core::RecursiveMutexGuard state(stateMutex_);
    memcpy(mfgData_, data, len);
    mfgDataLen_ = len;
    mfgCompanyId_ = companyId;
    mfgDataSet_ = true;

    refreshAdvertising();
    return true;
}

/**
 * \brief Clears manufacturer-specific advertising payload.
 */
void BluetoothController::clearAdvertisingManufacturerData() {
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    mfgDataSet_ = false;
    mfgDataLen_ = 0;

    refreshAdvertising();
}

/**
 * \brief Central-role callback handlers used by NimBLE GATT client operations.
 */

/**
 * \brief Characteristic discovery callback for central-role service discovery.
 * \param connHandle Connection handle.
 * \param error NimBLE discovery status.
 * \param chr Characteristic descriptor for current callback item.
 * \param arg Optional user argument (unused).
 * \return `0` to continue callback processing.
 */
int gattcChrDiscCb(uint16_t connHandle, const struct ble_gatt_error* error,
                    const struct ble_gatt_chr* chr, void* arg) {
    auto* ctrl = BluetoothController::instance_;
    auto* proc = static_cast<GattClientProc*>(arg);
    if (!ctrl || !proc) return 0;

    if (error->status == 0 && chr) {
        auto& svc = proc->svc;
        if (svc.numCharacteristics < IBluetoothController::DiscoveredService::MAX_DISCOVERED_CHARS) {
            auto& dc = svc.characteristics[svc.numCharacteristics];
            // Use NimBLE's typed helper to safely extract 16-bit UUIDs from
            // either BLE_UUID_TYPE_16 or BLE_UUID_TYPE_32 variants. Anything
            // larger falls back to 128-bit.
            if (chr->uuid.u.type == BLE_UUID_TYPE_16) {
                dc.uuid = BleUuid::from16(ble_uuid_u16(&chr->uuid.u));
            } else if (chr->uuid.u.type == BLE_UUID_TYPE_32) {
                // No native 32-bit support in our generic UUID; convert to 128-bit per BT spec.
                uint8_t u128[16] = { 0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00,
                                      0x00, 0x80, 0x00, 0x10, 0x00, 0x00,
                                      0, 0, 0, 0 };
                uint32_t v = chr->uuid.u32.value;
                u128[12] = v & 0xFF;
                u128[13] = (v >> 8) & 0xFF;
                u128[14] = (v >> 16) & 0xFF;
                u128[15] = (v >> 24) & 0xFF;
                dc.uuid = BleUuid::from128(u128);
            } else {
                dc.uuid = BleUuid::from128(chr->uuid.u128.value);
            }
            dc.valueHandle = chr->val_handle;
            dc.properties = chr->properties;
            svc.numCharacteristics++;
        }
    } else if (error->status == BLE_HS_EDONE) {
        LOG_I(TAG, "Char discovery done (%d chars)", proc->svc.numCharacteristics);
        ctrl->svcDiscoveryCallbacks_.notify(connHandle, &proc->svc, true);
    } else {
        LOG_E(TAG, "Char discovery error: %d", error->status);
        ctrl->svcDiscoveryCallbacks_.notify(connHandle, nullptr, true);
    }

    return 0;
}

/**
 * \brief Service discovery callback that chains into characteristic discovery.
 * \param connHandle Connection handle.
 * \param error NimBLE discovery status.
 * \param service Service descriptor for current callback item.
 * \param arg Optional user argument (unused).
 * \return `0` to continue callback processing.
 */
int gattcSvcDiscCb(uint16_t connHandle, const struct ble_gatt_error* error,
                    const struct ble_gatt_svc* service, void* arg) {
    auto* ctrl = BluetoothController::instance_;
    auto* proc = static_cast<GattClientProc*>(arg);
    if (!ctrl || !proc) return 0;

    auto dispatchFailure = [&]() {
        ctrl->svcDiscoveryCallbacks_.notify(connHandle, nullptr, true);
    };

    if (error->status == 0 && service) {
        proc->svcStart = service->start_handle;
        proc->svcEnd = service->end_handle;
        LOG_I(TAG, "Service found: handles %d-%d",
              service->start_handle, service->end_handle);
    } else if (error->status == BLE_HS_EDONE) {
        if (proc->svcStart != 0) {
            int rc = ble_gattc_disc_all_chrs(connHandle, proc->svcStart, proc->svcEnd,
                                              gattcChrDiscCb, proc);
            if (rc != 0) {
                LOG_E(TAG, "ble_gattc_disc_all_chrs failed: %d", rc);
                dispatchFailure();
            }
        } else {
            LOG_W(TAG, "Service not found on remote device");
            dispatchFailure();
        }
    } else {
        LOG_E(TAG, "Service discovery error: %d", error->status);
        dispatchFailure();
    }

    return 0;
}

/**
 * \brief Read completion callback for GATT client operations.
 * \param connHandle Connection handle.
 * \param error Read status information.
 * \param attr Read attribute payload.
 * \param arg Optional user argument (unused).
 * \return `0` to finish callback handling.
 */
int gattcReadCb(uint16_t connHandle, const struct ble_gatt_error* error,
                 struct ble_gatt_attr* attr, void* arg) {
    (void)arg;
    auto* ctrl = BluetoothController::instance_;
    if (!ctrl) return 0;

    if (error->status == 0 && attr && attr->om) {
        uint16_t len = OS_MBUF_PKTLEN(attr->om);
        if (len > sizeof(s_gattAccessBuf)) len = sizeof(s_gattAccessBuf);
        ble_hs_mbuf_to_flat(attr->om, s_gattAccessBuf, len, nullptr);
        ctrl->charReadCallbacks_.notify(connHandle, attr->handle, s_gattAccessBuf, len);
    } else {
        LOG_E(TAG, "GATT read failed: %d", error->status);
        ctrl->charReadCallbacks_.notify(connHandle, 0, nullptr, 0);
    }

    return 0;
}

/**
 * \brief Long read callback: collects the value parts of a Read Blob sequence
 *        and reports the whole value once, or a failure as gattcReadCb() does.
 * \param connHandle Connection handle.
 * \param error Read status; BLE_HS_EDONE ends the sequence.
 * \param attr Value part at its offset.
 * \param arg The connection's GattClientProc.
 * \return `0` to continue the sequence.
 */
int gattcReadLongCb(uint16_t connHandle, const struct ble_gatt_error* error,
                     struct ble_gatt_attr* attr, void* arg) {
    auto* ctrl = BluetoothController::instance_;
    auto* proc = static_cast<GattClientProc*>(arg);
    if (!ctrl || !proc) return 0;

    if (error->status == 0 && attr && attr->om) {
        const uint16_t len = OS_MBUF_PKTLEN(attr->om);
        if (attr->offset + len > sizeof(proc->readLongBuf)) {
            proc->readLongOverflow = true;
        } else if (ble_hs_mbuf_to_flat(attr->om, proc->readLongBuf + attr->offset, len,
                                       nullptr) == 0) {
            proc->readLongLen = std::max<uint16_t>(proc->readLongLen, attr->offset + len);
        }
        return 0;
    }

    const uint16_t handle = proc->readLongHandle;
    proc->readLongHandle = 0;
    if (error->status == BLE_HS_EDONE && !proc->readLongOverflow) {
        ctrl->charReadCallbacks_.notify(connHandle, handle, proc->readLongBuf, proc->readLongLen);
    } else {
        LOG_E(TAG, "GATT long read failed: %d", error->status);
        ctrl->charReadCallbacks_.notify(connHandle, 0, nullptr, 0);
    }
    return 0;
}

/**
 * \brief Write completion callback for GATT client operations.
 * \param connHandle Connection handle.
 * \param error Write status information.
 * \param attr Written attribute metadata.
 * \param arg Optional user argument (unused).
 * \return `0` to finish callback handling.
 */
int gattcWriteCb(uint16_t connHandle, const struct ble_gatt_error* error,
                   struct ble_gatt_attr* attr, void* arg) {
    (void)arg;
    auto* ctrl = BluetoothController::instance_;
    if (!ctrl) return 0;

    uint16_t handle = attr ? attr->handle : 0;
    ctrl->writeCompleteCallbacks_.notify(connHandle, handle, error->status);

    return 0;
}

/**
 * \brief Central-role public API method implementations.
 */

/**
 * \brief Initiates a central-role connection to a remote BLE address.
 * \param addr Remote MAC address.
 * \param addrType Remote BLE address type.
 * \param timeoutMs Time the attempt waits for the peer to advertise.
 * \param keepAdvertising Keep advertising connectable while initiating.
 * \return `true` if connection initiation started successfully.
 */
bool BluetoothController::connect(const uint8_t* addr, uint8_t addrType, uint32_t timeoutMs,
                                  bool keepAdvertising) {
    if (!yieldBackgroundConnect()) return false;
    // Advertising would offer the freed slot to the next stranger.
    const bool full = connectionCount() >= MAX_CONNECTIONS;
    if (full && !evictStranger(false)) return false;
    return beginConnect(addr, addrType, timeoutMs, false, keepAdvertising && !full);
}

/**
 * \brief Initiates a central connection that gives way to connect() and to
 *        every scan.
 */
bool BluetoothController::connectInBackground(const uint8_t* addr, uint8_t addrType,
                                              uint32_t timeoutMs) {
    {
        cdc::core::RecursiveMutexGuard state(stateMutex_);
        if (scanning_ || ble_gap_conn_active()) return false;
    }
    if (connectionCount() >= MAX_CONNECTIONS && !evictStranger(true)) return false;
    return beginConnect(addr, addrType, timeoutMs, true, false);
}

bool BluetoothController::yieldBackgroundConnect() {
    {
        cdc::core::RecursiveMutexGuard state(stateMutex_);
        if (!enabled_ || !backgroundConnect_ || !ble_gap_conn_active()) return true;
        const int rc = ble_gap_conn_cancel();
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            LOG_W(TAG, "ble_gap_conn_cancel failed: %d", rc);
        }
        LOG_I(TAG, "Background connect cancelled");
    }
    // The host task ends the cancelled connect; it takes stateMutex_ on the way.
    for (uint32_t waited = 0; ble_gap_conn_active(); waited += kConnectCancelPollMs) {
        if (waited >= kConnectCancelTimeoutMs) {
            LOG_W(TAG, "Cancelled background connect still pending");
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(kConnectCancelPollMs));
    }
    return true;
}

bool BluetoothController::evictStranger(bool background) {
    // The callbacks and the pairing lock are not used under stateMutex_.
    uint16_t handles[MAX_CONNECTIONS];
    bool waiting[MAX_CONNECTIONS] = {};
    bool pairing[MAX_CONNECTIONS] = {};
    const uint8_t count = activeHandles(handles);
    for (uint8_t i = 0; i < count; i++) {
        waiting[i] = background && linkInUseCallbacks_.anyTrue(handles[i]);
        cdc::core::MutexGuard guard(pairingMutex_);
        pairing[i] = pairing_.waitsOn(handles[i]);
    }

    cdc::core::RecursiveMutexGuard state(stateMutex_);
    LinkClaim links[MAX_CONNECTIONS];
    const uint32_t now = monoMillis();
    for (uint8_t i = 0; i < count; i++) {
        const int8_t slot = findConnectionSlot(handles[i]);
        struct ble_gap_conn_desc desc = {};
        if (slot < 0 || ble_gap_conn_find(handles[i], &desc) != 0) continue;
        const ConnectionState& conn = connections_[slot];
        links[slot].incoming = conn.isPeripheral;
        links[slot].encrypted = desc.sec_state.encrypted;
        links[slot].bonded = desc.sec_state.bonded || isHostBonded(desc.peer_id_addr) ||
                             isBadgePeer(desc.peer_id_addr);
        // An accepted transfer marks its link for a badge pairing.
        links[slot].inUse = pairing[i] || conn.badgePairing;
        links[slot].waiting = waiting[i];
        links[slot].ageMs = now - conn.connectedMs;
    }
    const int victim = oldestStrangerLink(links, background ? kBackgroundEvictMinAgeMs : 0);
    if (victim < 0) {
        LOG_W(TAG, "Connect refused, every connection slot is in use");
        return false;
    }
    const uint16_t connHandle = connections_[victim].handle;
    const int rc = ble_gap_terminate(connHandle, BLE_ERR_REM_USER_CONN_TERM);
    if (rc != 0 && rc != BLE_HS_EALREADY && rc != BLE_HS_ENOTCONN) {
        LOG_W(TAG, "ble_gap_terminate failed: %d", rc);
        return false;
    }
    // The stack has room for the new link while this one winds down.
    releaseSlot(static_cast<int8_t>(victim));
    LOG_I(TAG, "Unsecured link on handle %d gives way to an own connect", connHandle);
    return true;
}

bool BluetoothController::beginConnect(const uint8_t* addr, uint8_t addrType, uint32_t timeoutMs,
                                       bool background, bool keepAdvertising) {
    if (!addr) return false;
    cdc::core::RecursiveMutexGuard state(stateMutex_);
    if (!enabled_ || !synced_) return false;
    if (connectionCount() >= MAX_CONNECTIONS) {
        LOG_W(TAG, "Connect refused, every connection slot is in use");
        return false;
    }

    // Unless kept, advertising pauses while the connection is initiated;
    // applyAdvertising() resumes it when the connect completes, fails or is
    // cancelled.
    connectPausesAdvertising_ = !keepAdvertising;
    if (!keepAdvertising && ble_gap_adv_active()) {
        ble_gap_adv_stop();
    }

    ble_addr_t bleAddr;
    bleAddr.type = addrType;
    memcpy(bleAddr.val, addr, 6);

    int rc = ble_gap_connect(ownAddrType_, &bleAddr, static_cast<int32_t>(timeoutMs), nullptr,
                             bleGapEventCallback, nullptr);
    if (rc != 0) {
        LOG_E(TAG, "ble_gap_connect failed: %d", rc);
        applyAdvertising();
        return false;
    }
    backgroundConnect_ = background;
    ++connectAttempt_;

    LOG_I(TAG, "Connecting to %02X:%02X:%02X:%02X:%02X:%02X%s",
          addr[5], addr[4], addr[3], addr[2], addr[1], addr[0], background ? " (background)" : "");
    return true;
}

/**
 * \brief Cancels an in-progress GAP connection attempt.
 */
void BluetoothController::cancelConnect() {
    if (!enabled_) return;
    int rc = ble_gap_conn_cancel();
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        LOG_W(TAG, "ble_gap_conn_cancel failed: %d", rc);
    }
}

/**
 * \brief Discovers a remote service by UUID on an active connection.
 * \param connHandle Connection handle.
 * \param uuid Target service UUID.
 * \return `true` if discovery request was accepted.
 */
GattClientProc* BluetoothController::clientProc(uint16_t connHandle) const {
    const int8_t slot = findConnectionSlot(connHandle);
    return slot < 0 ? nullptr : &s_clientProcs[slot];
}

bool BluetoothController::discoverServiceByUuid(uint16_t connHandle, const BleUuid& uuid) {
    if (!enabled_) return false;
    GattClientProc* proc = clientProc(connHandle);
    if (!proc) return false;

    std::memset(&proc->svc, 0, sizeof(proc->svc));
    proc->svc.uuid = uuid;
    proc->svcStart = 0;
    proc->svcEnd = 0;

    ble_uuid_any_t nimbleUuid;
    convertUuid(uuid, nimbleUuid);

    int rc = ble_gattc_disc_svc_by_uuid(connHandle, &nimbleUuid.u, gattcSvcDiscCb, proc);
    if (rc != 0) {
        LOG_E(TAG, "ble_gattc_disc_svc_by_uuid failed: %d", rc);
        return false;
    }

    LOG_I(TAG, "Service discovery started (connHandle=%d)", connHandle);
    return true;
}

/**
 * \brief Writes a remote characteristic value.
 * \param connHandle Connection handle.
 * \param attrHandle Characteristic value handle.
 * \param data Payload bytes to write.
 * \param len Payload length.
 * \param withResponse `true` for write-with-response, `false` otherwise.
 * \return `true` if write request was submitted successfully.
 */
bool BluetoothController::writeCharacteristic(uint16_t connHandle, uint16_t attrHandle,
                                               const uint8_t* data, uint16_t len,
                                               bool withResponse) {
    if (!enabled_ || !data || len == 0) return false;

    int rc;
    if (withResponse) {
        rc = ble_gattc_write_flat(connHandle, attrHandle, data, len,
                                   gattcWriteCb, nullptr);
    } else {
        // Write-without-response has no confirmation event. Do not invoke
        // writeCompleteCallback synchronously - modules treating that as a
        // TX confirmation would misreport delivery.
        rc = ble_gattc_write_no_rsp_flat(connHandle, attrHandle, data, len);
    }

    if (rc != 0) {
        LOG_E(TAG, "GATT write failed: %d", rc);
        return false;
    }

    return true;
}

/**
 * \brief Starts an asynchronous read of a remote characteristic.
 * \param connHandle Connection handle.
 * \param attrHandle Characteristic handle to read.
 * \return `true` if read request was submitted.
 */
bool BluetoothController::readCharacteristic(uint16_t connHandle, uint16_t attrHandle) {
    if (!enabled_) return false;

    int rc = ble_gattc_read(connHandle, attrHandle, gattcReadCb, nullptr);
    if (rc != 0) {
        LOG_E(TAG, "ble_gattc_read failed: %d", rc);
        return false;
    }

    return true;
}

/**
 * \brief Starts a long read (Read Blob sequence) of a remote attribute.
 * \param connHandle Connection handle.
 * \param attrHandle Attribute handle to read.
 * \return `true` if the read was submitted; false while another long read of
 *         the connection runs.
 */
bool BluetoothController::readLongCharacteristic(uint16_t connHandle, uint16_t attrHandle) {
    if (!enabled_ || attrHandle == 0) return false;
    GattClientProc* proc = clientProc(connHandle);
    if (!proc || proc->readLongHandle != 0) return false;
    proc->readLongHandle = attrHandle;
    proc->readLongLen = 0;
    proc->readLongOverflow = false;
    int rc = ble_gattc_read_long(connHandle, attrHandle, 0, gattcReadLongCb, proc);
    if (rc != 0) {
        proc->readLongHandle = 0;
        LOG_E(TAG, "ble_gattc_read_long failed: %d", rc);
        return false;
    }
    return true;
}

/**
 * \brief Enables notifications by writing the CCCD.
 * \param connHandle Connection handle.
 * \param cccdHandle CCCD attribute handle.
 * \return `true` if CCCD write request was submitted.
 */
bool BluetoothController::enableNotifications(uint16_t connHandle, uint16_t cccdHandle) {
    if (!enabled_) return false;

    uint8_t val[2] = { 0x01, 0x00 };
    int rc = ble_gattc_write_flat(connHandle, cccdHandle, val, sizeof(val),
                                   gattcWriteCb, nullptr);
    if (rc != 0) {
        LOG_E(TAG, "Enable notifications failed: %d", rc);
        return false;
    }

    LOG_I(TAG, "Notifications enabled (cccd=%d)", cccdHandle);
    return true;
}

/**
 * \brief Descriptor discovery callback for subscribeToCharacteristic().
 *
 * Collects the CCCD (0x2902) handle; on completion writes it via
 * enableNotifications(), falling back to valueHandle + 1 when the search
 * found no CCCD.
 * \param connHandle Connection handle.
 * \param error NimBLE discovery status.
 * \param chr_val_handle Value handle the descriptor belongs to.
 * \param dsc Discovered descriptor (valid while status == 0).
 * \param arg Optional user argument (unused).
 * \return `0` to continue callback processing.
 */
int gattcDscDiscCb(uint16_t connHandle, const struct ble_gatt_error* error,
                    uint16_t chr_val_handle, const struct ble_gatt_dsc* dsc, void* arg) {
    (void)chr_val_handle;
    auto* ctrl = BluetoothController::instance_;
    auto* proc = static_cast<GattClientProc*>(arg);
    if (!ctrl || !proc) return 0;

    if (error->status == 0 && dsc) {
        // The search runs to the service end. A characteristic that notifies
        // carries a CCCD, so the first CCCD after its value handle is its own.
        if (dsc->uuid.u.type == BLE_UUID_TYPE_16 && dsc->uuid.u16.value == BLE_GATT_DSC_CLT_CFG_UUID16 &&
            proc->subCccdHandle == 0) {
            proc->subCccdHandle = dsc->handle;
        }
        return 0;
    }

    // Discovery finished (BLE_HS_EDONE) or failed: write whatever we found.
    uint16_t cccd = proc->subCccdHandle;
    if (cccd == 0) {
        cccd = static_cast<uint16_t>(proc->subValueHandle + 1);
        LOG_W(TAG, "No CCCD found for handle %d, falling back to %d", proc->subValueHandle, cccd);
    }
    proc->subValueHandle = 0;
    proc->subCccdHandle = 0;
    ctrl->enableNotifications(connHandle, cccd);
    return 0;
}

/**
 * \brief Subscribes to notifications on a characteristic by value handle.
 * \param connHandle Connection handle.
 * \param valueHandle Characteristic value handle from discovery.
 * \return `true` if the descriptor search (or fallback write) was initiated.
 */
bool BluetoothController::subscribeToCharacteristic(uint16_t connHandle, uint16_t valueHandle) {
    if (!enabled_ || valueHandle == 0) return false;

    // The descriptor range ends where the connection's last-discovered service
    // ends; without a prior service discovery there is no bound, so use the +1
    // heuristic.
    GattClientProc* proc = clientProc(connHandle);
    if (!proc || proc->svcEnd == 0 || valueHandle >= proc->svcEnd) {
        return enableNotifications(connHandle, static_cast<uint16_t>(valueHandle + 1));
    }
    if (proc->subValueHandle != 0) return false;

    proc->subValueHandle = valueHandle;
    proc->subCccdHandle = 0;
    int rc = ble_gattc_disc_all_dscs(connHandle, valueHandle, proc->svcEnd, gattcDscDiscCb, proc);
    if (rc != 0) {
        LOG_E(TAG, "ble_gattc_disc_all_dscs failed: %d", rc);
        proc->subValueHandle = 0;
        return enableNotifications(connHandle, static_cast<uint16_t>(valueHandle + 1));
    }
    return true;
}

/**
 * \brief Terminates a specific BLE connection handle.
 * \param connHandle Connection handle to terminate.
 */
void BluetoothController::disconnectHandle(uint16_t connHandle) {
    if (!enabled_) return;
    int rc = ble_gap_terminate(connHandle, BLE_ERR_REM_USER_CONN_TERM);
    if (rc != 0 && rc != BLE_HS_EALREADY && rc != BLE_HS_ENOTCONN) {
        LOG_W(TAG, "ble_gap_terminate failed: %d", rc);
    }
}

IBluetoothController::ListenerToken
BluetoothController::addServiceDiscoveryCallback(ServiceDiscoveryCallback cb) {
    return svcDiscoveryCallbacks_.add(cb);
}
IBluetoothController::ListenerToken
BluetoothController::addCharacteristicReadCallback(CharacteristicReadCallback cb) {
    return charReadCallbacks_.add(cb);
}
IBluetoothController::ListenerToken
BluetoothController::addNotificationCallback(NotificationCallback cb) {
    return notifyCallbacks_.add(cb);
}
IBluetoothController::ListenerToken
BluetoothController::addWriteCompleteCallback(WriteCompleteCallback cb) {
    return writeCompleteCallbacks_.add(cb);
}

void BluetoothController::removeServiceDiscoveryCallback(ListenerToken t) {
    svcDiscoveryCallbacks_.remove(t);
}
void BluetoothController::removeCharacteristicReadCallback(ListenerToken t) {
    charReadCallbacks_.remove(t);
}
void BluetoothController::removeNotificationCallback(ListenerToken t) {
    notifyCallbacks_.remove(t);
}
void BluetoothController::removeWriteCompleteCallback(ListenerToken t) {
    writeCompleteCallbacks_.remove(t);
}

void BluetoothController::setServiceDiscoveryCallback(ServiceDiscoveryCallback cb) {
    svcDiscoveryCallbacks_.replace(cb);
}
void BluetoothController::setCharacteristicReadCallback(CharacteristicReadCallback cb) {
    charReadCallbacks_.replace(cb);
}
void BluetoothController::setNotificationCallback(NotificationCallback cb) {
    notifyCallbacks_.replace(cb);
}
void BluetoothController::setWriteCompleteCallback(WriteCompleteCallback cb) {
    writeCompleteCallbacks_.replace(cb);
}

/**
 * \brief Returns the singleton Bluetooth controller instance.
 * \return Pointer to the global `IBluetoothController` implementation.
 */
IBluetoothController* getBluetoothControllerInstance() {
    static BluetoothController* g_bluetoothController = new BluetoothController();
    return g_bluetoothController;
}

} // namespace cdc::hal

#else // NimBLE not enabled - stub implementation

#include "esp_mac.h"
#include <algorithm>
#include <cstring>

namespace cdc::hal {

/// \brief Length of a Bluetooth device address in bytes.
static constexpr size_t kBleAddrLen = 6;

/**
 * Stub Bluetooth Controller when NimBLE is not enabled
 */
class BluetoothControllerStub : public IBluetoothController {
public:
    /**
     * \brief Initializes stub controller state.
     * \return Always `true`.
     */
    bool init() override {
        LOG_W(TAG, "Bluetooth disabled (NimBLE not configured)");
        state_ = core::ServiceState::INITIALIZED;
        return true;
    }
    /**
     * \brief Starts stub controller state.
     * \return Always `true`.
     */
    bool start() override {
        state_ = core::ServiceState::STARTED;
        return true;
    }
    void stop() override { state_ = core::ServiceState::STOPPED; }
    core::ServiceState getState() const override { return state_; }
    const char* getName() const override { return "bluetooth"; }

    bool enable() override {
        LOG_W(TAG, "Cannot enable - NimBLE not configured in sdkconfig");
        return false;
    }
    void disable() override {}
    bool isEnabled() const override { return false; }
    /**
     * \brief Returns the eFuse BT MAC address, least significant byte first.
     * \param mac Output MAC buffer.
     * \return `true` if the address was written.
     */
    bool getMacAddress(uint8_t* mac) const override {
        if (!mac || esp_read_mac(mac, ESP_MAC_BT) != ESP_OK) return false;
        std::reverse(mac, mac + kBleAddrLen);
        return true;
    }
    /**
     * \brief Stores requested device name in local stub buffer.
     * \param name Device name string.
     */
    void setDeviceName(const char* name) override {
        if (name) {
            strncpy(deviceName_, name, sizeof(deviceName_) - 1);
        }
    }
    const char* getDeviceName() const override { return deviceName_; }
    bool isConnected() const override { return false; }
    void disconnect() override {}
    int8_t getRssi() const override { return 0; }

private:
    core::ServiceState state_ = core::ServiceState::UNINITIALIZED;
    char deviceName_[32] = "CDC Badge";
};

static BluetoothControllerStub g_bluetoothController;

/**
 * \brief Returns singleton Bluetooth stub when NimBLE is unavailable.
 * \return Pointer to stub controller.
 */
IBluetoothController* getBluetoothControllerInstance() {
    return &g_bluetoothController;
}

} // namespace cdc::hal

#endif // CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
