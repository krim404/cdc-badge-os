#pragma once

#include "cdc_core/IService.h"
#include "cdc_hal/RssiTrack.h"
#if FEATURE_AGENT_DEBUG
#include "cdc_core/JsonWriter.h"
#endif
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>

namespace cdc::hal {

/// Digits of a pairing passkey; passkeys are 000000 to 999999 (Core Spec Vol 3, Part H, 2.3.5.3).
inline constexpr uint8_t PASSKEY_DIGITS = 6;
inline constexpr uint32_t PASSKEY_RANGE = 1000000;

/// Size of a BLE address as text, "AA:BB:CC:DD:EE:FF" with its terminator.
inline constexpr size_t BLE_ADDR_TEXT_SIZE = 18;

/** Writes a BLE address (least significant byte first) as text. */
inline void formatBleAddr(const uint8_t addr[6], char (&out)[BLE_ADDR_TEXT_SIZE]) {
    snprintf(out, sizeof(out), "%02X:%02X:%02X:%02X:%02X:%02X",
             addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
}

/**
 * BLE scan result with raw advertising data for module-specific parsing
 */
struct BleScanResult {
    char name[32];
    uint8_t mac[6];
    uint8_t addrType;          // 0=public, 1=random
    int8_t rssi;               // dBm of the latest packet
    uint8_t advData[31];       // AD structures of the latest advertising PDU (no scan response)
    uint8_t advDataLen;
    uint32_t lastSeenMs;       // Monotonic milliseconds of the latest packet
    bool badge;                // Advertises the badge service (IBluetoothController::setBadgeService())
};

/**
 * Bonded (paired) peer identity, stack-independent.
 */
struct BleBondInfo {
    uint8_t addr[6];           // Identity address
    uint8_t addrType;          // 0=public, 1=random
    bool connected;            // Currently in an active connection
};

/**
 * Known badge: a badge-to-badge transfer peer with a stored bond.
 */
struct KnownBadgeInfo {
    uint8_t addr[6];           // Identity address
    uint8_t addrType;          // 0=public, 1=random
    char name[32];             // Name at its first transfer, UTF-8, untrusted
    int64_t lastSeen;          // Last transfer, seconds since the epoch; 0 = clock was unset
    bool seenRecently;         // Sighted within KNOWN_BADGE_RECENT_S (scan, search or transfer)
};

/**
 * Stack-independent BLE UUID (no NimBLE/Bluedroid dependency)
 */
struct BleUuid {
    enum Type : uint8_t { UUID_16 = 0, UUID_128 = 1 };
    Type type;
    union {
        uint16_t u16;
        uint8_t u128[16];
    };

    static BleUuid from16(uint16_t v) {
        BleUuid u;
        u.type = UUID_16;
        // u16 and u128 alias in the union: zero first, then set the value
        std::memset(u.u128, 0, sizeof(u.u128));
        u.u16 = v;
        return u;
    }

    static BleUuid from128(const uint8_t v[16]) {
        BleUuid u;
        u.type = UUID_128;
        std::memcpy(u.u128, v, 16);
        return u;
    }

    bool operator==(const BleUuid& other) const {
        if (type != other.type) return false;
        if (type == UUID_16) return u16 == other.u16;
        return std::memcmp(u128, other.u128, 16) == 0;
    }
};

/**
 * Stack-independent GATT characteristic property flags
 * Values match BLE spec (Vol 3, Part G, 3.3.1.1)
 */
namespace GattProp {
    constexpr uint8_t READ         = 0x02;
    constexpr uint8_t WRITE_NO_RSP = 0x04;
    constexpr uint8_t WRITE        = 0x08;
    constexpr uint8_t NOTIFY       = 0x10;
    constexpr uint8_t INDICATE     = 0x20;
}

/**
 * Stack-independent GATT attribute permission flags
 */
namespace GattPerm {
    constexpr uint8_t READ         = 0x01;
    constexpr uint8_t WRITE        = 0x02;
    // An encrypted link means an authenticated LE Secure Connections pairing with a 128-bit key.
    constexpr uint8_t READ_ENC     = 0x04;  // Read requires an encrypted link; notifications and indications require a secure bonded link
    constexpr uint8_t WRITE_ENC    = 0x08;  // Requires an encrypted link (pairing)
    constexpr uint8_t HOST_ONLY    = 0x10;  // Reads and writes require a secure link to a bonded host (never a known badge or a device the badge connected to)
}

/**
 * GATT write callback for characteristic writes
 */
using GattWriteCallback = std::function<int(uint16_t connHandle, uint16_t attrHandle,
                                             const uint8_t* data, uint16_t len)>;

/**
 * GATT read callback for characteristic reads
 */
using GattReadCallback = std::function<int(uint16_t connHandle, uint16_t attrHandle,
                                            uint8_t* buf, uint16_t* len)>;

/**
 * GATT descriptor type identifiers used by GattDescriptor.kind
 */
enum class GattDescriptorKind : uint8_t {
    NONE = 0,
    REPORT_REFERENCE = 1,   // 0x2908 - HID Report Reference (2 bytes: reportId, reportType)
};

/**
 * GATT descriptor definition attached to a characteristic.
 * Only well-known descriptors are modeled; arbitrary descriptors are not supported.
 */
struct GattDescriptor {
    GattDescriptorKind kind;
    uint8_t data[4];           // Descriptor value bytes
    uint8_t dataLen;           // Number of valid bytes in data
};

/**
 * GATT characteristic definition for service registration
 */
struct GattCharacteristic {
    BleUuid uuid;
    uint8_t properties;        // GattProp flags
    uint8_t permissions;       // GattPerm flags
    uint16_t* valueHandle;     // Output: handle assigned by stack
    GattWriteCallback onWrite;
    GattReadCallback onRead;
    const GattDescriptor* descriptors = nullptr;  // Optional descriptor list
    uint8_t numDescriptors = 0;
};

/**
 * GATT service definition for registration via registerGattService()
 */
struct GattServiceDef {
    BleUuid uuid;
    GattCharacteristic* characteristics;
    uint8_t numCharacteristics;
};

/**
 * Bluetooth Controller Interface
 * Handles BLE stack initialization, power control, scanning and advertising
 */
class IBluetoothController : public core::IService {
public:
    virtual ~IBluetoothController() = default;

    /**
     * Opaque listener token returned by add*Callback() methods.
     * Pass to the matching remove*Callback() to unregister.
     *
     * Listeners may be added and removed from any task, also from inside a
     * callback. Callbacks run on the NimBLE host task (link-in-use callbacks on
     * the esp_timer task) without a controller lock held. A dispatch running
     * on another task may still call a callback once after its remove*Callback()
     * returned.
     */
    using ListenerToken = uint16_t;
    static constexpr ListenerToken INVALID_LISTENER = 0xFFFF;

    /** Connection handle that names no connection. */
    static constexpr uint16_t NO_CONNECTION = 0xFFFF;

    // GATT server limits (single source of truth for the controller and any
    // caller validating a service before registerGattService()).
    static constexpr uint8_t MAX_REGISTERED_SERVICES = 7;
    static constexpr uint8_t MAX_CHARS_PER_SERVICE   = 8;

    // === Power Control ===

    /**
     * Enable Bluetooth (initialize BLE stack)
     * @return true if successfully enabled
     */
    virtual bool enable() = 0;

    /**
     * Disable Bluetooth (shutdown BLE stack to save power). A stack that fails
     * to shut down leaves the service in ServiceState::ERROR; enable() then
     * fails until the badge restarts.
     */
    virtual void disable() = 0;

    /**
     * \brief Signals that system startup is complete.
     *
     * Before this is called, enable() only records the request and defers the
     * actual stack bring-up. This lets every GATT service registered during boot
     * commit together in a single NimBLE start, so advertising begins once with
     * the complete service-UUID set instead of racing per-module restarts.
     */
    virtual void notifySystemReady() {}

    /**
     * Check if Bluetooth is currently enabled
     */
    virtual bool isEnabled() const = 0;

    // === Device Info ===

    /**
     * Get the Bluetooth MAC address, least significant byte first like every
     * BLE address in this interface (print mac[5] first), whether BLE is on
     * or off
     * @param mac Output buffer (6 bytes)
     * @return true if address retrieved successfully
     */
    virtual bool getMacAddress(uint8_t* mac) const = 0;

    /**
     * Set device name for BLE advertising
     * @param name Device name (null-terminated)
     */
    virtual void setDeviceName(const char* name) = 0;

    /**
     * Get device name
     */
    virtual const char* getDeviceName() const = 0;

    // === Connection ===

    /**
     * Check if a device is currently connected
     */
    virtual bool isConnected() const = 0;

    /** Connections in both roles together; with all in use the badge stops advertising. */
    static constexpr uint8_t MAX_CONNECTIONS = 2;

    /**
     * Number of active connections
     */
    virtual uint8_t connectionCount() const { return isConnected() ? 1 : 0; }

    /**
     * Disconnect current connection if any
     */
    virtual void disconnect() = 0;

    /**
     * Get RSSI of connected device
     * @return RSSI in dBm, or 0 if not connected
     */
    virtual int8_t getRssi() const = 0;

    /**
     * Get connected device name
     * @param buf Output buffer
     * @param bufLen Buffer size
     * @return true if connected and name retrieved
     */
    virtual bool getConnectedDeviceName(char* buf, size_t bufLen) const { (void)buf; (void)bufLen; return false; }

    /**
     * Maximum number of bonded peers retained/returned. Single source of truth
     * for both the controller's bond store and any caller-side buffers.
     * A new bond beyond this count evicts the oldest one.
     */
    static constexpr uint8_t MAX_BONDED_DEVICES = 5;

    /**
     * Get number of bonded (paired) devices
     */
    virtual uint8_t getBondedDeviceCount() const { return 0; }

    /**
     * Enumerate bonded (paired) peers into a caller-provided buffer. Known
     * badges are not listed.
     * @param out Output array of BleBondInfo
     * @param maxCount Capacity of the output array
     * @return Number of bonds written, 0 while BLE is off
     */
    virtual uint8_t getBondedDevices(BleBondInfo* out, uint8_t maxCount) const {
        (void)out; (void)maxCount;
        return 0;
    }

    // === Advertising ===

    /**
     * Want BLE advertising (the default) and (re)start it with the current
     * payload. Wanted advertising runs whenever BLE is up and a connection
     * slot is free; a scan without keepAdvertising and a central connect
     * attempt pause it, and it resumes after every connect, disconnect and
     * scan end.
     */
    virtual void startAdvertising() {}

    /**
     * Stop BLE advertising and keep it off until startAdvertising()
     */
    virtual void stopAdvertising() {}

    /**
     * Check if currently advertising; false while Bluetooth is off
     */
    virtual bool isAdvertising() const { return false; }

    /**
     * Reasons for the fast advertising interval, bits of setFastAdvertising().
     * Without any reason the badge advertises at the slow interval.
     */
    enum FastAdvertisingReason : uint8_t {
        FAST_ADV_TRANSFER = 1u << 0,  ///< Badge-to-badge discovery or transfer runs
        FAST_ADV_SERIAL   = 1u << 1,  ///< BLE serial console service registered
        FAST_ADV_HID      = 1u << 2,  ///< BLE HID keyboard discoverable or waiting for its bonded host
    };

    /**
     * Requests or withdraws the fast advertising interval for one reason. A
     * change of the interval restarts running advertising.
     * @param reason One FastAdvertisingReason bit
     * @param on true while the reason applies
     */
    virtual void setFastAdvertising(uint8_t reason, bool on) { (void)reason; (void)on; }

    /**
     * Register a service UUID to advertise; one that does not fit into the
     * advertising PDU goes into the scan response.
     * Enables remote devices to discover services before connecting.
     * @param uuid Service UUID to advertise
     * @return true if registered (max 4 UUIDs)
     */
    virtual bool addAdvertisingUuid(const BleUuid& uuid) { (void)uuid; return false; }

    /**
     * Remove a service UUID from advertising scan response.
     * @param uuid Service UUID to remove
     */
    virtual void removeAdvertisingUuid(const BleUuid& uuid) { (void)uuid; }

    /**
     * Name the 128-bit service by which badges find each other. Registered
     * with addAdvertisingUuid(), it always goes into the advertising PDU,
     * ahead of every other 128-bit UUID. Scan results mark its advertisers
     * (BleScanResult::badge) and keep them when more devices are in range than
     * MAX_SCAN_RESULTS.
     * @param uuid Service UUID; it is not advertised by this call
     */
    virtual void setBadgeService(const BleUuid& uuid) { (void)uuid; }

    /**
     * Set manufacturer-specific data in advertising scan response.
     * Used for module-specific broadcast data (e.g., vCard minicard).
     * @param companyId Bluetooth company ID (0xFFFF for testing)
     * @param data Payload data
     * @param len Payload length (max ~27 bytes)
     * @return true if set successfully
     */
    virtual bool setAdvertisingManufacturerData(uint16_t companyId,
                                                 const uint8_t* data, uint16_t len) {
        (void)companyId; (void)data; (void)len;
        return false;
    }

    /**
     * Clear manufacturer data from advertising
     */
    virtual void clearAdvertisingManufacturerData() {}

    /**
     * Set the GAP Appearance value advertised in the primary PDU.
     * Lets HOGP hosts categorize the device (e.g. 0x03C1 = HID Keyboard).
     * @param appearance Appearance value, or 0 to advertise none
     */
    virtual void setAppearance(uint16_t appearance) { (void)appearance; }

    // === Scanning ===

    /**
     * Maximum number of scan results retained/returned. Single source of truth
     * for both the controller's result buffer and any caller-side buffers.
     */
    static constexpr uint8_t MAX_SCAN_RESULTS = 64;

    /**
     * Start BLE scan
     * @param durationMs Scan duration in milliseconds; 0 scans continuously until stopScan().
     * @param keepAdvertising If true, advertising keeps running during the scan
     *        (Peripheral + Observer multi-role); otherwise it pauses until the
     *        scan ends or stopScan() is called.
     * @return true if scan started; a running background scan
     *         (startBackgroundScan()) is ended first, any other running scan
     *         refuses the start
     */
    virtual bool startScan(uint32_t durationMs = 5000, bool keepAdvertising = false) {
        (void)durationMs; (void)keepAdvertising; return false;
    }

    /**
     * Start a background scan: advertising keeps running, the cached results
     * are replaced as by startScan(), and a later startScan() ends it.
     * @param durationMs Scan duration in milliseconds, greater than 0
     * @return true if scan started; false while any scan runs
     */
    virtual bool startBackgroundScan(uint32_t durationMs) { (void)durationMs; return false; }

    /**
     * Stop the running scan if it is a background scan; any other scan keeps
     * running
     */
    virtual void stopBackgroundScan() {}

    /**
     * Stop ongoing scan
     */
    virtual void stopScan() {}

    /**
     * Check if scan is complete
     */
    virtual bool isScanComplete() const { return true; }

    /**
     * Get scan results, badges first
     * @param results Output array
     * @param maxResults Maximum results to return
     * @return Number of results
     */
    virtual uint8_t getScanResults(BleScanResult* results, uint8_t maxResults) { (void)results; (void)maxResults; return 0; }

    /**
     * Record the RSSI of every advertising packet from \p addr during any
     * scan, also when the scan result cache is full. One address at a time:
     * a start replaces the tracked address and drops its samples.
     * @param addr Address in the byte order of BleScanResult::mac
     */
    virtual void trackStart(const uint8_t addr[6]) { (void)addr; }

    /**
     * Stop tracking and drop the recorded samples
     */
    virtual void trackStop() {}

    /**
     * Move the recorded samples to \p out, oldest first. The newest
     * RssiTrack::kCapacity are kept; samples beyond \p maxCount stay.
     * @param out Output array
     * @param maxCount Capacity of \p out
     * @return Number of samples written
     */
    virtual size_t trackTake(RssiSample* out, size_t maxCount) { (void)out; (void)maxCount; return 0; }

    // === Pairing Callbacks ===
    //
    // One pairing at a time waits for the user: a request that arrives while
    // another waits is refused. A waiting pairing ends when the user answers it
    // with respondToPairing() or when the pairing completes, fails or its link
    // drops.

    /**
     * Passkey Entry callback: the peer has a keyboard, the badge displays the
     * passkey. Show the passkey; the user types it into the peer and accepts
     * with respondToPairing().
     */
    using PasskeyCallback = std::function<void(uint16_t connHandle, uint32_t passkey)>;
    using AuthCompleteCallback = std::function<void(bool success)>;

    /**
     * Set the callback for a passkey to display during pairing. Without one,
     * Passkey Entry pairing is refused.
     */
    virtual void setPasskeyCallback(PasskeyCallback cb) { (void)cb; }

    /**
     * Set the callback for the end of a link's authentication: pairing or bond
     * restore completed (`true`) or failed, timed out or lost its link (`false`).
     */
    virtual void setAuthCompleteCallback(AuthCompleteCallback cb) { (void)cb; }

    /**
     * Numeric comparison callback for secure pairing.
     * Called when a connecting device requires confirmation.
     * Display the passkey and let the user accept/reject.
     */
    using NumericComparisonCallback = std::function<void(uint16_t connHandle, uint32_t passkey)>;

    /**
     * Register a numeric-comparison pairing callback.
     * Multiple listeners are supported. Only the first listener that calls
     * respondToPairing() will succeed; later responses are no-ops.
     * \return Token usable with removeNumericComparisonCallback(), or INVALID_LISTENER on overflow.
     */
    virtual ListenerToken addNumericComparisonCallback(NumericComparisonCallback cb) {
        (void)cb;
        return INVALID_LISTENER;
    }

    /**
     * Unregister a numeric-comparison callback previously added via add*().
     */
    virtual void removeNumericComparisonCallback(ListenerToken token) { (void)token; }

    /**
     * Replace every numeric-comparison listener with `cb`: clears the list,
     * then adds `cb` as with addNumericComparisonCallback().
     */
    virtual void setNumericComparisonCallback(NumericComparisonCallback cb) { (void)cb; }

    /**
     * Answer the waiting pairing request (numeric comparison or passkey). The
     * answer counts only while that request still waits; otherwise it is ignored.
     * @param connHandle Connection handle from the callback
     * @param code Code from the callback, as shown to the user
     * @param accept true to accept, false to reject
     */
    virtual void respondToPairing(uint16_t connHandle, uint32_t code, bool accept) {
        (void)connHandle; (void)code; (void)accept;
    }

    /**
     * Whether the pairing request of a connection with this code still waits
     * for the user's answer.
     */
    virtual bool isPairingPending(uint16_t connHandle, uint32_t code) const {
        (void)connHandle; (void)code; return false;
    }

    /**
     * Called when link encryption is established or fails on a connection.
     * status == 0 means the link is now encrypted and MITM-authenticated;
     * an unauthenticated link is reported as a failure.
     */
    using EncChangeCallback = std::function<void(uint16_t connHandle, int status)>;

    /**
     * Register a callback for encryption-change events (multi-listener).
     * \return Token usable with removeEncryptionChangeCallback(), or INVALID_LISTENER on overflow.
     */
    virtual ListenerToken addEncryptionChangeCallback(EncChangeCallback cb) {
        (void)cb; return INVALID_LISTENER;
    }

    /**
     * Unregister a previously added encryption-change callback.
     */
    virtual void removeEncryptionChangeCallback(ListenerToken token) { (void)token; }

    /**
     * Asked when an unencrypted peripheral link was idle (no ATT read, write,
     * subscription or notification) for the idle timeout and no pairing on it
     * waits for the user. Returns true to keep the link, for example while it
     * carries a transfer session. Called from the esp_timer task.
     */
    using LinkInUseCallback = std::function<bool(uint16_t connHandle)>;

    /**
     * Register a link-in-use callback (multi-listener). Without a callback that
     * keeps it, an idle unencrypted peripheral link is disconnected.
     * \return Token usable with removeLinkInUseCallback(), or INVALID_LISTENER on overflow.
     */
    virtual ListenerToken addLinkInUseCallback(LinkInUseCallback cb) {
        (void)cb; return INVALID_LISTENER;
    }

    /**
     * Unregister a previously added link-in-use callback.
     */
    virtual void removeLinkInUseCallback(ListenerToken token) { (void)token; }

    /** Answers whether an identity address belongs to a BLE client device. */
    using ClientDeviceCheck = std::function<bool(const uint8_t addr[6], uint8_t addrType)>;

    /**
     * Set the check that tells client devices (devices the badge uses as
     * central) from hosts. A client device never counts as a host, also when
     * it connects to the badge, and cannot pair as one. The check runs on any
     * task with controller locks held: it must be quick and must not call the
     * controller. Set once at boot, before BLE is up.
     */
    virtual void setClientDeviceCheck(ClientDeviceCheck check) { (void)check; }

    /**
     * Initiate link encryption / pairing as central on an existing connection.
     * Triggers the configured pairing flow (e.g. numeric comparison). Used to
     * upgrade a connection to an encrypted link on demand. On a link the badge
     * opened, a pairing is refused until this ran.
     * @param connHandle Connection handle
     * @param passkeyOnly true to refuse every pairing on the connection that
     *        is not Passkey Entry, for a peer the user types the code on; it
     *        lasts until the link drops
     * @return true if the security procedure was started
     */
    virtual bool initiateSecurity(uint16_t connHandle, bool passkeyOnly = false) {
        (void)connHandle; (void)passkeyOnly; return false;
    }

    /**
     * Make pairing on a connection a badge pairing: its bond goes to the
     * known-badge store, never to the host bond store, and stays pending
     * until commitKnownBadge() or the end of the link. Call before the
     * pairing starts; the mark lasts until the link drops. While such a link
     * is connected, pairings exchange no identity keys and a pairing of any
     * other connection is refused.
     * @param connHandle Connection handle
     * @return false if the connection does not exist
     */
    virtual bool setBadgePairing(uint16_t connHandle) { (void)connHandle; return false; }

    /** Reasons for the host pairing mode, bits of setHostPairing(). */
    enum HostPairingReason : uint8_t {
        HOST_PAIRING_MENU = 1u << 0,  ///< The pairing mode screen is open
        HOST_PAIRING_HID  = 1u << 1,  ///< The BLE HID keyboard presents itself to new hosts
    };

    /**
     * Opens or closes the host pairing mode for one reason. Without any
     * reason a pairing a connected central starts is refused, unless its link
     * is a badge pairing. A pairing the badge starts as central
     * (initiateSecurity()) is not affected.
     * @param reason One HostPairingReason bit
     * @param on true while the reason applies
     */
    virtual void setHostPairing(uint8_t reason, bool on) { (void)reason; (void)on; }

    /**
     * Whether the host pairing mode is open for a reason. HOST_PAIRING_HID
     * ends by itself once a new host is bonded.
     */
    virtual bool isHostPairing(uint8_t reason) const { (void)reason; return false; }

    /**
     * Whether pairing on a connection is a badge pairing (setBadgePairing()).
     * @param connHandle Connection handle
     * @return true for such a connection
     */
    virtual bool isBadgePairing(uint16_t connHandle) const { (void)connHandle; return false; }

    /**
     * Whether a connection is a link this badge opened as central to a peer
     * address, as passed to connect().
     * @param connHandle Connection handle
     * @param addr 6-byte peer address
     * @param addrType Address type (0=public, 1=random)
     * @return true for such a link
     */
    virtual bool isCentralLinkTo(uint16_t connHandle, const uint8_t addr[6],
                                 uint8_t addrType) const {
        (void)connHandle; (void)addr; (void)addrType; return false;
    }

    /**
     * Resolve the identity address of a connected peer.
     * @param connHandle Connection handle
     * @param addr Output 6-byte address
     * @param addrType Output address type (0=public, 1=random)
     * @return true if the peer address was resolved
     */
    virtual bool getPeerIdAddr(uint16_t connHandle, uint8_t addr[6], uint8_t* addrType) const {
        (void)connHandle; (void)addr; (void)addrType; return false;
    }

    // === Connection Callbacks (multi-listener) ===

    using ConnectionCallback = std::function<void(uint16_t connHandle)>;
    using DisconnectionCallback = std::function<void(uint16_t connHandle, int reason)>;

    /**
     * Register a callback for device connection events.
     * Multiple callbacks are supported (up to 4).
     * \return Token usable with removeConnectionCallback(), or INVALID_LISTENER on overflow.
     */
    virtual ListenerToken addConnectionCallback(ConnectionCallback cb) { (void)cb; return INVALID_LISTENER; }

    /**
     * Register a callback for device disconnection events.
     * Multiple callbacks are supported (up to 4).
     * \return Token usable with removeDisconnectionCallback(), or INVALID_LISTENER on overflow.
     */
    virtual ListenerToken addDisconnectionCallback(DisconnectionCallback cb) { (void)cb; return INVALID_LISTENER; }

    /**
     * Unregister a previously added connection callback.
     */
    virtual void removeConnectionCallback(ListenerToken token) { (void)token; }

    /**
     * Unregister a previously added disconnection callback.
     */
    virtual void removeDisconnectionCallback(ListenerToken token) { (void)token; }

    // === Known badges ===
    // Badge-to-badge transfer peers with a stored bond, kept apart from the
    // host bonds: they never count against MAX_BONDED_DEVICES, never appear in
    // getBondedDevices() and never count as a bonded peer for notifications.
    // Persisted across restarts, also while BLE is off.

    /** Known badges kept; a further one evicts the one seen longest ago. */
    static constexpr uint8_t MAX_KNOWN_BADGES = 32;

    /**
     * A known badge sighted within this many seconds counts as seen recently:
     * the send picker offers it while it is out of range (asleep).
     */
    static constexpr uint32_t KNOWN_BADGE_RECENT_S = 60 * 60;

    /**
     * Record a sighting of an address; a known badge counts as seen recently
     * for KNOWN_BADGE_RECENT_S. Any other address is ignored.
     */
    virtual void noteKnownBadgeSeen(const uint8_t addr[6], uint8_t addrType) {
        (void)addr; (void)addrType;
    }

    /**
     * Whether a connection is encrypted with the stored key of a known badge.
     * @param connHandle Connection handle
     * @param name Receives the stored name (UTF-8, untrusted), may be nullptr
     * @param nameSize Size of \p name
     */
    virtual bool isKnownBadgeLink(uint16_t connHandle, char* name, size_t nameSize) const {
        (void)connHandle; (void)name; (void)nameSize; return false;
    }

    /**
     * Whether an identity address is a known badge whose stored key is in use,
     * false while it pairs again.
     * @param name Receives the stored name (UTF-8, untrusted), may be nullptr
     * @param nameSize Size of \p name
     */
    virtual bool isKnownBadge(const uint8_t addr[6], uint8_t addrType, char* name,
                              size_t nameSize) const {
        (void)addr; (void)addrType; (void)name; (void)nameSize; return false;
    }

    /**
     * Keep the badge of a successful transfer: a pending badge pairing becomes
     * a known badge named \p name, a known badge gets \p nowS as last seen.
     * A known badge that paired again gets its new key and \p name only now.
     * The transfer counts as a sighting (noteKnownBadgeSeen()).
     * Without a pending pairing or a known badge for the address it does nothing.
     * @param name Name of the badge at this transfer, kept only if none is stored
     * @param nowS Seconds since the epoch, 0 while the clock is unset
     * @return true if a known badge was stored
     */
    virtual bool commitKnownBadge(const uint8_t addr[6], uint8_t addrType, const char* name,
                                  int64_t nowS) {
        (void)addr; (void)addrType; (void)name; (void)nowS; return false;
    }

    /**
     * Known badges, most recently seen first.
     * @return Number written to \p out
     */
    virtual uint8_t getKnownBadges(KnownBadgeInfo* out, uint8_t maxCount) const {
        (void)out; (void)maxCount; return 0;
    }

    /**
     * The stored key of a known badge failed: the next link this badge marks
     * for a badge pairing with it pairs again. The stored key stays until
     * commitKnownBadge(); the note is lost at a restart.
     */
    virtual void noteKnownBadgeKeyFailed(const uint8_t addr[6], uint8_t addrType) {
        (void)addr; (void)addrType;
    }

    /** Forget a known badge and disconnect it if it is connected. */
    virtual void forgetKnownBadge(const uint8_t addr[6], uint8_t addrType) {
        (void)addr; (void)addrType;
    }

    /** Forget every known badge and disconnect the connected ones. */
    virtual void forgetAllKnownBadges() {}

    // === Bond Management ===
    // Bond functions act only while BLE is enabled; otherwise they do nothing.
    // They cover the host bonds; known badges have their own functions above.

    /**
     * Erase all bonded peer information from the bond store and disconnect
     * every bonded peer that is connected.
     */
    virtual void clearAllBonds() {}

    /**
     * Forget (unpair) a single bonded peer by identity address, remove its IRK
     * from the resolving list and disconnect it if it is connected. For a peer
     * with an IRK a running scan ends.
     * @param addr 6-byte identity address
     * @param addrType Address type (0=public, 1=random)
     */
    virtual void forgetBond(const uint8_t addr[6], uint8_t addrType) {
        (void)addr; (void)addrType;
    }

    // === GATT Server ===

    /**
     * Register a GATT service with characteristics.
     * Service definitions are translated to stack-native format internally.
     * While BLE is off the service is committed at the next enable(); while it
     * runs, the stack restarts to commit it and every connection drops.
     * @param service Service definition (struct must remain valid until unregistered)
     * @param pluginReserved true to take the slot reserved for plugins, replacing
     *                       the service in it; false (system modules) to allocate
     *                       from the system pool
     * @return true if successfully registered
     */
    virtual bool registerGattService(const GattServiceDef& service,
                                     bool pluginReserved = false) {
        (void)service; (void)pluginReserved;
        return false;
    }

    /**
     * Unregister a previously registered GATT service by its service UUID and
     * rebuild the GATT database: while BLE runs, the stack restarts and every
     * connection drops. Intended for dynamically (un)loaded owners such as
     * plugins.
     * @param serviceUuid UUID of the service to remove
     * @return true if a matching service was found and removed
     */
    virtual bool unregisterGattService(const BleUuid& serviceUuid) {
        (void)serviceUuid;
        return false;
    }

    /**
     * Send notification on a characteristic. A connection receives it only
     * if it enabled notifications in the CCCD. For a characteristic registered
     * with GattPerm::READ_ENC the link must also be encrypted, MITM-authenticated
     * and bonded.
     * @param connHandle Connection handle (0xFFFF for all connections)
     * @param attrHandle Attribute handle of the characteristic
     * @param data Data to send
     * @param len Data length
     * @return true if notification sent
     */
    virtual bool sendNotification(uint16_t connHandle, uint16_t attrHandle,
                                  const uint8_t* data, uint16_t len) {
        (void)connHandle; (void)attrHandle; (void)data; (void)len;
        return false;
    }

    /**
     * Connection that enabled notifications for a characteristic over an
     * encrypted, MITM-authenticated link to a bonded peer.
     * @param attrHandle Attribute handle of the characteristic
     * @return Connection handle, or NO_CONNECTION if there is none
     */
    virtual uint16_t getSecureSubscriber(uint16_t attrHandle) const {
        (void)attrHandle;
        return NO_CONNECTION;
    }

    /**
     * Whether a connection enabled notifications for a characteristic over an
     * encrypted, MITM-authenticated link to a bonded peer.
     * @param connHandle Connection handle
     * @param attrHandle Attribute handle of the characteristic
     * @return true for such a connection
     */
    virtual bool isSecureSubscriber(uint16_t connHandle, uint16_t attrHandle) const {
        (void)connHandle; (void)attrHandle;
        return false;
    }

    /**
     * Send indication on a characteristic (with acknowledgment). A connection
     * receives it only if it enabled indications in the CCCD and confirmed its
     * previous indication. For a characteristic registered with
     * GattPerm::READ_ENC the link must also be encrypted, MITM-authenticated
     * and bonded.
     * @param connHandle Connection handle (0xFFFF for all connections)
     * @param attrHandle Attribute handle of the characteristic
     * @param data Data to send
     * @param len Data length
     * @return true if the indication was queued to at least one connection
     */
    virtual bool sendIndication(uint16_t connHandle, uint16_t attrHandle,
                                const uint8_t* data, uint16_t len) {
        (void)connHandle; (void)attrHandle; (void)data; (void)len;
        return false;
    }

    /**
     * Get negotiated MTU of a connection (payload size)
     * @param connHandle Connection handle
     * @return Usable payload size (MTU - 3 for ATT overhead), or 20 if not connected
     */
    virtual uint16_t getMtu(uint16_t connHandle) const { (void)connHandle; return 20; }

    /**
     * Whether at least a quarter of the stack's shared buffer pool is free.
     * Bulk senders (the BLE console) drop output below that, so pairing, ATT
     * and the keyboard keep buffers.
     * @return true while bulk notifications may be queued
     */
    virtual bool bulkNotifyAllowed() const { return true; }

    // === Central Role (GATT Client) ===

    /** Time a connect() attempt waits for the peer to advertise, unless given. */
    static constexpr uint32_t DEFAULT_CONNECT_TIMEOUT_MS = 10000;

    /**
     * Connect to a peripheral device. When every connection slot is taken, the
     * oldest link of a stranger gives way: a peer that connected to the badge
     * and is neither encrypted, bonded nor a known badge, carries no accepted
     * transfer and has no pairing waiting for the user. Without such a link
     * the connect is refused.
     * @param addr BLE address (6 bytes)
     * @param addrType Address type (0=public, 1=random)
     * @param timeoutMs Time the attempt waits for the peer to advertise
     * @param keepAdvertising If true, advertising stays connectable while the
     *        attempt runs, so the peer can connect in meanwhile; otherwise it
     *        pauses until the attempt ends
     * @return true if connection initiated
     */
    virtual bool connect(const uint8_t* addr, uint8_t addrType = 0,
                         uint32_t timeoutMs = DEFAULT_CONNECT_TIMEOUT_MS,
                         bool keepAdvertising = false) {
        (void)addr; (void)addrType; (void)timeoutMs; (void)keepAdvertising;
        return false;
    }

    /**
     * Connect to a peripheral device in the background: the attempt ends by
     * itself when connect(), startScan() or startBackgroundScan() is called,
     * which then proceed. Advertising pauses until the attempt ends. Takes the
     * slot of a stranger like connect(), but spares a link younger than 10 s
     * and one a link-in-use callback keeps (addLinkInUseCallback()). Call it
     * and the functions it gives way to from a task, never from the NimBLE
     * host task.
     * @param addr BLE address (6 bytes)
     * @param addrType Address type (0=public, 1=random)
     * @param timeoutMs Time the attempt waits for the peer to advertise
     * @return true if connection initiated; false while a scan or another
     *         connect runs
     */
    virtual bool connectInBackground(const uint8_t* addr, uint8_t addrType, uint32_t timeoutMs) {
        (void)addr; (void)addrType; (void)timeoutMs;
        return false;
    }

    /**
     * Cancel an in-progress connection attempt started via connect().
     * No-op if no connection is pending.
     */
    virtual void cancelConnect() {}

    /**
     * Number that changes whenever a central connection attempt starts, fails
     * or is cancelled. One attempt runs at a time, so a central link that
     * comes up belongs to the attempt that read the current number right
     * after connect().
     */
    virtual uint32_t connectAttempt() const { return 0; }

    /**
     * Discover a specific service by UUID on connected device.
     * Results delivered via ServiceDiscoveryCallback with discovered characteristics.
     * Each connection keeps its own discovery state.
     * @param connHandle Connection handle
     * @param uuid Service UUID to discover
     * @return true if discovery started
     */
    virtual bool discoverServiceByUuid(uint16_t connHandle, const BleUuid& uuid) {
        (void)connHandle; (void)uuid;
        return false;
    }

    /**
     * Write to a characteristic on remote device
     * @param connHandle Connection handle
     * @param attrHandle Attribute handle
     * @param data Data to write
     * @param len Data length
     * @param withResponse true for write with response
     * @return true if write initiated
     */
    virtual bool writeCharacteristic(uint16_t connHandle, uint16_t attrHandle,
                                     const uint8_t* data, uint16_t len,
                                     bool withResponse = true) {
        (void)connHandle; (void)attrHandle; (void)data; (void)len; (void)withResponse;
        return false;
    }

    /**
     * Read a characteristic from remote device
     * @param connHandle Connection handle
     * @param attrHandle Attribute handle
     * @return true if read initiated
     */
    virtual bool readCharacteristic(uint16_t connHandle, uint16_t attrHandle) {
        (void)connHandle; (void)attrHandle;
        return false;
    }

    /**
     * Read a value longer than the ATT MTU, up to 512 bytes, from a remote
     * device. The whole value arrives once through CharacteristicReadCallback,
     * a failure as a read of attribute handle 0 without data.
     * @param connHandle Connection handle
     * @param attrHandle Attribute handle
     * @return true if the read was initiated; false while another long read
     *         of the connection runs
     */
    virtual bool readLongCharacteristic(uint16_t connHandle, uint16_t attrHandle) {
        (void)connHandle; (void)attrHandle;
        return false;
    }

    /**
     * Enable notifications on a remote characteristic
     * @param connHandle Connection handle
     * @param cccdHandle CCCD handle (usually attrHandle + 1)
     * @return true if successful
     */
    virtual bool enableNotifications(uint16_t connHandle, uint16_t cccdHandle) {
        (void)connHandle; (void)cccdHandle;
        return false;
    }

    /**
     * Subscribe to notifications on a remote characteristic by its value
     * handle. Discovers the characteristic's CCCD descriptor (UUID 0x2902)
     * and writes it, falling back to valueHandle + 1 if descriptor discovery
     * yields nothing. Requires a prior discoverServiceByUuid() on the same
     * connection whose range still covers the characteristic (the last
     * discovered service's end handle bounds the descriptor search). One
     * subscribe sequence runs per connection; its CCCD write completes
     * through WriteCompleteCallback.
     * @param connHandle Connection handle
     * @param valueHandle Characteristic value handle from discovery
     * @return true if the subscribe sequence was initiated; false while the
     *         connection's previous one still searches its CCCD
     */
    virtual bool subscribeToCharacteristic(uint16_t connHandle, uint16_t valueHandle) {
        (void)connHandle; (void)valueHandle;
        return false;
    }

    /**
     * Disconnect a specific connection (central or peripheral)
     * @param connHandle Connection handle to disconnect
     */
    virtual void disconnectHandle(uint16_t connHandle) { (void)connHandle; }

    // === Central Role Callbacks ===

    /**
     * Discovered characteristic from service discovery
     */
    struct DiscoveredCharacteristic {
        BleUuid uuid;
        uint16_t valueHandle;
        uint8_t properties;  // GattProp flags
    };

    /**
     * Discovered service from service discovery
     */
    struct DiscoveredService {
        BleUuid uuid;
        static constexpr uint8_t MAX_DISCOVERED_CHARS = 16;
        DiscoveredCharacteristic characteristics[MAX_DISCOVERED_CHARS];
        uint8_t numCharacteristics;
    };

    /**
     * Called when service discovery completes.
     * @param connHandle Connection handle
     * @param service Discovered service (null if discovery failed)
     * @param complete true when discovery is finished
     */
    using ServiceDiscoveryCallback = std::function<void(uint16_t connHandle,
                                                         const DiscoveredService* service,
                                                         bool complete)>;

    /**
     * Called when characteristic read completes
     */
    using CharacteristicReadCallback = std::function<void(uint16_t connHandle,
                                                           uint16_t attrHandle,
                                                           const uint8_t* data, uint16_t len)>;

    /**
     * Called when notification/indication received from remote device
     */
    using NotificationCallback = std::function<void(uint16_t connHandle,
                                                      uint16_t attrHandle,
                                                      const uint8_t* data, uint16_t len)>;

    /**
     * Called when write to remote characteristic completes
     */
    using WriteCompleteCallback = std::function<void(uint16_t connHandle,
                                                       uint16_t attrHandle,
                                                       int status)>;

    /**
     * Multi-listener registration for GATT client events.
     * Each module should call removeXxx() in its deinit to avoid stale callbacks.
     * \return Token for removeXxx(), or INVALID_LISTENER on overflow.
     */
    virtual ListenerToken addServiceDiscoveryCallback(ServiceDiscoveryCallback cb) {
        (void)cb; return INVALID_LISTENER;
    }
    virtual ListenerToken addCharacteristicReadCallback(CharacteristicReadCallback cb) {
        (void)cb; return INVALID_LISTENER;
    }
    virtual ListenerToken addNotificationCallback(NotificationCallback cb) {
        (void)cb; return INVALID_LISTENER;
    }
    virtual ListenerToken addWriteCompleteCallback(WriteCompleteCallback cb) {
        (void)cb; return INVALID_LISTENER;
    }

    virtual void removeServiceDiscoveryCallback(ListenerToken token) { (void)token; }
    virtual void removeCharacteristicReadCallback(ListenerToken token) { (void)token; }
    virtual void removeNotificationCallback(ListenerToken token) { (void)token; }
    virtual void removeWriteCompleteCallback(ListenerToken token) { (void)token; }

    /**
     * Replace every listener of the GATT client event with `cb`: clears the
     * list, then adds `cb` as with the matching add*Callback().
     */
    virtual void setServiceDiscoveryCallback(ServiceDiscoveryCallback cb) { (void)cb; }
    virtual void setCharacteristicReadCallback(CharacteristicReadCallback cb) { (void)cb; }
    virtual void setNotificationCallback(NotificationCallback cb) { (void)cb; }
    virtual void setWriteCompleteCallback(WriteCompleteCallback cb) { (void)cb; }

    /**
     * Get connection handle for current peripheral connection
     * @return Connection handle or 0xFFFF if not connected
     */
    virtual uint16_t getConnectionHandle() const { return 0xFFFF; }

#if FEATURE_AGENT_DEBUG
    /**
     * \brief Writes the radio state and, per connection, role, MTU, link
     *        security, key size and CCCD subscriptions. Read-only.
     * \param w Writer positioned inside an open JSON object.
     */
    virtual void debugDescribe(core::JsonWriter& w) const {
        w.key("enabled");
        w.boolean(isEnabled());
    }
#endif
};

// Namespace-level aliases for the multi-listener token type, so callers can
// write cdc::hal::ListenerToken / cdc::hal::INVALID_LISTENER.
using ListenerToken = IBluetoothController::ListenerToken;
inline constexpr ListenerToken INVALID_LISTENER = IBluetoothController::INVALID_LISTENER;

// Factory function
IBluetoothController* getBluetoothControllerInstance();

/**
 * Stack-independent BLE advertising data parser.
 * Parses raw AD structures per BLE Core Spec Vol 3, Part C, Section 11.
 */
namespace BleAdvParser {
    /**
     * Find manufacturer-specific data in advertising data
     * @return true if found
     */
    bool findManufacturerData(const uint8_t* advData, uint8_t len,
                               uint16_t* companyId, const uint8_t** data, uint8_t* dataLen);

    /**
     * Check if a 128-bit service UUID is advertised
     * @return true if found
     */
    bool findServiceUuid128(const uint8_t* advData, uint8_t len,
                              const uint8_t uuid128[16]);

    /**
     * Check if a 16-bit service UUID is advertised
     * @return true if found
     */
    bool findServiceUuid16(const uint8_t* advData, uint8_t len, uint16_t uuid16);

    /**
     * Extract the GAP Appearance value
     * @return true if found
     */
    bool findAppearance(const uint8_t* advData, uint8_t len, uint16_t* appearance);

    /**
     * Extract the first Complete or Shortened Local Name from advertising data
     * @param isComplete Optional output: true for a Complete Local Name
     * @return true if found
     */
    bool findName(const uint8_t* advData, uint8_t len,
                    char* name, uint8_t nameMaxLen, bool* isComplete = nullptr);
}

} // namespace cdc::hal
