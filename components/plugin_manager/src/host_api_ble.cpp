/**
 * \file host_api_ble.cpp
 * \brief BLE host API for plugins: read-only state, a single reserved GATT
 *        server service (peripheral), the central (GATT client) role, and
 *        RSSI tracking of one address.
 *
 * Threading: the NimBLE stack invokes the GATT write / central callbacks on
 * its own task. Those callbacks never call into WASM; they copy the payload
 * into a mutex-protected ring and set a pending flag. plg_ble_pump() runs on
 * the plugin tick task (under the plugin call mutex) and fires the plugin's
 * action, which then pulls the payload with a host_ble_consume_* call - the
 * same deferred pattern the command channel uses.
 *
 * Only one plugin GATT service slot exists (the reserved BluetoothController
 * slot) and one plugin owns the central role at a time, so peripheral and
 * central state is single-instance rather than a per-plugin table. The
 * consume functions serve only the plugin that owns the matching state.
 * Plugin characteristics require an encrypted, authenticated link; their
 * notifications and indications reach only subscribers on a secure bonded
 * link, and only a paired host reads or writes them, never a badge paired for
 * transfers. Central functions act only on the link that the owning plugin's
 * own host_ble_connect attempt opened, never on one the firmware opened or on
 * one to a peer the firmware holds a bond with.
 */

#include "cdc_hal/IBluetoothController.h"
#include "plugin_manager/host_api.h"
#include "esp_attr.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginManager.h"
#include "BleReservedUuid.h"
#include "cdc_msg/MessageProfile.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <mbedtls/platform_util.h>

#include <cstring>
#include <string>

using cdc::hal::IBluetoothController;
using cdc::hal::getBluetoothControllerInstance;
using cdc::hal::BleUuid;
using cdc::hal::GattServiceDef;
using cdc::hal::GattCharacteristic;
using cdc::hal::BleScanResult;
using cdc::hal::RssiSample;
using cdc::hal::RssiTrack;
namespace pm = cdc::plugin_manager;

extern "C" void* plg_get_active_plugin(void);

namespace {

constexpr uint16_t BLE_MAX_PAYLOAD = 244;   // default-MTU payload budget
constexpr uint32_t PLUGIN_SERVICE_HANDLE = 1;  // only one plugin GATT service exists
constexpr uint8_t  MAX_PLUGIN_CHARS = 6;  // host_ble_register_service: 1..6 characteristics
static_assert(MAX_PLUGIN_CHARS <= cdc::hal::IBluetoothController::MAX_CHARS_PER_SERVICE,
              "the controller must hold every plugin characteristic");
constexpr uint8_t  WRITE_RING = 4;
constexpr uint8_t  NOTIFY_RING = 4;
constexpr uint8_t  MAX_DISC_CHARS = 8;
constexpr uint16_t NO_CONN = 0xFFFF;
constexpr size_t   UUID_BYTES = 16;
constexpr uint8_t  BLE_ADDR_TYPE_MAX = 3;       // public, random and their identity forms
constexpr uint8_t  BLE_ADDR_RANDOM_BIT = 0x01;  // set in the two random address types
constexpr uint8_t  MAX_PLUGIN_SCAN_RESULTS = 32;  // scan results a plugin can read

// --- synchronisation between the NimBLE task and the plugin tick task ---
StaticSemaphore_t s_lock_buf;
SemaphoreHandle_t s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
struct Guard {
    Guard()  { xSemaphoreTake(s_lock, portMAX_DELAY); }
    ~Guard() { xSemaphoreGive(s_lock); }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
};

// --- peripheral (GATT server) state ---
// NimBLE writes the assigned attribute handle here; it stays valid across a
// deferred (BLE-disabled) registration that is only committed at enable().
uint16_t s_value_handles[MAX_PLUGIN_CHARS];
struct PeriphChar {
    uint8_t  uuid[16] = {};
    uint8_t  properties = 0;
    uint32_t write_action_id = 0;
};
struct {
    void*       plugin   = nullptr;
    bool        active   = false;
    uint8_t     uuid[16] = {};
    uint8_t     num_chars = 0;
    PeriphChar  chars[MAX_PLUGIN_CHARS];
} s_periph;

struct WriteEvt {
    uint32_t char_handle;
    uint16_t conn;
    uint16_t len;
    uint8_t  data[BLE_MAX_PAYLOAD];
};
WriteEvt s_wring[WRITE_RING];
volatile uint8_t s_wr_head = 0, s_wr_tail = 0;   // head=produced, tail=consumed

// Payload currently being delivered to a write action (tick-task only).
uint32_t s_cur_write_char = 0;
uint16_t s_cur_write_len  = 0;
uint8_t  s_cur_write_buf[BLE_MAX_PAYLOAD];

// --- central (GATT client) state ---
struct NotifyEvt { uint16_t value_handle; uint16_t len; uint8_t data[BLE_MAX_PAYLOAD]; };
struct WcEvt { uint16_t attr; int16_t status; };
constexpr uint8_t WC_RING = 4;
struct {
    // Plugin that called host_ble_connect; it owns the central role until it
    // unloads.
    void*    plugin = nullptr;
    bool     listeners_registered = false;
    // The link host_ble_connect opened, NO_CONN until it is up. Shared
    // GATT-client callbacks ignore events from any other connection.
    uint16_t conn = NO_CONN;
    // Peer of the plugin's last host_ble_connect; its connection is closed
    // when the plugin unloads.
    uint8_t  connect_addr[6] = {};
    uint8_t  connect_type = 0;
    bool     connect_pending = false;
    // IBluetoothController::connectAttempt() of that connect, 0 while it starts.
    // It stays after the plugin unloaded, so a link that comes up late is closed.
    uint32_t attempt = 0;
    // A scan started by this plugin is stopped when it unloads.
    void*    scan_plugin = nullptr;
    uint32_t discover_action_id = 0;
    uint32_t read_action_id     = 0;
    uint32_t notify_action_id   = 0;
    uint32_t write_action_id    = 0;

    // write-completion ring (drop-oldest keeps the latest status visible)
    WcEvt    wcring[WC_RING];
    uint8_t  wc_head = 0, wc_tail = 0;

    // discovery result stash
    ble_remote_char_t disc[MAX_DISC_CHARS];
    uint8_t  disc_count = 0;
    bool     fire_discovery = false;

    // read result stash
    uint8_t  read_buf[BLE_MAX_PAYLOAD];
    uint16_t read_len = 0;
    bool     fire_read = false;

    // inbound notification ring
    NotifyEvt nring[NOTIFY_RING];
    uint8_t   n_head = 0, n_tail = 0;
} s_cen EXT_RAM_BSS_ATTR;

// --- RSSI tracking ---
// Plugin that called host_ble_track_start; it owns the tracked address until
// it stops tracking or unloads.
void* s_track_plugin = nullptr;

// --- helpers ---

IBluetoothController* ble() { return getBluetoothControllerInstance(); }

bool ble_allowed() {
    auto* p = static_cast<pm::Plugin*>(plg_get_active_plugin());
    return p && p->manifest().capabilities.ble;
}

// True for a paired host or client device, whose bond a link would use.
bool bonded_device(const IBluetoothController& b, const uint8_t addr[6], uint8_t addr_type) {
    // 2 and 3 are the resolved identity forms of public and random.
    addr_type &= BLE_ADDR_RANDOM_BIT;
    cdc::hal::BleBondInfo bonds[IBluetoothController::MAX_BONDED_DEVICES];
    const uint8_t count = b.getBondedDevices(bonds, IBluetoothController::MAX_BONDED_DEVICES);
    for (uint8_t i = 0; i < count; i++) {
        if ((bonds[i].addrType & BLE_ADDR_RANDOM_BIT) == addr_type && std::memcmp(bonds[i].addr, addr, sizeof(bonds[i].addr)) == 0) {
            return true;
        }
    }
    return false;
}

// True for a peer the firmware holds a bond with: a paired host or device, or
// a known badge. A link to it would be encrypted with that bond.
bool firmware_peer(const IBluetoothController& b, const uint8_t addr[6], uint8_t addr_type) {
    return b.isKnownBadge(addr, addr_type & BLE_ADDR_RANDOM_BIT, nullptr, 0) || bonded_device(b, addr, addr_type);
}

// True if the calling plugin has `ble` and owns the central (GATT client) state.
bool central_owner() {
    return ble_allowed() && s_cen.plugin == plg_get_active_plugin();
}

// Whether `conn` is the live link the central owner opened. Caller holds Guard.
bool is_plugin_link(uint16_t conn) {
    auto* b = getBluetoothControllerInstance();
    return conn != NO_CONN && conn == s_cen.conn && b &&
           b->isCentralLinkTo(conn, s_cen.connect_addr, s_cen.connect_type);
}

// True if the calling plugin owns the central role and `conn` is its link.
bool owns_link(uint32_t conn) {
    if (!central_owner() || conn > NO_CONN) return false;
    Guard g;
    return is_plugin_link(static_cast<uint16_t>(conn));
}

// Build a 16-byte little-endian UUID array from a stack-independent BleUuid.
void uuid_to_bytes(const BleUuid& u, uint8_t out[16]) {
    if (u.type == BleUuid::UUID_128) {
        std::memcpy(out, u.u128, 16);
    } else {
        static const uint8_t base[16] = {
            0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00, 0x00, 0x80,
            0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        std::memcpy(out, base, 16);
        out[12] = static_cast<uint8_t>(u.u16 & 0xFF);
        out[13] = static_cast<uint8_t>(u.u16 >> 8);
    }
}

// Whether the plugin's manifest lists `uuid` (little-endian) in ble_service_uuids.
bool manifest_declares(const pm::Plugin& plugin, const uint8_t uuid[UUID_BYTES]) {
    for (const std::string& text : plugin.manifest().capabilities.ble_service_uuids) {
        uint8_t bytes[UUID_BYTES] = {};
        if (pm::bleUuidFromText(text, bytes) && std::memcmp(bytes, uuid, UUID_BYTES) == 0) return true;
    }
    return false;
}

// Whether the plugin's live service has this UUID and these characteristics.
bool periph_matches(const ble_service_def_t* def, const ble_char_def_t* chars, uint32_t num_chars) {
    if (num_chars != s_periph.num_chars || std::memcmp(def->uuid, s_periph.uuid, 16) != 0) return false;
    for (uint32_t i = 0; i < num_chars; i++) {
        if (std::memcmp(chars[i].uuid, s_periph.chars[i].uuid, 16) != 0 ||
            chars[i].properties != s_periph.chars[i].properties) {
            return false;
        }
    }
    return true;
}

// Forget the plugin's service together with the peer writes queued for it.
void reset_periph() {
    s_periph = {};
    Guard g;
    s_wr_tail = s_wr_head;
}

// Store the write actions of a registered service and hand out its handles.
void set_periph_handles(ble_service_def_t* def, ble_char_def_t* chars, uint32_t num_chars) {
    for (uint32_t i = 0; i < num_chars; i++) {
        s_periph.chars[i].write_action_id = chars[i].write_action_id;
        chars[i].char_handle = i + 1;
    }
    def->service_handle = PLUGIN_SERVICE_HANDLE;
}

// --- central callback registration (host-side, fires on NimBLE/EventBus task) ---
void on_discovery(uint16_t connHandle, const IBluetoothController::DiscoveredService* svc, bool complete) {
    Guard g;
    if (!is_plugin_link(connHandle)) return;
    if (svc) {
        uint8_t n = svc->numCharacteristics;
        if (n > MAX_DISC_CHARS) n = MAX_DISC_CHARS;
        for (uint8_t i = 0; i < n; i++) {
            uuid_to_bytes(svc->characteristics[i].uuid, s_cen.disc[i].uuid);
            s_cen.disc[i].value_handle = svc->characteristics[i].valueHandle;
            s_cen.disc[i].properties   = svc->characteristics[i].properties;
            s_cen.disc[i].reserved     = 0;
        }
        s_cen.disc_count = n;
    }
    if (complete) s_cen.fire_discovery = true;
}

void on_char_read(uint16_t connHandle, uint16_t, const uint8_t* data, uint16_t len) {
    Guard g;
    if (!is_plugin_link(connHandle)) return;
    if (len > BLE_MAX_PAYLOAD) len = BLE_MAX_PAYLOAD;
    std::memcpy(s_cen.read_buf, data, len);
    s_cen.read_len  = len;
    s_cen.fire_read = true;
}

void on_notification(uint16_t connHandle, uint16_t attr, const uint8_t* data, uint16_t len) {
    Guard g;
    if (!is_plugin_link(connHandle)) return;
    uint8_t next = static_cast<uint8_t>((s_cen.n_head + 1) % NOTIFY_RING);
    if (next == s_cen.n_tail) return;   // ring full: drop
    NotifyEvt& e = s_cen.nring[s_cen.n_head];
    if (len > BLE_MAX_PAYLOAD) len = BLE_MAX_PAYLOAD;
    e.value_handle = attr;
    e.len = len;
    std::memcpy(e.data, data, len);
    s_cen.n_head = next;
}

void on_write_complete(uint16_t connHandle, uint16_t attr, int status) {
    Guard g;
    if (!is_plugin_link(connHandle)) return;
    uint8_t next = static_cast<uint8_t>((s_cen.wc_head + 1) % WC_RING);
    if (next == s_cen.wc_tail) {
        // ring full: drop the oldest so the newest status survives
        s_cen.wc_tail = static_cast<uint8_t>((s_cen.wc_tail + 1) % WC_RING);
    }
    WcEvt& e = s_cen.wcring[s_cen.wc_head];
    e.attr = attr;
    e.status = static_cast<int16_t>(status);
    s_cen.wc_head = next;
}

// Adopts the link of a pending host_ble_connect once it is up. A link of such
// an attempt that no plugin may have (unloaded meanwhile, or the resolved peer
// is a firmware peer) is closed.
void on_connect(uint16_t connHandle) {
    auto* b = getBluetoothControllerInstance();
    if (!b) return;
    uint8_t peer[6];
    uint8_t peerType = 0;
    const bool firmware = b->getPeerIdAddr(connHandle, peer, &peerType) && firmware_peer(*b, peer, peerType);
    {
        Guard g;
        // The handle names a new link now.
        if (connHandle == s_cen.conn) s_cen.conn = NO_CONN;
        if ((s_cen.attempt != 0 && s_cen.attempt != b->connectAttempt()) ||
            !b->isCentralLinkTo(connHandle, s_cen.connect_addr, s_cen.connect_type)) {
            return;
        }
        const bool adopt = s_cen.connect_pending && !firmware;
        s_cen.connect_pending = false;
        if (adopt) {
            s_cen.conn = connHandle;
            return;
        }
    }
    b->disconnectHandle(connHandle);
}

// Registers the central callbacks once; false (nothing registered) when a
// listener table of the controller is full.
bool ensure_central_listeners(IBluetoothController& b) {
    if (s_cen.listeners_registered) return true;
    const auto disc  = b.addServiceDiscoveryCallback(on_discovery);
    const auto read  = b.addCharacteristicReadCallback(on_char_read);
    const auto notif = b.addNotificationCallback(on_notification);
    const auto wc    = b.addWriteCompleteCallback(on_write_complete);
    const auto conn  = b.addConnectionCallback(on_connect);
    constexpr auto none = IBluetoothController::INVALID_LISTENER;
    if (disc != none && read != none && notif != none && wc != none && conn != none) {
        s_cen.listeners_registered = true;
        return true;
    }
    b.removeServiceDiscoveryCallback(disc);
    b.removeCharacteristicReadCallback(read);
    b.removeNotificationCallback(notif);
    b.removeWriteCompleteCallback(wc);
    b.removeConnectionCallback(conn);
    return false;
}

}  // namespace

extern "C" {

/* ---------------------------------------------------------------- state -- */

bool host_ble_is_enabled(void) { auto* b = ble(); return b ? b->isEnabled() : false; }

int host_ble_mac(uint8_t out[6]) {
    if (!out) return HOST_ERR_INVALID_ARG;
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    return b->getMacAddress(out) ? HOST_OK : HOST_ERR_GENERIC;
}

int host_ble_device_name(char* out, size_t out_size) {
    if (!out || out_size == 0) return HOST_ERR_INVALID_ARG;
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    const char* name = b->getDeviceName();
    std::strncpy(out, name ? name : "", out_size - 1);
    out[out_size - 1] = '\0';
    return HOST_OK;
}

int8_t host_ble_rssi(void) { auto* b = ble_allowed() ? ble() : nullptr; return b ? b->getRssi() : 0; }

/* ----------------------------------------------------- peripheral (GATT) -- */

int host_ble_register_service(ble_service_def_t* def, ble_char_def_t* chars, uint32_t num_chars) {
    if (!def || !chars || num_chars == 0) return HOST_ERR_INVALID_ARG;
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    if (num_chars > MAX_PLUGIN_CHARS) return HOST_ERR_INVALID_ARG;
    void* plugin = plg_get_active_plugin();
    if (pm::bleServiceUuidReserved(def->uuid) ||
        !manifest_declares(*static_cast<pm::Plugin*>(plugin), def->uuid)) {
        return HOST_ERR_NO_CAPABILITY;
    }

    if (s_periph.active && s_periph.plugin != plugin) return HOST_ERR_BUSY;
    if (s_periph.active && periph_matches(def, chars, num_chars)) {
        // The same service is live already: keep it, no BLE restart.
        set_periph_handles(def, chars, num_chars);
        return HOST_OK;
    }
    // A different service replaces the plugin's live one in the same slot.
    reset_periph();

    GattCharacteristic gc[MAX_PLUGIN_CHARS] = {};
    for (uint32_t i = 0; i < num_chars; i++) {
        s_value_handles[i] = 0;
        gc[i].uuid        = BleUuid::from128(chars[i].uuid);
        gc[i].properties  = chars[i].properties;
        gc[i].permissions = cdc::hal::GattPerm::READ_ENC | cdc::hal::GattPerm::WRITE_ENC |
                            cdc::hal::GattPerm::HOST_ONLY;
        gc[i].valueHandle = &s_value_handles[i];
        const uint32_t char_handle = i + 1;
        if (chars[i].properties & (BLE_PROP_WRITE | BLE_PROP_WRITE_NO_RSP)) {
            gc[i].onWrite = [char_handle](uint16_t conn, uint16_t, const uint8_t* d, uint16_t l) -> int {
                Guard g;
                uint8_t next = static_cast<uint8_t>((s_wr_head + 1) % WRITE_RING);
                if (next == s_wr_tail) return 0;   // ring full: drop
                WriteEvt& e = s_wring[s_wr_head];
                if (l > BLE_MAX_PAYLOAD) l = BLE_MAX_PAYLOAD;
                e.char_handle = char_handle;
                e.conn = conn;
                e.len = l;
                std::memcpy(e.data, d, l);
                s_wr_head = next;
                return 0;
            };
        }
    }

    GattServiceDef svc{};
    svc.uuid = BleUuid::from128(def->uuid);
    svc.characteristics = gc;
    svc.numCharacteristics = static_cast<uint8_t>(num_chars);

    if (!b->registerGattService(svc, /*pluginReserved=*/true)) return HOST_ERR_BUSY;

    s_periph.plugin = plugin;
    s_periph.active = true;
    std::memcpy(s_periph.uuid, def->uuid, 16);
    s_periph.num_chars = static_cast<uint8_t>(num_chars);
    for (uint32_t i = 0; i < num_chars; i++) {
        std::memcpy(s_periph.chars[i].uuid, chars[i].uuid, 16);
        s_periph.chars[i].properties = chars[i].properties;
    }
    set_periph_handles(def, chars, num_chars);
    return HOST_OK;
}

int host_ble_unregister_service(uint32_t service_handle) {
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!s_periph.active || s_periph.plugin != plg_get_active_plugin()) return HOST_ERR_NOT_FOUND;
    if (service_handle != PLUGIN_SERVICE_HANDLE) return HOST_ERR_NOT_FOUND;
    auto* b = ble();
    if (b) b->unregisterGattService(BleUuid::from128(s_periph.uuid));
    reset_periph();
    return HOST_OK;
}

static int periph_send(uint32_t char_handle, const uint8_t* data, size_t len, bool indicate) {
    if ((!data && len) || len > UINT16_MAX) return HOST_ERR_INVALID_ARG;
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!s_periph.active || s_periph.plugin != plg_get_active_plugin()) return HOST_ERR_NOT_FOUND;
    if (char_handle < 1 || char_handle > s_periph.num_chars) return HOST_ERR_INVALID_ARG;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    uint16_t vh = s_value_handles[char_handle - 1];
    bool ok = indicate ? b->sendIndication(NO_CONN, vh, data, static_cast<uint16_t>(len))
                       : b->sendNotification(NO_CONN, vh, data, static_cast<uint16_t>(len));
    return ok ? HOST_OK : HOST_ERR_GENERIC;
}

int host_ble_send_notification(uint32_t char_handle, const uint8_t* data, size_t len) {
    return periph_send(char_handle, data, len, false);
}

int host_ble_send_indication(uint32_t char_handle, const uint8_t* data, size_t len) {
    return periph_send(char_handle, data, len, true);
}

int host_ble_consume_write(uint32_t char_handle, uint8_t* buf, size_t buf_size) {
    if (!buf || buf_size == 0) return HOST_ERR_INVALID_ARG;
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!s_periph.active || s_periph.plugin != plg_get_active_plugin()) return HOST_ERR_NOT_FOUND;
    if (s_cur_write_char == 0 || char_handle != s_cur_write_char) return 0;
    size_t n = s_cur_write_len;
    if (n > buf_size) n = buf_size;
    std::memcpy(buf, s_cur_write_buf, n);
    return static_cast<int>(n);
}

/* ---------------------------------------------------------- central role -- */

int host_ble_scan_start(uint32_t duration_ms) {
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    if (!b->startScan(duration_ms ? duration_ms : 5000, /*keepAdvertising=*/true)) {
        return HOST_ERR_GENERIC;
    }
    s_cen.scan_plugin = plg_get_active_plugin();
    return HOST_OK;
}

bool host_ble_scan_done(void) { auto* b = ble(); return b ? b->isScanComplete() : true; }

int host_ble_scan_results(ble_scan_result_t* out, size_t* count) {
    if (!out || !count) return HOST_ERR_INVALID_ARG;
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    uint8_t cap = static_cast<uint8_t>(*count > MAX_PLUGIN_SCAN_RESULTS ? MAX_PLUGIN_SCAN_RESULTS : *count);
    BleScanResult tmp[MAX_PLUGIN_SCAN_RESULTS];
    uint8_t n = b->getScanResults(tmp, cap);
    for (uint8_t i = 0; i < n; i++) {
        std::memcpy(out[i].addr, tmp[i].mac, 6);
        out[i].addr_type = tmp[i].addrType;
        out[i].rssi = tmp[i].rssi;
        std::strncpy(out[i].name, tmp[i].name, sizeof(out[i].name) - 1);
        out[i].name[sizeof(out[i].name) - 1] = '\0';
    }
    *count = n;
    return HOST_OK;
}

int host_ble_scan_is_badge(const uint8_t* addr) {
    if (!addr) return HOST_ERR_INVALID_ARG;
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    BleScanResult tmp[MAX_PLUGIN_SCAN_RESULTS];
    uint8_t n = b->getScanResults(tmp, MAX_PLUGIN_SCAN_RESULTS);
    for (uint8_t i = 0; i < n; i++) {
        if (std::memcmp(tmp[i].mac, addr, sizeof(tmp[i].mac)) != 0) continue;
        return cdc::hal::BleAdvParser::findServiceUuid128(
                   tmp[i].advData, tmp[i].advDataLen, cdc::msg::kMsgServiceUuid) ? 1 : 0;
    }
    return HOST_ERR_NOT_FOUND;
}

int host_ble_connect(const uint8_t addr[6], uint8_t addr_type) {
    if (!addr || addr_type > BLE_ADDR_TYPE_MAX) return HOST_ERR_INVALID_ARG;
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    if (firmware_peer(*b, addr, addr_type)) return HOST_ERR_NO_CAPABILITY;
    void* plugin = plg_get_active_plugin();
    if (s_cen.plugin && s_cen.plugin != plugin) return HOST_ERR_BUSY;
    if (!ensure_central_listeners(*b)) return HOST_ERR_NO_MEMORY;
    {
        Guard g;
        const bool connecting = s_cen.connect_pending && s_cen.attempt == b->connectAttempt();
        if (connecting || is_plugin_link(s_cen.conn)) return HOST_ERR_BUSY;
        s_cen.plugin = plugin;
        s_cen.conn = NO_CONN;
        std::memcpy(s_cen.connect_addr, addr, sizeof(s_cen.connect_addr));
        s_cen.connect_type = addr_type;
        s_cen.connect_pending = true;
        s_cen.attempt = 0;
    }
    const bool started = b->connect(addr, addr_type);
    Guard g;
    s_cen.attempt = b->connectAttempt();
    if (started) return HOST_OK;
    s_cen.connect_pending = false;
    std::memset(s_cen.connect_addr, 0, sizeof(s_cen.connect_addr));
    return HOST_ERR_GENERIC;
}

uint32_t host_ble_conn_handle(void) {
    if (!central_owner()) return 0;
    Guard g;
    return is_plugin_link(s_cen.conn) ? static_cast<uint32_t>(s_cen.conn) : 0u;
}

int host_ble_conn_peer(uint32_t conn, uint8_t addr_out[6], uint8_t* addr_type_out) {
    if (!addr_out || !addr_type_out) return HOST_ERR_INVALID_ARG;
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!owns_link(conn)) return HOST_ERR_NOT_FOUND;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    return b->getPeerIdAddr(static_cast<uint16_t>(conn), addr_out, addr_type_out)
        ? HOST_OK : HOST_ERR_NOT_FOUND;
}

int host_ble_disconnect(uint32_t conn) {
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!owns_link(conn)) return HOST_ERR_NOT_FOUND;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    b->disconnectHandle(static_cast<uint16_t>(conn));
    return HOST_OK;
}

int host_ble_discover(uint32_t conn, const uint8_t uuid[16], uint32_t action_id) {
    if (!uuid) return HOST_ERR_INVALID_ARG;
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!owns_link(conn)) return HOST_ERR_NOT_FOUND;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    s_cen.discover_action_id = action_id;
    return b->discoverServiceByUuid(static_cast<uint16_t>(conn), BleUuid::from128(uuid))
        ? HOST_OK : HOST_ERR_GENERIC;
}

int host_ble_consume_discovery(ble_remote_char_t* out, size_t* count) {
    if (!out || !count) return HOST_ERR_INVALID_ARG;
    if (!central_owner()) return HOST_ERR_NO_CAPABILITY;
    Guard g;
    uint8_t n = s_cen.disc_count;
    if (n > *count) n = static_cast<uint8_t>(*count);
    std::memcpy(out, s_cen.disc, n * sizeof(ble_remote_char_t));
    *count = n;
    return HOST_OK;
}

int host_ble_read_char(uint32_t conn, uint16_t value_handle, uint32_t action_id) {
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!owns_link(conn)) return HOST_ERR_NOT_FOUND;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    s_cen.read_action_id = action_id;
    return b->readCharacteristic(static_cast<uint16_t>(conn), value_handle)
        ? HOST_OK : HOST_ERR_GENERIC;
}

int host_ble_consume_read(uint8_t* buf, size_t buf_size) {
    if (!buf || buf_size == 0) return HOST_ERR_INVALID_ARG;
    if (!central_owner()) return HOST_ERR_NO_CAPABILITY;
    Guard g;
    size_t n = s_cen.read_len;
    if (n > buf_size) n = buf_size;
    std::memcpy(buf, s_cen.read_buf, n);
    s_cen.read_len = 0;
    return static_cast<int>(n);
}

int host_ble_write_char(uint32_t conn, uint16_t value_handle,
                        const uint8_t* data, size_t len, uint8_t with_response) {
    if ((!data && len) || len > UINT16_MAX) return HOST_ERR_INVALID_ARG;
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!owns_link(conn)) return HOST_ERR_NOT_FOUND;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    return b->writeCharacteristic(static_cast<uint16_t>(conn), value_handle,
                                  data, static_cast<uint16_t>(len), with_response != 0)
        ? HOST_OK : HOST_ERR_GENERIC;
}

int host_ble_subscribe(uint32_t conn, uint16_t cccd_handle, uint32_t action_id) {
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!owns_link(conn)) return HOST_ERR_NOT_FOUND;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    s_cen.notify_action_id = action_id;
    return b->enableNotifications(static_cast<uint16_t>(conn), cccd_handle)
        ? HOST_OK : HOST_ERR_GENERIC;
}

int host_ble_subscribe_char(uint32_t conn, uint16_t value_handle, uint32_t action_id) {
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!owns_link(conn)) return HOST_ERR_NOT_FOUND;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    s_cen.notify_action_id = action_id;
    return b->subscribeToCharacteristic(static_cast<uint16_t>(conn), value_handle)
        ? HOST_OK : HOST_ERR_GENERIC;
}

uint16_t host_ble_get_mtu(uint32_t conn) {
    if (!owns_link(conn)) return 0;
    auto* b = ble();
    return b ? b->getMtu(static_cast<uint16_t>(conn)) : 0;
}

int host_ble_on_write_complete(uint32_t action_id) {
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (!central_owner()) return HOST_ERR_NOT_FOUND;
    s_cen.write_action_id = action_id;
    return HOST_OK;
}

int host_ble_consume_notification(uint16_t* value_handle_out, uint8_t* buf, size_t buf_size) {
    if (!value_handle_out || !buf || buf_size == 0) return HOST_ERR_INVALID_ARG;
    if (!central_owner()) return HOST_ERR_NO_CAPABILITY;
    Guard g;
    if (s_cen.n_tail == s_cen.n_head) return HOST_ERR_NOT_FOUND;
    NotifyEvt& e = s_cen.nring[s_cen.n_tail];
    *value_handle_out = e.value_handle;
    size_t n = e.len;
    if (n > buf_size) n = buf_size;
    std::memcpy(buf, e.data, n);
    s_cen.n_tail = static_cast<uint8_t>((s_cen.n_tail + 1) % NOTIFY_RING);
    return static_cast<int>(n);
}

/* --------------------------------------------------------- RSSI tracking -- */

int host_ble_track_start(const uint8_t* addr) {
    if (!addr) return HOST_ERR_INVALID_ARG;
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    void* plugin = plg_get_active_plugin();
    if (s_track_plugin && s_track_plugin != plugin) return HOST_ERR_BUSY;
    b->trackStart(addr);
    s_track_plugin = plugin;
    return HOST_OK;
}

int host_ble_track_stop(void) {
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (s_track_plugin != plg_get_active_plugin()) return HOST_ERR_NOT_FOUND;
    if (auto* b = ble()) b->trackStop();
    s_track_plugin = nullptr;
    return HOST_OK;
}

int host_ble_track_samples(ble_rssi_sample_t* out, size_t* count) {
    if (!out || !count) return HOST_ERR_INVALID_ARG;
    if (!ble_allowed()) return HOST_ERR_NO_CAPABILITY;
    if (s_track_plugin != plg_get_active_plugin()) return HOST_ERR_NOT_FOUND;
    auto* b = ble();
    if (!b) return HOST_ERR_NOT_FOUND;
    RssiSample tmp[RssiTrack::kCapacity];
    size_t n = b->trackTake(tmp, *count < RssiTrack::kCapacity ? *count : RssiTrack::kCapacity);
    for (size_t i = 0; i < n; i++) {
        out[i] = {};
        out[i].rssi = tmp[i].rssi;
        out[i].age_ms = tmp[i].ageMs;
    }
    *count = n;
    return HOST_OK;
}

/* ------------------------------------------------ tick pump + unload hook -- */

// True for a paired host or client device that is no known badge.
bool plg_ble_is_paired_device(const uint8_t addr[6], uint8_t addr_type) {
    auto* b = ble();
    return b && !b->isKnownBadge(addr, addr_type & BLE_ADDR_RANDOM_BIT, nullptr, 0) &&
           bonded_device(*b, addr, addr_type);
}

// Drains queued BLE events on the plugin tick task and fires plugin actions.
// Each pass handles at most the entries queued when it starts.
void plg_ble_pump(void) {
    // Peripheral writes.
    uint8_t writes = 0;
    {
        Guard g;
        writes = static_cast<uint8_t>((s_wr_head + WRITE_RING - s_wr_tail) % WRITE_RING);
    }
    for (; writes > 0; --writes) {
        uint32_t ch = 0, aid = 0;
        uint16_t conn = 0;
        {
            Guard g;
            WriteEvt& e = s_wring[s_wr_tail];
            ch = e.char_handle;
            conn = e.conn;
            if (s_periph.active && s_periph.plugin && ch >= 1 && ch <= s_periph.num_chars) {
                s_cur_write_len = e.len;
                std::memcpy(s_cur_write_buf, e.data, e.len);
            } else {
                ch = 0;
            }
            s_wr_tail = static_cast<uint8_t>((s_wr_tail + 1) % WRITE_RING);
        }
        if (ch != 0) {
            aid = s_periph.chars[ch - 1].write_action_id;
            s_cur_write_char = ch;
            if (aid) {
                pm::PluginManager::instance().dispatchActionTo(
                    static_cast<pm::Plugin*>(s_periph.plugin), aid, ch, conn);
            }
            s_cur_write_char = 0;
            s_cur_write_len = 0;
        }
    }

    // Central completions.
    if (!s_cen.plugin) return;
    bool fd, fr, have_notif;
    {
        Guard g;
        fd = s_cen.fire_discovery; s_cen.fire_discovery = false;
        fr = s_cen.fire_read;      s_cen.fire_read = false;
        have_notif = (s_cen.n_tail != s_cen.n_head);
    }
    auto* pl = static_cast<pm::Plugin*>(s_cen.plugin);
    auto& mgr = pm::PluginManager::instance();
    if (fd && s_cen.discover_action_id) mgr.dispatchActionTo(pl, s_cen.discover_action_id, 0, 0);
    if (fr && s_cen.read_action_id)     mgr.dispatchActionTo(pl, s_cen.read_action_id, 0, 0);
    if (have_notif && s_cen.notify_action_id) mgr.dispatchActionTo(pl, s_cen.notify_action_id, 0, 0);

    // Write completions: one action per event, status in user_data, attr in idx.
    uint8_t completions = 0;
    {
        Guard g;
        completions = static_cast<uint8_t>((s_cen.wc_head + WC_RING - s_cen.wc_tail) % WC_RING);
    }
    for (; completions > 0 && s_cen.write_action_id; --completions) {
        uint16_t attr; int16_t status;
        {
            Guard g;
            WcEvt& e = s_cen.wcring[s_cen.wc_tail];
            attr = e.attr;
            status = e.status;
            s_cen.wc_tail = static_cast<uint8_t>((s_cen.wc_tail + 1) % WC_RING);
        }
        mgr.dispatchActionTo(pl, s_cen.write_action_id, attr,
                             static_cast<uint32_t>(static_cast<int32_t>(status)));
    }
}

// Release the BLE resources of a plugin that is being unloaded: its GATT
// service and queued writes, a scan it started, the address it tracks, the
// connection it opened with host_ble_connect, and every central stash and ring.
void plg_ble_on_unload(void* plugin) {
    auto* b = ble();
    if (s_periph.active && s_periph.plugin == plugin) {
        if (b) b->unregisterGattService(BleUuid::from128(s_periph.uuid));
        reset_periph();
    }
    if (s_cen.scan_plugin == plugin) {
        if (b) b->stopScan();
        s_cen.scan_plugin = nullptr;
    }
    if (s_track_plugin == plugin) {
        if (b) b->trackStop();
        s_track_plugin = nullptr;
    }
    bool cancel = false;
    if (s_cen.plugin == plugin) {
        Guard g;
        if (b && is_plugin_link(s_cen.conn)) b->disconnectHandle(s_cen.conn);
        cancel = b && s_cen.connect_pending && s_cen.attempt == b->connectAttempt();
        s_cen.plugin = nullptr;
        s_cen.conn = NO_CONN;
        s_cen.connect_pending = false;
        s_cen.discover_action_id = s_cen.read_action_id = s_cen.notify_action_id = 0;
        s_cen.write_action_id = 0;
        s_cen.wc_tail = s_cen.wc_head;
        s_cen.n_tail = s_cen.n_head;
        s_cen.disc_count = 0;
        s_cen.fire_discovery = false;
        s_cen.read_len = 0;
        s_cen.fire_read = false;
        mbedtls_platform_zeroize(s_cen.read_buf, sizeof(s_cen.read_buf));
        mbedtls_platform_zeroize(s_cen.nring, sizeof(s_cen.nring));
    }
    if (cancel) b->cancelConnect();
}

}  // extern "C"
