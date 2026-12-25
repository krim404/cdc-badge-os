/**
 * \file
 * \brief BLE HID Keyboard implementation via IBluetoothController API.
 *
 * Uses IBluetoothController API exclusively - no direct NimBLE dependency.
 */

#include "mod_blehid/BleHidKeyboard.h"
#include "cdc_keyboard/KeyboardReportMap.h"
#include "cdc_hal/IBluetoothController.h"
#include "cdc_hal/IPowerManager.h"
#include "cdc_ui/I18n.h"
#include "cdc_log.h"

#include <atomic>
#include <cstring>

static const char* TAG = "BleHID";

namespace cdc::mod_blehid {

/** \brief Standard 8-byte boot keyboard input report payload. */
struct KeyboardReport {
    uint8_t modifier;
    uint8_t reserved;
    uint8_t keycodes[6];
};

/** \brief Value of the HID Information characteristic (v1.11, generic keyboard). */
static const uint8_t HID_INFO[] = {
    0x11, 0x01,  // HID version 1.11
    0x00,        // Country code (0 = not localized)
    0x02         // Flags: Normally connectable, not remote wake
};

/** \brief Human Interface Device service (Bluetooth assigned numbers). */
static constexpr uint16_t HID_SERVICE_UUID = 0x1812;

/** \brief Protocol Mode values (HIDS 1.0, Protocol Mode characteristic). */
static constexpr uint8_t PROTOCOL_MODE_BOOT = 0;
static constexpr uint8_t PROTOCOL_MODE_REPORT = 1;

/** \brief Report IDs and Report Reference types of the Report Map (HidReportMap.cpp). */
static constexpr uint8_t REPORT_ID_KEYBOARD = 1;
static constexpr uint8_t REPORT_ID_LEDS = 2;
static constexpr uint8_t REPORT_TYPE_INPUT = 1;
static constexpr uint8_t REPORT_TYPE_OUTPUT = 2;

/** \brief Connection handles the controller hands out lie below this (one bit each in s_bootMode). */
static constexpr uint16_t MAX_CONN_HANDLES = 32;

/** \brief Connections that selected Boot Protocol Mode, one bit per handle; the
 *         mode belongs to the connection that wrote it. */
static std::atomic<uint32_t> s_bootMode{0};

/** \brief Host that receives the key reports, or NO_CONNECTION. */
static std::atomic<uint16_t> s_host{hal::IBluetoothController::NO_CONNECTION};

/** \brief Host the user chose to type into, or NO_CONNECTION. */
static std::atomic<uint16_t> s_chosenHost{hal::IBluetoothController::NO_CONNECTION};

static bool inBootMode(uint16_t conn) {
    return conn < MAX_CONN_HANDLES && (s_bootMode.load() & (1u << conn)) != 0;
}

static void setBootMode(uint16_t conn, bool boot) {
    if (conn >= MAX_CONN_HANDLES) return;
    if (boot) {
        s_bootMode.fetch_or(1u << conn);
    } else {
        s_bootMode.fetch_and(~(1u << conn));
    }
}

/** \brief LED state last written by the host (Output Report or Boot Keyboard Output). */
static uint8_t s_ledState = 0;

/** \brief Last transmitted keyboard report state. */
static KeyboardReport s_currentReport = {};

/** \brief Handle assigned by stack for the keyboard input report characteristic. */
static uint16_t s_reportHandle = 0;

/** \brief Handle assigned by stack for the Boot Keyboard Input Report characteristic. */
static uint16_t s_bootInputHandle = 0;

/** \brief Number of characteristics of the HID service. */
static constexpr uint8_t HID_CHAR_COUNT = 8;

/** \brief Persistent GATT characteristic storage (must outlive registration). */
static hal::GattCharacteristic s_gattChars[HID_CHAR_COUNT];

/** \brief Persistent GATT service definition. */
static hal::GattServiceDef s_gattSvcDef;

/** \brief Singleton pointer used by static callbacks. */
static BleHidKeyboard* s_instance = nullptr;

/** \brief Tokens for cleanup of BLE controller callbacks during deinit. */
static hal::IBluetoothController::ListenerToken s_tokConn =
    hal::IBluetoothController::INVALID_LISTENER;
static hal::IBluetoothController::ListenerToken s_tokDisconn =
    hal::IBluetoothController::INVALID_LISTENER;
static hal::IBluetoothController::ListenerToken s_tokEnc =
    hal::IBluetoothController::INVALID_LISTENER;

// ============================================================================
// Device Information + Battery services (HOGP companions)
// ============================================================================

/** \brief GAP Appearance advertised so hosts categorize the badge as a keyboard. */
static constexpr uint16_t BLE_APPEARANCE_HID_KEYBOARD = 0x03C1;

/** \brief Device Information Service string values. */
static constexpr const char* DIS_MANUFACTURER = "CDC";
static constexpr const char* DIS_MODEL = "CDC Badge v1.0";

/** \brief PnP ID (0x2A50): USB-IF vendor source, VID 0x303A, PID 0xBADE, version 1.0. */
static const uint8_t DIS_PNP_ID[] = {
    0x02,        // Vendor ID Source: USB Implementer's Forum
    0x3A, 0x30,  // Vendor ID (little-endian): 0x303A
    0xDE, 0xBA,  // Product ID (little-endian): 0xBADE
    0x00, 0x01   // Product Version (little-endian): 0x0100
};

/** \brief Persistent storage for the Device Information Service (0x180A). */
static hal::GattCharacteristic s_disChars[4];
static hal::GattServiceDef s_disSvcDef;

/** \brief Persistent storage for the Battery Service (0x180F). */
static hal::GattCharacteristic s_batChars[1];
static hal::GattServiceDef s_batSvcDef;

/** \brief Handle assigned by the stack for the Battery Level characteristic. */
static uint16_t s_batteryHandle = 0;

/** \brief Copies one byte into a GATT read buffer. */
static int readByte(uint8_t value, uint8_t* buf, uint16_t* len) {
    if (*len < 1) return 0;
    buf[0] = value;
    *len = 1;
    return 0;
}

/** \brief Input report characteristic a host receives in its protocol mode. */
static uint16_t inputHandleOf(uint16_t conn) {
    return inBootMode(conn) ? s_bootInputHandle : s_reportHandle;
}

/** \brief Whether a connection is a secure subscriber of its input report. */
static bool receivesReports(const hal::IBluetoothController& ble, uint16_t conn) {
    return conn != hal::IBluetoothController::NO_CONNECTION &&
           ble.isSecureSubscriber(conn, inputHandleOf(conn));
}

/** \brief Copies the last keyboard report into a GATT read buffer; empty for any
 *         connection but the typing target. */
static int readCurrentReport(uint16_t conn, uint8_t* buf, uint16_t* len) {
    uint16_t copyLen = sizeof(s_currentReport);
    if (copyLen > *len) copyLen = *len;
    if (conn == s_host.load()) {
        memcpy(buf, &s_currentReport, copyLen);
    } else {
        memset(buf, 0, copyLen);
    }
    *len = copyLen;
    return 0;
}

/** \brief Stores the LED byte of an Output Report or Boot Keyboard Output write. */
static int writeLeds(const uint8_t* data, uint16_t len) {
    if (len >= 1) s_ledState = data[0];
    return 0;
}

/** \brief Copies a fixed C-string into a GATT read buffer. */
static int disReadString(const char* value, uint8_t* buf, uint16_t* len) {
    uint16_t n = static_cast<uint16_t>(strlen(value));
    if (n > *len) n = *len;
    memcpy(buf, value, n);
    *len = n;
    return 0;
}

/**
 * \brief Registers the Device Information (0x180A) and Battery (0x180F) services.
 * \param ble Bluetooth controller to register against.
 *
 * Both are open-read companions expected by HOGP hosts, registered alongside the
 * HID service and removed together with it in unregisterServices().
 */
static void registerAuxServices(hal::IBluetoothController* ble) {
    using namespace hal;

    // Manufacturer Name (0x2A29)
    s_disChars[0].uuid = BleUuid::from16(0x2A29);
    s_disChars[0].properties = GattProp::READ;
    s_disChars[0].permissions = GattPerm::READ;
    s_disChars[0].valueHandle = nullptr;
    s_disChars[0].onWrite = nullptr;
    s_disChars[0].onRead = [](uint16_t, uint16_t, uint8_t* buf, uint16_t* len) -> int {
        return disReadString(DIS_MANUFACTURER, buf, len);
    };

    // Model Number (0x2A24)
    s_disChars[1].uuid = BleUuid::from16(0x2A24);
    s_disChars[1].properties = GattProp::READ;
    s_disChars[1].permissions = GattPerm::READ;
    s_disChars[1].valueHandle = nullptr;
    s_disChars[1].onWrite = nullptr;
    s_disChars[1].onRead = [](uint16_t, uint16_t, uint8_t* buf, uint16_t* len) -> int {
        return disReadString(DIS_MODEL, buf, len);
    };

    // Firmware Revision (0x2A26)
    s_disChars[2].uuid = BleUuid::from16(0x2A26);
    s_disChars[2].properties = GattProp::READ;
    s_disChars[2].permissions = GattPerm::READ;
    s_disChars[2].valueHandle = nullptr;
    s_disChars[2].onWrite = nullptr;
    s_disChars[2].onRead = [](uint16_t, uint16_t, uint8_t* buf, uint16_t* len) -> int {
        return disReadString(APP_VERSION, buf, len);
    };

    // PnP ID (0x2A50)
    s_disChars[3].uuid = BleUuid::from16(0x2A50);
    s_disChars[3].properties = GattProp::READ;
    s_disChars[3].permissions = GattPerm::READ;
    s_disChars[3].valueHandle = nullptr;
    s_disChars[3].onWrite = nullptr;
    s_disChars[3].onRead = [](uint16_t, uint16_t, uint8_t* buf, uint16_t* len) -> int {
        uint16_t n = sizeof(DIS_PNP_ID);
        if (n > *len) n = *len;
        memcpy(buf, DIS_PNP_ID, n);
        *len = n;
        return 0;
    };

    s_disSvcDef.uuid = BleUuid::from16(0x180A);
    s_disSvcDef.characteristics = s_disChars;
    s_disSvcDef.numCharacteristics = 4;
    if (!ble->registerGattService(s_disSvcDef)) {
        LOG_W(TAG, "Failed to register Device Information service");
    }

    // Battery Level (0x2A19), read + notify
    s_batChars[0].uuid = BleUuid::from16(0x2A19);
    s_batChars[0].properties = GattProp::READ | GattProp::NOTIFY;
    s_batChars[0].permissions = GattPerm::READ;
    s_batChars[0].valueHandle = &s_batteryHandle;
    s_batChars[0].onWrite = nullptr;
    s_batChars[0].onRead = [](uint16_t, uint16_t, uint8_t* buf, uint16_t* len) -> int {
        uint8_t pct = 0;
        if (auto* pm = getPowerManagerInstance()) pct = pm->getBatteryPercent();
        return readByte(pct, buf, len);
    };

    s_batSvcDef.uuid = BleUuid::from16(0x180F);
    s_batSvcDef.characteristics = s_batChars;
    s_batSvcDef.numCharacteristics = 1;
    if (!ble->registerGattService(s_batSvcDef)) {
        LOG_W(TAG, "Failed to register Battery service");
    }
}

/** \brief Unregisters the HID, Device Information and Battery services. */
static void unregisterServices(hal::IBluetoothController* ble) {
    ble->unregisterGattService(hal::BleUuid::from16(HID_SERVICE_UUID));
    ble->unregisterGattService(hal::BleUuid::from16(0x180A));
    ble->unregisterGattService(hal::BleUuid::from16(0x180F));
}

// ============================================================================
// Singleton
// ============================================================================

BleHidKeyboard& BleHidKeyboard::instance() {
    static BleHidKeyboard inst;
    return inst;
}

// ============================================================================
// Lifecycle
// ============================================================================

bool BleHidKeyboard::init() {
    if (initialized_) return true;

    s_instance = this;
    loadSettings();

    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble) {
        LOG_E(TAG, "Bluetooth controller not available");
        return false;
    }

    if (!ble->isEnabled()) {
        if (!ble->enable()) {
            LOG_E(TAG, "Failed to enable Bluetooth");
            return false;
        }
    }

    using namespace hal;

    // Report Reference descriptors: [reportId, reportType].
    static const GattDescriptor s_inputReportRefDesc = {
        GattDescriptorKind::REPORT_REFERENCE,
        { REPORT_ID_KEYBOARD, REPORT_TYPE_INPUT, 0x00, 0x00 },
        2,
    };
    static const GattDescriptor s_outputReportRefDesc = {
        GattDescriptorKind::REPORT_REFERENCE,
        { REPORT_ID_LEDS, REPORT_TYPE_OUTPUT, 0x00, 0x00 },
        2,
    };

    // HID Information (read-only, encrypted)
    s_gattChars[0].uuid = BleUuid::from16(0x2A4A);
    s_gattChars[0].properties = GattProp::READ;
    s_gattChars[0].permissions = GattPerm::READ_ENC;
    s_gattChars[0].valueHandle = nullptr;
    s_gattChars[0].onWrite = nullptr;
    s_gattChars[0].onRead = [](uint16_t, uint16_t, uint8_t* buf, uint16_t* len) -> int {
        uint16_t copyLen = sizeof(HID_INFO);
        if (copyLen > *len) copyLen = *len;
        memcpy(buf, HID_INFO, copyLen);
        *len = copyLen;
        return 0;
    };

    // Report Map (read-only, encrypted)
    s_gattChars[1].uuid = BleUuid::from16(0x2A4B);
    s_gattChars[1].properties = GattProp::READ;
    s_gattChars[1].permissions = GattPerm::READ_ENC;
    s_gattChars[1].valueHandle = nullptr;
    s_gattChars[1].onWrite = nullptr;
    s_gattChars[1].onRead = [](uint16_t, uint16_t, uint8_t* buf, uint16_t* len) -> int {
        size_t mapSize = keyboard::getHidReportMapSize();
        uint16_t copyLen = static_cast<uint16_t>(mapSize > *len ? *len : mapSize);
        memcpy(buf, keyboard::getHidReportMap(), copyLen);
        *len = copyLen;
        return 0;
    };

    // Keyboard Input Report (read + notify, encrypted, with Report Reference descriptor;
    // READ_ENC limits notifications to a secure bonded link)
    s_gattChars[2].uuid = BleUuid::from16(0x2A4D);
    s_gattChars[2].properties = GattProp::READ | GattProp::NOTIFY;
    s_gattChars[2].permissions = GattPerm::READ_ENC;
    s_gattChars[2].valueHandle = &s_reportHandle;
    s_gattChars[2].onWrite = nullptr;
    s_gattChars[2].onRead = [](uint16_t conn, uint16_t, uint8_t* buf, uint16_t* len) -> int {
        return readCurrentReport(conn, buf, len);
    };
    s_gattChars[2].descriptors = &s_inputReportRefDesc;
    s_gattChars[2].numDescriptors = 1;

    // LED Output Report (read + write, encrypted, with Report Reference descriptor)
    s_gattChars[3].uuid = BleUuid::from16(0x2A4D);
    s_gattChars[3].properties = GattProp::READ | GattProp::WRITE | GattProp::WRITE_NO_RSP;
    s_gattChars[3].permissions = GattPerm::READ_ENC | GattPerm::WRITE_ENC;
    s_gattChars[3].valueHandle = nullptr;
    s_gattChars[3].onRead = [](uint16_t, uint16_t, uint8_t* buf, uint16_t* len) -> int {
        return readByte(s_ledState, buf, len);
    };
    s_gattChars[3].onWrite = [](uint16_t, uint16_t, const uint8_t* data, uint16_t len) -> int {
        return writeLeds(data, len);
    };
    s_gattChars[3].descriptors = &s_outputReportRefDesc;
    s_gattChars[3].numDescriptors = 1;

    // HID Control Point (write-only, no response, encrypted)
    s_gattChars[4].uuid = BleUuid::from16(0x2A4C);
    s_gattChars[4].properties = GattProp::WRITE_NO_RSP;
    s_gattChars[4].permissions = GattPerm::WRITE_ENC;
    s_gattChars[4].valueHandle = nullptr;
    s_gattChars[4].onRead = nullptr;
    s_gattChars[4].onWrite = [](uint16_t, uint16_t, const uint8_t* data, uint16_t len) -> int {
        if (len >= 1 && s_instance) {
            if (data[0] == 0) s_instance->onHostSuspend();
            else if (data[0] == 1) s_instance->onHostResume();
        }
        return 0;
    };

    // Protocol Mode (read + write-no-response, encrypted); only Boot and
    // Report are valid values, others are ignored.
    s_gattChars[5].uuid = BleUuid::from16(0x2A4E);
    s_gattChars[5].properties = GattProp::READ | GattProp::WRITE_NO_RSP;
    s_gattChars[5].permissions = GattPerm::READ_ENC | GattPerm::WRITE_ENC;
    s_gattChars[5].valueHandle = nullptr;
    s_gattChars[5].onRead = [](uint16_t conn, uint16_t, uint8_t* buf, uint16_t* len) -> int {
        return readByte(inBootMode(conn) ? PROTOCOL_MODE_BOOT : PROTOCOL_MODE_REPORT, buf, len);
    };
    s_gattChars[5].onWrite = [](uint16_t conn, uint16_t, const uint8_t* data, uint16_t len) -> int {
        if (len >= 1 && (data[0] == PROTOCOL_MODE_BOOT || data[0] == PROTOCOL_MODE_REPORT)) {
            setBootMode(conn, data[0] == PROTOCOL_MODE_BOOT);
        }
        return 0;
    };

    // Boot Keyboard Input Report (read + notify, encrypted): carries the key
    // reports while the host selected Boot Protocol Mode.
    s_gattChars[6].uuid = BleUuid::from16(0x2A22);
    s_gattChars[6].properties = GattProp::READ | GattProp::NOTIFY;
    s_gattChars[6].permissions = GattPerm::READ_ENC;
    s_gattChars[6].valueHandle = &s_bootInputHandle;
    s_gattChars[6].onWrite = nullptr;
    s_gattChars[6].onRead = [](uint16_t conn, uint16_t, uint8_t* buf, uint16_t* len) -> int {
        return readCurrentReport(conn, buf, len);
    };

    // Boot Keyboard Output Report (read + write, encrypted): LED state in Boot Protocol Mode.
    s_gattChars[7].uuid = BleUuid::from16(0x2A32);
    s_gattChars[7].properties = GattProp::READ | GattProp::WRITE | GattProp::WRITE_NO_RSP;
    s_gattChars[7].permissions = GattPerm::READ_ENC | GattPerm::WRITE_ENC;
    s_gattChars[7].valueHandle = nullptr;
    s_gattChars[7].onRead = [](uint16_t, uint16_t, uint8_t* buf, uint16_t* len) -> int {
        return readByte(s_ledState, buf, len);
    };
    s_gattChars[7].onWrite = [](uint16_t, uint16_t, const uint8_t* data, uint16_t len) -> int {
        return writeLeds(data, len);
    };

    // Register GATT service via API
    s_gattSvcDef.uuid = BleUuid::from16(HID_SERVICE_UUID);
    s_gattSvcDef.characteristics = s_gattChars;
    s_gattSvcDef.numCharacteristics = HID_CHAR_COUNT;

    // Key reports and the HID controls serve a bonded host only.
    for (auto& chr : s_gattChars) chr.permissions |= GattPerm::HOST_ONLY;

    if (!ble->registerGattService(s_gattSvcDef)) {
        LOG_E(TAG, "Failed to register HID GATT service");
        return false;
    }

    // Companion services expected by HOGP hosts (Device Information, Battery)
    registerAuxServices(ble);

    // Register connection callbacks via API
    s_tokConn = ble->addConnectionCallback([](uint16_t connHandle) {
        if (s_instance) s_instance->onConnect(connHandle);
    });
    s_tokDisconn = ble->addDisconnectionCallback([](uint16_t connHandle, int reason) {
        if (s_instance) s_instance->onDisconnect(connHandle, reason);
    });
    s_tokEnc = ble->addEncryptionChangeCallback([](uint16_t, int) {
        if (s_instance) s_instance->onEncryptionChange();
    });

    initialized_ = true;
    LOG_I(TAG, "BLE HID Keyboard initialized (reportHandle=%d)", s_reportHandle);
    return true;
}

void BleHidKeyboard::deinit() {
    if (!initialized_) return;

    stopAdvertising();
    if (auto* ble = hal::getBluetoothControllerInstance()) {
        ble->removeConnectionCallback(s_tokConn);
        ble->removeDisconnectionCallback(s_tokDisconn);
        ble->removeEncryptionChangeCallback(s_tokEnc);
        unregisterServices(ble);
    }
    s_tokConn = hal::IBluetoothController::INVALID_LISTENER;
    s_tokDisconn = hal::IBluetoothController::INVALID_LISTENER;
    s_tokEnc = hal::IBluetoothController::INVALID_LISTENER;
    s_instance = nullptr;
    initialized_ = false;
    LOG_I(TAG, "BLE HID Keyboard deinitialized");
}

// ============================================================================
// Connection state
// ============================================================================

bool BleHidKeyboard::isConnected() const {
    return hostConnHandle() != hal::IBluetoothController::NO_CONNECTION;
}

uint16_t BleHidKeyboard::hostConnHandle() const {
    auto* ble = hal::getBluetoothControllerInstance();
    if (!initialized_ || !ble || s_reportHandle == 0) {
        return hal::IBluetoothController::NO_CONNECTION;
    }
    const auto receives = [ble](uint16_t conn) { return receivesReports(*ble, conn); };
    // The host stays the typing target until it is gone; a text that is being
    // typed never moves to another host.
    uint16_t host = s_host.load();
    if (!engine_.isBusy()) {
        const uint16_t chosen = s_chosenHost.load();
        if (chosen != host && receives(chosen)) {
            s_host.store(chosen);
            return chosen;
        }
    }
    if (receives(host)) return host;
    if (engine_.isBusy()) return hal::IBluetoothController::NO_CONNECTION;
    host = ble->getSecureSubscriber(s_reportHandle);
    if (host == hal::IBluetoothController::NO_CONNECTION || !receives(host)) {
        host = hal::IBluetoothController::NO_CONNECTION;
        for (uint16_t conn = 0; conn < MAX_CONN_HANDLES; ++conn) {
            if (receives(conn)) {
                host = conn;
                break;
            }
        }
    }
    s_host.store(host);
    return host;
}

uint8_t BleHidKeyboard::typingHosts(TypingHost* out, uint8_t max) const {
    auto* ble = hal::getBluetoothControllerInstance();
    if (!initialized_ || !ble || s_reportHandle == 0) return 0;
    uint8_t count = 0;
    const auto add = [&](uint16_t conn) {
        if (count < max) {
            TypingHost& host = out[count];
            if (!ble->getPeerIdAddr(conn, host.addr, &host.addrType)) return;
        }
        ++count;
    };
    const uint16_t chosen = s_chosenHost.load();
    if (receivesReports(*ble, chosen)) {
        add(chosen);
        return count;
    }
    for (uint16_t conn = 0; conn < MAX_CONN_HANDLES; ++conn) {
        if (receivesReports(*ble, conn)) add(conn);
    }
    return count;
}

bool BleHidKeyboard::chooseTypingHost(const TypingHost& host) {
    auto* ble = hal::getBluetoothControllerInstance();
    if (!initialized_ || !ble) return false;
    for (uint16_t conn = 0; conn < MAX_CONN_HANDLES; ++conn) {
        TypingHost peer = {};
        if (receivesReports(*ble, conn) && ble->getPeerIdAddr(conn, peer.addr, &peer.addrType) &&
            peer.addrType == host.addrType && memcmp(peer.addr, host.addr, sizeof(peer.addr)) == 0) {
            s_chosenHost.store(conn);
            return true;
        }
    }
    return false;
}

void BleHidKeyboard::forgetTypingHost() {
    s_chosenHost.store(hal::IBluetoothController::NO_CONNECTION);
}

// ============================================================================
// Advertising via API
// ============================================================================

bool BleHidKeyboard::presentsKeyboard(Advertising mode) {
    return mode == Advertising::LINK_OPEN || mode == Advertising::OPEN;
}

bool BleHidKeyboard::setAdvertising(Advertising mode) {
    auto* ble = hal::getBluetoothControllerInstance();
    if (mode != Advertising::NONE && (!ble || !ble->isEnabled())) return false;
    if (mode == advertising_) return true;

    const bool keyboard = presentsKeyboard(mode);
    const bool wasKeyboard = presentsKeyboard(advertising_);
    if (ble) {
        if (keyboard && !wasKeyboard) {
            ble->setAppearance(BLE_APPEARANCE_HID_KEYBOARD);
            ble->addAdvertisingUuid(hal::BleUuid::from16(HID_SERVICE_UUID));
        } else if (!keyboard && wasKeyboard) {
            ble->removeAdvertisingUuid(hal::BleUuid::from16(HID_SERVICE_UUID));
            ble->setAppearance(0);
        }
        ble->setFastAdvertising(hal::IBluetoothController::FAST_ADV_HID, mode != Advertising::NONE);
        ble->setHostPairing(hal::IBluetoothController::HOST_PAIRING_HID, keyboard);
    }
    advertising_ = mode;
    LOG_I(TAG, "BLE HID advertising: %s", keyboard ? "keyboard" : mode == Advertising::BONDED ? "bonded hosts" : "off");
    return true;
}

bool BleHidKeyboard::startAdvertising() {
    return initialized_ && setAdvertising(Advertising::OPEN);
}

void BleHidKeyboard::stopAdvertising() {
    setAdvertising(Advertising::NONE);
}

bool BleHidKeyboard::isAdvertising() const {
    return presentsKeyboard(advertising_);
}

bool BleHidKeyboard::setDiscoverable(bool on) {
    if (on) {
        if (!initialized_ && !init()) return false;
        return startAdvertising();
    }
    stopAdvertising();
    return true;
}

bool BleHidKeyboard::keepReachable() {
    if (!initialized_ && !init()) return false;
    if (advertising_ == Advertising::OPEN) return true;
    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble || !ble->isEnabled()) return false;
    hal::BleBondInfo bond;
    const bool bonded = ble->getBondedDevices(&bond, 1) > 0;
    return setAdvertising(bonded ? Advertising::BONDED : Advertising::LINK_OPEN);
}

void BleHidKeyboard::closePairing() {
    if (advertising_ != Advertising::OPEN) return;
    auto* ble = hal::getBluetoothControllerInstance();
    hal::BleBondInfo bond;
    const bool bonded = ble && ble->getBondedDevices(&bond, 1) > 0;
    setAdvertising(bonded ? Advertising::BONDED : Advertising::NONE);
}

// ============================================================================
// Connection callbacks
// ============================================================================

void BleHidKeyboard::onConnect(uint16_t connHandle) {
    setBootMode(connHandle, false);  // every connection starts in Report Protocol Mode
    LOG_I(TAG, "HID device connected (handle=%d)", connHandle);
}

void BleHidKeyboard::onDisconnect(uint16_t connHandle, int reason) {
    uint16_t chosen = connHandle;
    s_chosenHost.compare_exchange_strong(chosen, hal::IBluetoothController::NO_CONNECTION);
    // Typing stops only when the receiving host is gone.
    uint16_t host = connHandle;
    if (s_host.compare_exchange_strong(host, hal::IBluetoothController::NO_CONNECTION)) engine_.cancel();
    LOG_I(TAG, "HID device disconnected (handle=%d reason=%d)", connHandle, reason);
}

void BleHidKeyboard::onEncryptionChange() {
    // The controller ends the pairing mode of the keyboard once a new host is bonded.
    auto* ble = hal::getBluetoothControllerInstance();
    if (ble && presentsKeyboard(advertising_) &&
        !ble->isHostPairing(hal::IBluetoothController::HOST_PAIRING_HID)) {
        setAdvertising(Advertising::BONDED);
    }
}

void BleHidKeyboard::onHostSuspend() {
    LOG_D(TAG, "Host suspended");
}

void BleHidKeyboard::onHostResume() {
    LOG_D(TAG, "Host resumed");
}

// ============================================================================
// Key report delivery (IKeyReportSink -> BLE GATT notification)
// ============================================================================

bool BleHidKeyboard::sendKeyReport(uint8_t modifier, const uint8_t* keycodes,
                                    uint8_t numKeys) {
    const uint16_t host = hostConnHandle();
    if (host == hal::IBluetoothController::NO_CONNECTION) return false;
    auto* ble = hal::getBluetoothControllerInstance();

    static_assert(sizeof(s_currentReport) == keyboard::kBootReportSize,
                  "KeyboardReport must match the packed boot-report layout");
    keyboard::packBootReport(modifier, keycodes, numKeys,
                             reinterpret_cast<uint8_t*>(&s_currentReport));

    return ble->sendNotification(
        host, inputHandleOf(host),
        reinterpret_cast<const uint8_t*>(&s_currentReport),
        sizeof(s_currentReport));
}

// ============================================================================
// Status text (transport-specific; typing surface lives in the base)
// ============================================================================

const char* BleHidKeyboard::getStatusText() const {
    if (!initialized_) return ui::tr("mod_blehid.status_uninit");
    if (isConnected()) return ui::tr("core.connected");
    return ui::tr(isAdvertising() ? "mod_blehid.status_adv" : "mod_blehid.status_ready");
}

} // namespace cdc::mod_blehid
