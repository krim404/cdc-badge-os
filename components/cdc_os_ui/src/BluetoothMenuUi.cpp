/**
 * \file
 * \brief Settings > Bluetooth: BLE on/off, pairing, bonds, BLE serial, the
 *        BLE service entries of modules, the beacon, scanning and details.
 */

#include "AppUiInternal.h"
#include "cdc_os_ui/AppUi.h"
#include "cdc_os_ui/views/BlePairingView.h"
#include "cdc_core/Cp437.h"
#include "cdc_hal/IBluetoothController.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_log.h"
#include "cdc_ui/A11ySetting.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SubCommand.h"
#include "serial_cmd/Console.h"

#include <cstdio>
#include <cstring>
#include <iterator>
#include "esp_timer.h"
#include "esp_attr.h"

namespace cdc::ui {

static const char* TAG = "BleMenu";

/** \brief What a Bluetooth menu row does; MODULE rows open a module entry. */
enum class BtRow : uint8_t {
    ENABLE, PAIR, PAIRED, CLIENT_CONNECT, CLIENT_DEVICES, SERIAL, BEACON, MODULE, SCAN, DETAILS,
    FORGET_ALL
};

static constexpr uint8_t BT_MENU_MAX_ITEMS = 16;
/// Module whose enabled state is the BLE serial switch.
static constexpr const char* BLE_SERIAL_MODULE = "mod_ble_serial";
// Single source of truth: mirror the controller's scan-buffer capacity.
static constexpr uint8_t BLE_MAX_SCAN_RESULTS = hal::IBluetoothController::MAX_SCAN_RESULTS;
static constexpr uint8_t BLE_MAX_BONDS = hal::IBluetoothController::MAX_BONDED_DEVICES;
static constexpr uint32_t BLE_SCAN_TIMEOUT_MS = 8000;
/// The scan list opens at the latest this long after the scan started.
static constexpr uint32_t BLE_SCAN_DEADLINE_MS = BLE_SCAN_TIMEOUT_MS + 1000;

/** \brief Bluetooth menu and scan state. */

static ListView* s_bluetoothMenu = nullptr;
static ListItem s_bluetoothItems[BT_MENU_MAX_ITEMS];
static BtRow s_bluetoothRows[BT_MENU_MAX_ITEMS];
static uint8_t s_bluetoothRowCount = 0;
static core::ModuleMenuItem s_bluetoothModuleItems[BT_MENU_MAX_ITEMS];
static uint8_t s_bluetoothModuleCount = 0;
static uint8_t s_bluetoothModuleRow = 0;  // row of the first module entry

/** \brief BLE scan result list state. */
static ListView* s_bleScanView = nullptr;
static EXT_RAM_BSS_ATTR ListItem s_bleScanItems[BLE_MAX_SCAN_RESULTS];
static EXT_RAM_BSS_ATTR hal::BleScanResult s_bleScanResults[BLE_MAX_SCAN_RESULTS];
static uint8_t s_bleScanCount = 0;
/// A device scan runs; bluetoothMenuProcess() opens its list when it ends.
static bool s_bleScanPending = false;
static uint32_t s_bleScanStartMs = 0;

/** \brief Paired (bonded) device list state. */
static ListView* s_pairedView = nullptr;
static ListItem s_pairedItems[BLE_MAX_BONDS];
static hal::BleBondInfo s_pairedBonds[BLE_MAX_BONDS];
static char s_pairedLabels[BLE_MAX_BONDS][24];
static uint8_t s_pairedCount = 0;
static hal::BleBondInfo s_forgetTarget = {};

/** \brief PSRAM-backed text buffer used for BLE status details. */
static constexpr size_t BLE_STATUS_BUF_SIZE = 256;
static EXT_RAM_BSS_ATTR char s_bleStatusBuf[BLE_STATUS_BUF_SIZE];

/** \brief Handles Bluetooth menu selection. */
static void onBluetoothMenuSelect(uint16_t index, void* userData);
/** \brief Toggles BLE controller enabled state. */
static void toggleBluetoothEnable();
/** \brief Switches the BLE serial console (its module) on or off. */
static void toggleBleSerial();
/** \brief Shows BLE status and adapter information. */
static void showBluetoothStatus();
/** \brief Starts BLE scan and opens result list. */
static void startBluetoothScan();
/** \brief Shows the list of paired (bonded) devices. */
static void showPairedDevices();
/** \brief Opens the view that makes the badge visible for pairing with a host. */
static void showMakeVisible();
/** \brief Asks, then forgets every bond. */
static void confirmForgetAll();

static const char* bluetoothPowerLabel();
static const char* bleSerialLabel();

// Menu action ids of the Bluetooth menu rows.
static constexpr const char* ID_BT_POWER = "bt.power";
static constexpr const char* ID_BT_VISIBLE = "bt.visible";
static constexpr const char* ID_BT_PAIRED = "bt.paired";
static constexpr const char* ID_BT_CONNECT = "bt.connect";
static constexpr const char* ID_BT_DEVICES = "bt.devices";
static constexpr const char* ID_BT_SERIAL = "bt.serial";
static constexpr const char* ID_BT_BEACON = "bt.beacon";
static constexpr const char* ID_BT_SCAN = "bt.scan";
static constexpr const char* ID_BT_DETAILS = "bt.details";
static constexpr const char* ID_BT_FORGET_ALL = "bt.forget_all";

static const MenuAction kBluetoothActions[] = {
    {ID_BT_POWER,      "core.bluetooth",           toggleBluetoothEnable, IconId::BLUETOOTH, bluetoothPowerLabel},
    {ID_BT_VISIBLE,    "core.ble_pairing_menu",    showMakeVisible,       IconId::BLUETOOTH},
    {ID_BT_PAIRED,     "core.ble_paired_devices",  showPairedDevices,     IconId::BLUETOOTH},
    {ID_BT_CONNECT,    "core.blec_connect",        showBleClientConnect,  IconId::BLUETOOTH},
    {ID_BT_DEVICES,    "core.blec_devices",        showBleClientDevices,  IconId::BLUETOOTH},
    {ID_BT_SERIAL,     "core.ble_serial",          toggleBleSerial,       IconId::CHAT,      bleSerialLabel},
    {ID_BT_BEACON,     "core.msg_beacon",          showBeaconMenu,        IconId::BEACON},
    {ID_BT_SCAN,       "core.ble_scan",            startBluetoothScan,    IconId::BLUETOOTH},
    {ID_BT_DETAILS,    "core.details",             showBluetoothStatus,   IconId::INFO},
    {ID_BT_FORGET_ALL, "core.ble_forget_all",      confirmForgetAll},
};
static MenuActionTable s_bluetoothActions(kBluetoothActions, std::size(kBluetoothActions));

/**
 * \brief Renders one BLE scan row with signal bars and RSSI text.
 * \param gfx Display graphics context.
 * \param item List item containing `BleScanResult` in `userData`.
 * \param index Row index.
 * \param x Row left position.
 * \param y Row top position.
 * \param w Row width.
 * \param h Row height.
 * \param selected Whether row is selected.
 * \param userCtx Optional renderer context.
 * \return `true` when rendered.
 */
static bool renderBleRow(Gdey029T94* gfx, const ListItem& item,
                         uint16_t index, int x, int y, int w, int h,
                         bool selected, void* userCtx) {
    (void)index;
    (void)h;
    (void)w;
    (void)userCtx;
    if (!gfx || !item.userData) return false;

    const auto* dev = reinterpret_cast<const hal::BleScanResult*>(item.userData);

    gfx->setFont(nullptr);
    gfx->setTextSize(1);
    int baseline = y + 6;

    drawSignalBars(gfx, x + 4, baseline - 6, dev->rssi, selected, BLE_SIGNAL_RANGE);

    // Device name (truncated to fit available width)
    char nameDisplay[36];
    strncpy(nameDisplay, dev->name, sizeof(nameDisplay) - 1);
    nameDisplay[sizeof(nameDisplay) - 1] = '\0';
    gfx->setCursor(x + 22, baseline);
    render::printText(gfx, nameDisplay);

    // RSSI value on the right
    char rssiBuf[8];
    snprintf(rssiBuf, sizeof(rssiBuf), "%d", dev->rssi);
    int16_t rx1, ry1;
    uint16_t rw, rh;
    gfx->getTextBounds(rssiBuf, 0, 0, &rx1, &ry1, &rw, &rh);
    gfx->setCursor(x + w - rw - 4, baseline);
    gfx->print(rssiBuf);

    return true;
}

/**
 * \brief Sorts BLE scan results by RSSI descending.
 */
static void sortBleScanResults() {
    for (uint8_t i = 0; i < s_bleScanCount; i++) {
        for (uint8_t j = i + 1; j < s_bleScanCount; j++) {
            if (s_bleScanResults[j].rssi > s_bleScanResults[i].rssi) {
                hal::BleScanResult temp = s_bleScanResults[i];
                s_bleScanResults[i] = s_bleScanResults[j];
                s_bleScanResults[j] = temp;
            }
        }
    }
}

/**
 * \brief Whether the BLE serial switch is on: its module is enabled and runs.
 * \param index Registry index of the BLE serial module.
 */
static bool bleSerialOn(uint8_t index) {
    auto& reg = core::ModuleRegistry::instance();
    const core::IModule* module = reg.getModuleAt(index);
    return reg.isModuleEnabled(index) && module &&
           module->getState() == core::ServiceState::STARTED;
}

/**
 * \brief Appends one Bluetooth menu row.
 */
static void addBluetoothRow(BtRow row, const char* id, const char* label, uint8_t icon = 0,
                            bool iconDisabled = false) {
    if (s_bluetoothRowCount >= BT_MENU_MAX_ITEMS) return;
    s_bluetoothItems[s_bluetoothRowCount] = {label, icon, iconDisabled, nullptr, id};
    s_bluetoothRows[s_bluetoothRowCount++] = row;
}

/**
 * \brief Builds the Bluetooth menu rows: switch, pairing and bonds, BLE
 *        serial (when built), beacon, the BLE entries of the started modules,
 *        scan, details and forget-all.
 */
static void buildBluetoothMenu() {
    auto* ble = hal::getBluetoothControllerInstance();
    const bool enabled = ble && ble->isEnabled();
    const int serialIdx = core::ModuleRegistry::instance().findModuleIndex(BLE_SERIAL_MODULE);

    s_bluetoothRowCount = 0;
    addBluetoothRow(BtRow::ENABLE, ID_BT_POWER, bluetoothPowerLabel(), enabled ? '*' : 0);
    addBluetoothRow(BtRow::PAIR, ID_BT_VISIBLE, ui::tr("core.ble_pairing_menu"));
    addBluetoothRow(BtRow::PAIRED, ID_BT_PAIRED, ui::tr("core.ble_paired_devices"), 0, !enabled);
    addBluetoothRow(BtRow::CLIENT_CONNECT, ID_BT_CONNECT, ui::tr("core.blec_connect"), 0, !enabled);
    addBluetoothRow(BtRow::CLIENT_DEVICES, ID_BT_DEVICES, ui::tr("core.blec_devices"), 0, !enabled);
    if (serialIdx >= 0) {
        const bool serialOn = bleSerialOn(static_cast<uint8_t>(serialIdx));
        addBluetoothRow(BtRow::SERIAL, ID_BT_SERIAL, bleSerialLabel(), serialOn ? '*' : 0);
    }
    addBluetoothRow(BtRow::BEACON, ID_BT_BEACON, ui::tr("core.msg_beacon"));

    s_bluetoothModuleRow = s_bluetoothRowCount;
    constexpr uint8_t BOTTOM_ROWS = 3;
    s_bluetoothModuleCount = core::ModuleRegistry::instance().getMenuItems(
        core::MenuLocation::BLUETOOTH_MENU, s_bluetoothModuleItems,
        BT_MENU_MAX_ITEMS - s_bluetoothRowCount - BOTTOM_ROWS);
    for (uint8_t i = 0; i < s_bluetoothModuleCount; i++) {
        addBluetoothRow(BtRow::MODULE, s_bluetoothModuleItems[i].id, s_bluetoothModuleItems[i].label);
    }

    addBluetoothRow(BtRow::SCAN, ID_BT_SCAN, ui::tr("core.ble_scan"), 0, !enabled);
    addBluetoothRow(BtRow::DETAILS, ID_BT_DETAILS, ui::tr("core.details"));
    addBluetoothRow(BtRow::FORGET_ALL, ID_BT_FORGET_ALL, ui::tr("core.ble_forget_all"), 0, !enabled);

    if (s_bluetoothMenu) {
        s_bluetoothMenu->init(ui::tr("core.bluetooth"), s_bluetoothItems, s_bluetoothRowCount);
    }
}

/**
 * \brief Rebuilds the Bluetooth menu in place, keeping the selection.
 */
void rebuildBluetoothMenu() {
    if (!s_bluetoothMenu) return;
    s_bluetoothMenu->preservePosition();
    buildBluetoothMenu();
}

/**
 * \brief Shows the Bluetooth menu at its first row.
 */
void showBluetoothMenu() {
    if (!s_bluetoothMenu) {
        s_bluetoothMenu = new ListView();
        s_bluetoothMenu->setOnSelect(onBluetoothMenuSelect);
    }

    buildBluetoothMenu();
    ViewStack::instance().push(s_bluetoothMenu);
}

/**
 * \brief Handles Bluetooth menu selection and dispatches actions.
 * \param index Selected menu index.
 * \param userData Optional callback user data.
 */
static void onBluetoothMenuSelect(uint16_t index, void* userData) {
    (void)userData;
    if (index >= s_bluetoothRowCount) return;

    switch (s_bluetoothRows[index]) {
        case BtRow::ENABLE:
            toggleBluetoothEnable();
            return;
        case BtRow::PAIR:
            showMakeVisible();
            return;
        case BtRow::PAIRED:
            showPairedDevices();
            return;
        case BtRow::CLIENT_CONNECT:
            showBleClientConnect();
            return;
        case BtRow::CLIENT_DEVICES:
            showBleClientDevices();
            return;
        case BtRow::SERIAL:
            toggleBleSerial();
            return;
        case BtRow::BEACON:
            showBeaconMenu();
            return;
        case BtRow::MODULE:
            openModuleMenuItem(s_bluetoothModuleItems[index - s_bluetoothModuleRow]);
            return;
        case BtRow::SCAN:
            startBluetoothScan();
            return;
        case BtRow::DETAILS:
            showBluetoothStatus();
            return;
        case BtRow::FORGET_ALL:
            confirmForgetAll();
            return;
    }
}

static void showMakeVisible() {
    static BlePairingView s_blePairingView;
    ViewStack::instance().push(&s_blePairingView);
}

static void confirmForgetAll() {
    askConfirm(ui::tr("core.ble_forget_all_confirm"), [](void*) {
        auto* ble = hal::getBluetoothControllerInstance();
        if (!ble || !ble->isEnabled()) {
            showToastError(ui::tr("core.hw_not_available"));
            return;
        }
        ble->clearAllBonds();
        showToastSuccess(ui::tr("core.ble_bonds_cleared"));
    });
}

/** \brief Label of the Bluetooth switch with its state. */
static const char* bluetoothPowerLabel() {
    auto* ble = hal::getBluetoothControllerInstance();
    return ui::tr(ble && ble->isEnabled() ? "core.bluetooth_on" : "core.bluetooth_off");
}

/** \brief Label of the BLE serial switch with its state. */
static const char* bleSerialLabel() {
    const int index = core::ModuleRegistry::instance().findModuleIndex(BLE_SERIAL_MODULE);
    return ui::tr(index >= 0 && bleSerialOn(static_cast<uint8_t>(index)) ? "core.ble_serial_on"
                                                                          : "core.ble_serial_off");
}

/**
 * \brief Switches the BLE serial module on or off; switching it on turns
 *        Bluetooth on first.
 */
static void toggleBleSerial() {
    const int index = core::ModuleRegistry::instance().findModuleIndex(BLE_SERIAL_MODULE);
    if (index < 0) return;
    const bool on = !bleSerialOn(static_cast<uint8_t>(index));
    if (on) {
        auto* ble = hal::getBluetoothControllerInstance();
        if (ble && !ble->isEnabled() && !ble->enable()) {
            showToastError(ui::tr("core.failed"));
            return;
        }
    }
    setModuleRunning(static_cast<uint8_t>(index), on);
}

/** \brief Switches Bluetooth off and refreshes the related menus. */
static void switchBluetoothOff(hal::IBluetoothController& ble) {
    ble.disable();
    showToastInfo(ui::tr("core.bluetooth_off"));
    ui_rebuild_menus();
}

/**
 * \brief Bluetooth emergency off: pauses the speech output's Bluetooth
 *        transports until the next reboot and switches Bluetooth off.
 */
static void emergencyBluetoothOff(void*) {
    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble) return;
    ui::a11y::pauseBluetooth();
    switchBluetoothOff(*ble);
}

/**
 * \brief Toggles BLE enable state and refreshes related menus. While the
 *        speech output uses Bluetooth, switching it off asks first and then
 *        pauses the speech output's Bluetooth transports.
 */
static void toggleBluetoothEnable() {
    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble) {
        showToastError(ui::tr("core.hw_not_available"));
        return;
    }

    if (ble->isEnabled()) {
        if (ui::a11y::bluetoothLinks()) {
            askConfirm(ui::tr("core.ble_a11y_emergency_off"), emergencyBluetoothOff);
            return;
        }
        switchBluetoothOff(*ble);
        return;
    }
    if (ble->enable()) {
        showToastSuccess(ui::tr("core.bluetooth_on"));
    } else {
        showToastError(ui::tr("core.ble_start_failed"));
    }
    ui_rebuild_menus();
}

/**
 * \brief BLE STATUS - prints the radio state, the address and whether a
 *        host is connected.
 */
static void cmdBleStatus(const char*) {
    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble) {
        serial::Console::printf("ERROR: Bluetooth not available\r\n");
        return;
    }
    serial::Console::printf("Enabled:   %s\r\n", ble->isEnabled() ? "yes" : "no");
    uint8_t mac[6] = {};
    if (ble->getMacAddress(mac)) {
        serial::Console::printf("MAC:       %02X:%02X:%02X:%02X:%02X:%02X\r\n",
                                mac[5], mac[4], mac[3], mac[2], mac[1], mac[0]);
    }
    serial::Console::printf("Connected: %s\r\n", ble->isConnected() ? "yes" : "no");
    serial::Console::printf("Links:     %u of %u\r\n", static_cast<unsigned>(ble->connectionCount()),
                            static_cast<unsigned>(hal::IBluetoothController::MAX_CONNECTIONS));
    serial::Console::printf("Advertising: %s\r\n", ble->isAdvertising() ? "yes" : "no");
    if (ble->getState() == core::ServiceState::ERROR) {
        serial::Console::printf("Failed:    restart the badge\r\n");
    }
    serial::Console::printf("OK\r\n");
}

/**
 * \brief Switches the radio like the Bluetooth switch of Settings > Bluetooth;
 *        Bluetooth stays on while the speech output uses it.
 * \param on Wanted state.
 */
static void setBluetoothFromShell(bool on) {
    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble) {
        serial::Console::printf("ERROR: Bluetooth not available\r\n");
        return;
    }
    if (ble->isEnabled() == on) {
        serial::Console::printf("OK: already %s\r\n", on ? "on" : "off");
        return;
    }
    if (on) {
        if (!ble->enable()) {
            serial::Console::printf("ERROR: Failed to enable Bluetooth\r\n");
            return;
        }
    } else {
        if (ui::a11y::bluetoothLinks()) {
            serial::Console::printf("ERROR: speech output uses Bluetooth, A11Y OFF first\r\n");
            return;
        }
        ble->disable();
    }
    ui_rebuild_menus();
    serial::Console::printf("OK: Bluetooth %s\r\n", on ? "on" : "off");
}

static void cmdBleOn(const char*) { setBluetoothFromShell(true); }
static void cmdBleOff(const char*) { setBluetoothFromShell(false); }

static const serial::SubCommand kBleSubs[] = {
    {"STATUS", "", "Show radio state, address and connection", cmdBleStatus},
    {"ON",     "", "Turn Bluetooth on",                       cmdBleOn},
    {"OFF",    "", "Turn Bluetooth off",                      cmdBleOff},
    {nullptr, nullptr, nullptr, nullptr},
};

static void cmdBle(const char* args) { serial::dispatchSubCommand("BLE", args, kBleSubs); }

bool registerBluetoothSerialCommand() {
    return serial::getCommandRegistry().registerCommand(
        {"BLE", "Bluetooth: STATUS/ON/OFF", cmdBle, "bluetooth", true, kBleSubs});
}

/**
 * \brief Builds and shows BLE status information view.
 */
static void showBluetoothStatus() {
    auto* ble = hal::getBluetoothControllerInstance();
    char* info = s_bleStatusBuf;
    memset(info, 0, BLE_STATUS_BUF_SIZE);
    size_t pos = 0;

    auto append = [&](const char* fmt, ...) {
        if (pos >= BLE_STATUS_BUF_SIZE) return;
        va_list args;
        va_start(args, fmt);
        int written = vsnprintf(info + pos, BLE_STATUS_BUF_SIZE - pos, fmt, args);
        va_end(args);
        if (written > 0) {
            size_t w = static_cast<size_t>(written);
            pos += (w < (BLE_STATUS_BUF_SIZE - pos)) ? w : (BLE_STATUS_BUF_SIZE - pos - 1);
        }
    };

    if (ble) {
        append("BLE: %s\n", ble->isEnabled() ? "ON" : "OFF");

        uint8_t mac[6] = {};
        if (ble->getMacAddress(mac)) {
            append("MAC: %02X:%02X:%02X:%02X:%02X:%02X\n",
                   mac[5], mac[4], mac[3], mac[2], mac[1], mac[0]);
        }

        if (ble->isConnected()) {
            append("\n%s\n", ui::tr("core.ble_connected_to"));
            uint8_t peer[6] = {};
            uint8_t peerType = 0;
            if (ble->getPeerIdAddr(ble->getConnectionHandle(), peer, &peerType)) {
                append("%02X:%02X:%02X:%02X:%02X:%02X %s\n", peer[5], peer[4], peer[3], peer[2],
                       peer[1], peer[0], peerType == 0 ? "pub" : "rnd");
            }
            append("%s: %d dBm\n", ui::tr("core.signal"), ble->getRssi());
        } else {
            append("\n%s\n", ui::tr("core.ble_not_connected"));
        }

        append("\nName: %s\n", ble->getDeviceName());
    }

    showInfo(ui::tr("core.details"), info);
}

// ===========================================================================
// Async BLE device-name resolution
//
// Devices that advertise no name show their MAC. Once the scan list is on
// screen, this state machine iterates over those devices, connects, reads the
// GATT Device Name characteristic (0x2A00 in the Generic Access service
// 0x1800), and updates the row in place. One device at a time, hard-capped at
// BLE_RESOLVE_DEVICE_TIMEOUT_MS each. GATT callbacks run on the NimBLE host
// task and only set flags/data; the UI tick drives transitions and the
// (display-touching) row update. Aborted when the view closes.
// ===========================================================================

static constexpr uint16_t BLE_GAP_SVC_UUID  = 0x1800;  // Generic Access
static constexpr uint16_t BLE_DEV_NAME_UUID = 0x2A00;   // Device Name
static constexpr uint32_t BLE_RESOLVE_DEVICE_TIMEOUT_MS = 5000;
static constexpr uint32_t BLE_RESOLVE_SETTLE_TIMEOUT_MS = 800;

enum class BleResolvePhase : uint8_t { Idle, Begin, Connecting, Discovering, Reading, Settle };

static BleResolvePhase s_resolvePhase   = BleResolvePhase::Idle;
static bool            s_resolveActive   = false;
static uint8_t         s_resolveIndex    = 0;
static uint16_t        s_resolveConn     = 0xFFFF;
static uint16_t        s_resolveNameHandle = 0;
static uint32_t        s_resolveDeviceStartMs = 0;
static uint32_t        s_resolveSettleStartMs = 0;

// Set by NimBLE-task callbacks, consumed by the UI tick.
static volatile bool     s_evtConnected    = false;
static volatile bool     s_evtDiscovered   = false;
static volatile bool     s_evtGotName      = false;
static volatile bool     s_evtDisconnected = false;
static volatile uint16_t s_evtConnHandle   = 0xFFFF;
static volatile uint16_t s_evtNameHandle   = 0;
static char              s_resolveNameBuf[32];

using BleListenerToken = hal::IBluetoothController::ListenerToken;
static constexpr BleListenerToken kInvalidListener = hal::IBluetoothController::INVALID_LISTENER;
static BleListenerToken s_tokResConn = kInvalidListener;
static BleListenerToken s_tokResDisc = kInvalidListener;
static BleListenerToken s_tokResSvc  = kInvalidListener;
static BleListenerToken s_tokResRead = kInvalidListener;

static void bleResolveStop();
static void bleResolveBeginNext(uint32_t nowMs);

/** \brief Formats a scan result's MAC the same way as the no-name fallback. */
static void bleResolveMac(const hal::BleScanResult& d, char* out, size_t n) {
    snprintf(out, n, "%02X:%02X:%02X:%02X:%02X:%02X",
             d.mac[5], d.mac[4], d.mac[3], d.mac[2], d.mac[1], d.mac[0]);
}

/** \brief True when the row still shows the MAC fallback (no name yet). */
static bool bleDeviceNeedsName(uint8_t i) {
    char mac[18];
    bleResolveMac(s_bleScanResults[i], mac, sizeof(mac));
    return strcmp(s_bleScanResults[i].name, mac) == 0;
}

static void bleResolveClearEvents() {
    s_evtConnected = false;
    s_evtDiscovered = false;
    s_evtGotName = false;
    s_evtDisconnected = false;
    s_evtConnHandle = 0xFFFF;
    s_evtNameHandle = 0;
}

// ---- GATT callbacks (NimBLE host task) ----
static void rOnConnect(uint16_t connHandle) {
    if (!s_resolveActive) return;
    s_evtConnHandle = connHandle;
    s_evtConnected  = true;
}
static void rOnDisconnect(uint16_t connHandle, int /*reason*/) {
    if (!s_resolveActive) return;
    if (connHandle == s_resolveConn) s_evtDisconnected = true;
}
static void rOnServiceDiscovered(uint16_t connHandle,
        const hal::IBluetoothController::DiscoveredService* svc, bool complete) {
    if (!s_resolveActive || connHandle != s_resolveConn) return;
    if (svc) {
        const hal::BleUuid want = hal::BleUuid::from16(BLE_DEV_NAME_UUID);
        for (uint8_t i = 0; i < svc->numCharacteristics; i++) {
            if (svc->characteristics[i].uuid == want) {
                s_evtNameHandle = svc->characteristics[i].valueHandle;
                break;
            }
        }
    }
    if (complete) s_evtDiscovered = true;
}
static void rOnCharRead(uint16_t connHandle, uint16_t /*attrHandle*/,
        const uint8_t* data, uint16_t len) {
    if (!s_resolveActive || connHandle != s_resolveConn) return;
    uint16_t n = 0;
    if (data && len > 0) {
        const uint16_t cap = sizeof(s_resolveNameBuf) - 1;
        n = len < cap ? len : cap;
        memcpy(s_resolveNameBuf, data, n);
    }
    s_resolveNameBuf[n] = '\0';
    s_evtGotName = true;
}

/** \brief Tears down the current attempt and waits briefly for a clean stack. */
static void bleResolveCleanupToSettle(uint32_t nowMs) {
    auto* ble = hal::getBluetoothControllerInstance();
    if (ble) {
        ble->cancelConnect();
        if (s_resolveConn != 0xFFFF) ble->disconnectHandle(s_resolveConn);
    }
    s_evtDisconnected = false;
    s_resolvePhase = BleResolvePhase::Settle;
    s_resolveSettleStartMs = nowMs;
}

/** \brief Starts resolving the next device that still shows its MAC. */
static void bleResolveBeginNext(uint32_t nowMs) {
    auto* ble = hal::getBluetoothControllerInstance();
    while (s_resolveIndex < s_bleScanCount && !bleDeviceNeedsName(s_resolveIndex)) {
        s_resolveIndex++;
    }
    if (!ble || s_resolveIndex >= s_bleScanCount) {
        LOG_I(TAG, "Name resolve done");
        bleResolveStop();
        return;
    }
    bleResolveClearEvents();
    s_resolveConn = 0xFFFF;
    s_resolveNameHandle = 0;
    const auto& dev = s_bleScanResults[s_resolveIndex];
    LOG_I(TAG, "Resolving [%u] %02X:%02X:%02X:%02X:%02X:%02X (addrType %u)",
          s_resolveIndex, dev.mac[5], dev.mac[4], dev.mac[3],
          dev.mac[2], dev.mac[1], dev.mac[0], dev.addrType);
    if (!ble->connect(dev.mac, dev.addrType)) {
        LOG_W(TAG, "connect() rejected for index %u", s_resolveIndex);
        s_resolveIndex++;
        bleResolveBeginNext(nowMs);  // bounded by scan count
        return;
    }
    s_resolvePhase = BleResolvePhase::Connecting;
    s_resolveDeviceStartMs = nowMs;
}

static void bleResolveStart() {
    if (s_resolveActive) return;
    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble || !ble->isEnabled() || s_bleScanCount == 0) {
        LOG_W(TAG, "Name resolve not started (ble=%d enabled=%d count=%u)",
              ble != nullptr, ble && ble->isEnabled(), s_bleScanCount);
        return;
    }

    uint8_t need = 0;
    for (uint8_t i = 0; i < s_bleScanCount; i++) {
        if (bleDeviceNeedsName(i)) need++;
    }
    LOG_I(TAG, "Name resolve start: %u of %u device(s) need a name", need, s_bleScanCount);

    s_tokResConn = ble->addConnectionCallback(rOnConnect);
    s_tokResDisc = ble->addDisconnectionCallback(rOnDisconnect);
    s_tokResSvc  = ble->addServiceDiscoveryCallback(rOnServiceDiscovered);
    s_tokResRead = ble->addCharacteristicReadCallback(rOnCharRead);

    s_resolveActive     = true;
    s_resolveIndex      = 0;
    s_resolveConn       = 0xFFFF;
    s_resolveNameHandle = 0;
    bleResolveClearEvents();
    s_resolvePhase = BleResolvePhase::Begin;
}

static void bleResolveStop() {
    auto* ble = hal::getBluetoothControllerInstance();
    if (ble) {
        ble->cancelConnect();
        if (s_resolveConn != 0xFFFF) ble->disconnectHandle(s_resolveConn);
        if (s_tokResConn != kInvalidListener) ble->removeConnectionCallback(s_tokResConn);
        if (s_tokResDisc != kInvalidListener) ble->removeDisconnectionCallback(s_tokResDisc);
        if (s_tokResSvc  != kInvalidListener) ble->removeServiceDiscoveryCallback(s_tokResSvc);
        if (s_tokResRead != kInvalidListener) ble->removeCharacteristicReadCallback(s_tokResRead);
    }
    s_tokResConn = s_tokResDisc = s_tokResSvc = s_tokResRead = kInvalidListener;
    s_resolveActive = false;
    s_resolvePhase  = BleResolvePhase::Idle;
    s_resolveConn   = 0xFFFF;
    s_resolveNameHandle = 0;
}

static void bleResolveTick(uint32_t nowMs) {
    if (!s_resolveActive) return;
    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble) { bleResolveStop(); return; }

    const bool deadline = (nowMs - s_resolveDeviceStartMs) > BLE_RESOLVE_DEVICE_TIMEOUT_MS;

    switch (s_resolvePhase) {
    case BleResolvePhase::Begin:
        bleResolveBeginNext(nowMs);
        break;

    case BleResolvePhase::Connecting:
        if (s_evtConnected) {
            s_resolveConn  = s_evtConnHandle;
            s_evtConnected = false;
            LOG_I(TAG, "Connected (handle=%u), discovering Generic Access", s_resolveConn);
            if (ble->discoverServiceByUuid(s_resolveConn, hal::BleUuid::from16(BLE_GAP_SVC_UUID))) {
                s_resolvePhase = BleResolvePhase::Discovering;
            } else {
                LOG_W(TAG, "discoverServiceByUuid failed");
                bleResolveCleanupToSettle(nowMs);
            }
        } else if (deadline) {
            LOG_W(TAG, "Connect timeout for index %u", s_resolveIndex);
            bleResolveCleanupToSettle(nowMs);
        }
        break;

    case BleResolvePhase::Discovering:
        if (s_evtDiscovered) {
            s_evtDiscovered = false;
            if (s_evtNameHandle != 0 &&
                ble->readCharacteristic(s_resolveConn, s_evtNameHandle)) {
                s_resolveNameHandle = s_evtNameHandle;
                LOG_I(TAG, "Reading Device Name (handle=%u)", s_resolveNameHandle);
                s_resolvePhase = BleResolvePhase::Reading;
            } else {
                LOG_W(TAG, "No Device Name characteristic (handle=%u)", s_evtNameHandle);
                bleResolveCleanupToSettle(nowMs);
            }
        } else if (deadline) {
            LOG_W(TAG, "Discovery timeout for index %u", s_resolveIndex);
            bleResolveCleanupToSettle(nowMs);
        }
        break;

    case BleResolvePhase::Reading:
        if (s_evtGotName) {
            s_evtGotName = false;
            if (s_resolveNameBuf[0] != '\0' && s_bleScanView) {
                char* dst = s_bleScanResults[s_resolveIndex].name;
                core::cp437::displaySafe(s_resolveNameBuf, dst, sizeof(s_bleScanResults[s_resolveIndex].name));
                LOG_I(TAG, "Resolved [%u] name '%s'", s_resolveIndex, dst);
                s_bleScanView->updateItem(s_resolveIndex);
            } else {
                LOG_W(TAG, "Empty Device Name for index %u", s_resolveIndex);
            }
            bleResolveCleanupToSettle(nowMs);
        } else if (deadline) {
            LOG_W(TAG, "Read timeout for index %u", s_resolveIndex);
            bleResolveCleanupToSettle(nowMs);
        }
        break;

    case BleResolvePhase::Settle:
        if (s_evtDisconnected ||
            (nowMs - s_resolveSettleStartMs) > BLE_RESOLVE_SETTLE_TIMEOUT_MS) {
            s_resolveIndex++;
            bleResolveBeginNext(nowMs);
        }
        break;

    case BleResolvePhase::Idle:
    default:
        break;
    }
}

/**
 * \brief ListView for the BLE scan results that drives async name resolution
 *        while visible and cancels it when the view closes.
 */
class BleScanView : public ListView {
public:
    void onEnter(void* context) override { ListView::onEnter(context); bleResolveStart(); }
    void onResume() override { ListView::onResume(); bleResolveStart(); }
    void onExit() override { bleResolveStop(); ListView::onExit(); }
    void onTick(uint32_t nowMs) override { bleResolveTick(nowMs); }
    const char* getName() const override { return "BleScanView"; }
};

/**
 * \brief Starts a BLE device scan; bluetoothMenuProcess() shows its results
 *        when it ends, so the main loop keeps running meanwhile.
 */
static void startBluetoothScan() {
    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble || !ble->isEnabled()) {
        showToastError(ui::tr("core.hw_not_available"));
        return;
    }
    if (s_bleScanPending) return;

    showToastInfo(ui::tr("core.ble_scanning"), 0);
    s_bleScanCount = 0;
    if (!ble->startScan(BLE_SCAN_TIMEOUT_MS)) {
        hideToast();
        showToastInfo(ui::tr("core.ble_no_devices"));
        return;
    }
    s_bleScanPending = true;
    s_bleScanStartMs = static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

/**
 * \brief Shows the results of the finished device scan in a list view.
 */
static void showBluetoothScanResults() {
    auto* ble = hal::getBluetoothControllerInstance();
    s_bleScanCount = ble ? ble->getScanResults(s_bleScanResults, BLE_MAX_SCAN_RESULTS) : 0;

    sortBleScanResults();
    hideToast();

    LOG_I(TAG, "BLE scan complete: %u device(s) found", s_bleScanCount);

    if (s_bleScanCount == 0) {
        showToastInfo(ui::tr("core.ble_no_devices"));
        return;
    }

    if (!s_bleScanView) {
        s_bleScanView = new BleScanView();
        s_bleScanView->setItemRenderer(renderBleRow, nullptr);
    }

    for (uint8_t i = 0; i < s_bleScanCount; i++) {
        char* name = s_bleScanResults[i].name;
        core::cp437::displaySafe(name, name, sizeof(s_bleScanResults[i].name));
        s_bleScanItems[i] = {name, 0, false, &s_bleScanResults[i]};
    }

    // Persisted: ListView::init() stores the title pointer, it must not be a
    // stack buffer that dangles after this function returns.
    static char title[32];
    snprintf(title, sizeof(title), "%s (%d)", ui::tr("core.ble_scan"), s_bleScanCount);
    s_bleScanView->init(title, s_bleScanItems, s_bleScanCount);
    ViewStack::instance().push(s_bleScanView);
}

void bluetoothMenuProcess(uint32_t nowMs) {
    bleClientMenuProcess(nowMs);
    if (!s_bleScanPending) return;
    auto* ble = hal::getBluetoothControllerInstance();
    // Y or N on the scanning toast cancels the scan.
    if (!isToastShown()) {
        s_bleScanPending = false;
        if (ble) ble->stopScan();
        return;
    }
    // Signed: the scan start is stamped after this tick's nowMs was taken.
    if (ble && !ble->isScanComplete() &&
        static_cast<int32_t>(nowMs - s_bleScanStartMs) <= static_cast<int32_t>(BLE_SCAN_DEADLINE_MS)) {
        return;
    }
    s_bleScanPending = false;
    showBluetoothScanResults();
}

// ===========================================================================
// Paired (bonded) device list
// ===========================================================================

/**
 * \brief Rebuilds the paired-device list from the current bond store.
 */
static void rebuildPairedList() {
    auto* ble = hal::getBluetoothControllerInstance();
    s_pairedCount = ble ? ble->getBondedDevices(s_pairedBonds, BLE_MAX_BONDS) : 0;

    for (uint8_t i = 0; i < s_pairedCount; i++) {
        const auto& b = s_pairedBonds[i];
        char addr[hal::BLE_ADDR_TEXT_SIZE];
        hal::formatBleAddr(b.addr, addr);
        snprintf(s_pairedLabels[i], sizeof(s_pairedLabels[i]), "%s %s", addr,
                 b.addrType == 0 ? "pub" : "rnd");
        s_pairedItems[i] = {s_pairedLabels[i],
                            static_cast<uint8_t>(b.connected ? '*' : 0),
                            false, &s_pairedBonds[i]};
        s_pairedItems[i].alt = b.connected ? ui::tr("core.connected") : nullptr;
    }

    if (s_pairedView) {
        s_pairedView->init(ui::tr("core.ble_paired_devices"), s_pairedItems, s_pairedCount);
        s_pairedView->setEmptyText(ui::tr("core.ble_no_paired"));
    }
}

/**
 * \brief Confirmed-forget handler: unpairs the selected device and refreshes.
 */
static void onForgetConfirm(void*) {
    auto* ble = hal::getBluetoothControllerInstance();
    if (ble) {
        ble->forgetBond(s_forgetTarget.addr, s_forgetTarget.addrType);
        showToastSuccess(ui::tr("core.deleted"));
    }
    rebuildPairedList();
}

/**
 * \brief Asks for confirmation to forget the selected paired device.
 * \param index Selected list index.
 * \param userData Unused.
 */
static void onPairedSelect(uint16_t index, void* userData) {
    (void)userData;
    if (index >= s_pairedCount) return;
    s_forgetTarget = s_pairedBonds[index];
    askConfirm(ui::tr("core.ble_forget_one"), onForgetConfirm);
}

/**
 * \brief Builds and shows the paired-device list view.
 */
static void showPairedDevices() {
    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble || !ble->isEnabled()) {
        showToastError(ui::tr("core.hw_not_available"));
        return;
    }

    if (!s_pairedView) {
        s_pairedView = new ListView();
        s_pairedView->setOnSelect(onPairedSelect);
    }

    rebuildPairedList();
    ViewStack::instance().push(s_pairedView);
}

} // namespace cdc::ui
