/**
 * \file
 * \brief BLE client devices: registry, pairing, the client link and reconnects.
 */

#include "cdc_bleclient/BleClientManager.h"

#include "cdc_core/Raii.h"
#include "cdc_core/StringUtils.h"
#include "cdc_log.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "nvs.h"

#include <cstdio>
#include <cstring>
#include <new>

namespace cdc::bleclient {

namespace {
constexpr const char* TAG = "BleClient";
constexpr const char* kNvsNamespace = "cdc_bleclt";
constexpr const char* kNvsKeyFmt = "dev%u";
constexpr size_t kNvsKeyLen = 8;
/// Extra time after a connect window before the attempt counts as ended.
constexpr uint32_t kConnectGraceMs = 1000;
constexpr uint16_t kNoConn = hal::IBluetoothController::NO_CONNECTION;

using Lock = std::lock_guard<std::mutex>;

uint32_t monoMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

/// Wrap-safe "now is at or after deadline".
bool reached(uint32_t nowMs, uint32_t deadlineMs) {
    return static_cast<int32_t>(nowMs - deadlineMs) >= 0;
}

hal::IBluetoothController* ble() {
    return hal::getBluetoothControllerInstance();
}
}  // namespace

BleClientManager& BleClientManager::instance() {
    EXT_RAM_BSS_ATTR alignas(BleClientManager) static uint8_t storage[sizeof(BleClientManager)];
    static BleClientManager* inst = new (storage) BleClientManager();
    return *inst;
}

void BleClientManager::init() {
    if (initialized_) return;
    initialized_ = true;
    loadRegistry();

    auto* b = ble();
    if (!b) return;
    b->setClientDeviceCheck(
        [](const uint8_t addr[6], uint8_t type) { return instance().isClientDevice(addr, type); });
    // Listener tokens are kept for the lifetime of the firmware.
    const hal::ListenerToken tokens[] = {
        b->addConnectionCallback([](uint16_t c) { instance().onConnect(c); }),
        b->addDisconnectionCallback([](uint16_t c, int) { instance().onDisconnect(c); }),
        b->addEncryptionChangeCallback([](uint16_t c, int s) { instance().onEncChange(c, s); }),
        b->addServiceDiscoveryCallback(
            [](uint16_t c, const hal::IBluetoothController::DiscoveredService* s, bool done) {
                instance().onDiscovery(c, s, done);
            }),
        b->addCharacteristicReadCallback([](uint16_t c, uint16_t a, const uint8_t* d, uint16_t n) {
            instance().onRead(c, a, d, n);
        }),
        b->addWriteCompleteCallback([](uint16_t c, uint16_t a, int s) { instance().onWrite(c, a, s); }),
        b->addNotificationCallback([](uint16_t c, uint16_t a, const uint8_t* d, uint16_t n) {
            instance().onNotify(c, a, d, n);
        }),
    };
    for (hal::ListenerToken t : tokens) {
        if (t == hal::INVALID_LISTENER) LOG_E(TAG, "BLE listener table full, client devices impaired");
    }
}

// ---------------------------------------------------------------------------
// Drivers
// ---------------------------------------------------------------------------

bool BleClientManager::registerDriver(IBleClientDriver* driver) {
    if (!driver) return false;
    Lock lock(mutex_);
    for (auto*& slot : drivers_) {
        if (slot == driver) return true;
    }
    for (auto*& slot : drivers_) {
        if (!slot) {
            slot = driver;
            return true;
        }
    }
    LOG_E(TAG, "Driver table full");
    return false;
}

void BleClientManager::unregisterDriver(IBleClientDriver* driver) {
    uint16_t conn = kNoConn;
    bool tell = false;
    {
        Lock lock(mutex_);
        for (auto*& slot : drivers_) {
            if (slot == driver) slot = nullptr;
        }
        if (link_.driver == driver && link_.state != LinkState::IDLE) {
            conn = link_.conn;
            tell = link_.state == LinkState::ACTIVE;
            link_.driver = nullptr;
        }
    }
    if (tell) driver->onDisconnected();
    if (conn != kNoConn && ble()) ble()->disconnectHandle(conn);
}

IBleClientDriver* BleClientManager::findDriver(uint8_t classId) const {
    for (auto* d : drivers_) {
        if (d && d->classId() == classId) return d;
    }
    return nullptr;
}

const IBleClientDriver* BleClientManager::driverOfClass(uint8_t classId) const {
    Lock lock(mutex_);
    return findDriver(classId);
}

const IBleClientDriver* BleClientManager::driverFor(const hal::BleScanResult& device) const {
    Lock lock(mutex_);
    for (auto* d : drivers_) {
        if (d && matchesAdvertisement(d->advMatch(), device.advData, device.advDataLen)) return d;
    }
    return nullptr;
}

IBleClientDriver* BleClientManager::activeDriver(uint16_t conn) const {
    Lock lock(mutex_);
    if (link_.state != LinkState::ACTIVE || link_.conn != conn) return nullptr;
    return link_.driver;
}

// ---------------------------------------------------------------------------
// Pairing
// ---------------------------------------------------------------------------

bool BleClientManager::pair(const hal::BleScanResult& device) {
    auto* b = ble();
    if (!b || !b->isEnabled()) return false;
    {
        Lock lock(mutex_);
        IBleClientDriver* driver = nullptr;
        for (auto* d : drivers_) {
            if (d && matchesAdvertisement(d->advMatch(), device.advData, device.advDataLen)) {
                driver = d;
                break;
            }
        }
        if (!driver) return false;
        // A reconnect attempt gives way; connect() below cancels it.
        const bool reconnecting = link_.state == LinkState::CONNECTING && !link_.pairing;
        if (link_.state != LinkState::IDLE && !reconnecting) return false;
        if (registry_.find(device.mac, device.addrType) < 0 &&
            registry_.count() >= BleClientRegistry::CAPACITY) {
            return false;
        }
        link_ = Link();
        awaitingReady_ = false;
        link_.state = LinkState::CONNECTING;
        link_.pairing = true;
        link_.driver = driver;
        std::memcpy(link_.addr, device.mac, sizeof(link_.addr));
        link_.addrType = device.addrType;
        const size_t n = core::utf8PrefixLen(device.name, sizeof(link_.name) - 1);
        std::memcpy(link_.name, device.name, n);
        link_.name[n] = '\0';
        link_.deadlineMs = monoMs() + PAIR_CONNECT_TIMEOUT_MS + kConnectGraceMs;
        pairState_ = PairState::CONNECTING;
        commitPending_ = false;
    }
    if (b->connect(device.mac, device.addrType, PAIR_CONNECT_TIMEOUT_MS)) return true;

    Lock lock(mutex_);
    resetLink(monoMs());
    pairState_ = PairState::FAILED;
    return false;
}

BleClientManager::PairState BleClientManager::pairState() const {
    Lock lock(mutex_);
    return pairState_;
}

void BleClientManager::endPairing() {
    uint16_t conn = kNoConn;
    bool cancelConnect = false;
    {
        Lock lock(mutex_);
        if (link_.pairing && link_.state == LinkState::CONNECTING) {
            cancelConnect = true;
            resetLink(monoMs());
        } else if (link_.pairing && link_.state != LinkState::IDLE && !commitPending_) {
            conn = link_.conn;
            awaitingReady_ = false;
        }
        pairState_ = PairState::IDLE;
    }
    auto* b = ble();
    if (!b) return;
    if (cancelConnect) b->cancelConnect();
    if (conn != kNoConn) b->disconnectHandle(conn);
}

bool BleClientManager::linkBusy() const {
    Lock lock(mutex_);
    return link_.state == LinkState::ACTIVE || link_.state == LinkState::SECURING ||
           (link_.state == LinkState::CONNECTING && link_.pairing);
}

bool BleClientManager::registryFull() const {
    Lock lock(mutex_);
    return registry_.count() >= BleClientRegistry::CAPACITY;
}

IBleClientDriver* BleClientManager::resetLink(uint32_t nowMs) {
    IBleClientDriver* tell = link_.state == LinkState::ACTIVE ? link_.driver : nullptr;
    if (link_.pairing && pairState_ != PairState::DONE && !commitPending_) {
        pairState_ = PairState::FAILED;
        if (link_.state == LinkState::ACTIVE) {
            // Secured but never set up: the bond goes with it.
            forgetPending_ = true;
            std::memcpy(forgetDevice_.addr, link_.addr, sizeof(forgetDevice_.addr));
            forgetDevice_.addrType = link_.addrType;
        }
    }
    awaitingReady_ = false;
    link_ = Link();
    lastEndMs_ = nowMs;
    return tell;
}

// ---------------------------------------------------------------------------
// BLE listeners (NimBLE host task)
// ---------------------------------------------------------------------------

void BleClientManager::onConnect(uint16_t conn) {
    uint8_t addr[6];
    uint8_t addrType;
    {
        Lock lock(mutex_);
        if (link_.state != LinkState::CONNECTING) return;
        std::memcpy(addr, link_.addr, sizeof(addr));
        addrType = link_.addrType;
    }
    auto* b = ble();
    if (!b || !b->isCentralLinkTo(conn, addr, addrType)) return;
    bool pairing;
    bool wanted;
    bool passkeyOnly;
    {
        Lock lock(mutex_);
        if (link_.state != LinkState::CONNECTING ||
            std::memcmp(link_.addr, addr, sizeof(addr)) != 0) {
            return;
        }
        // A reconnect of a device switched off or forgotten meanwhile ends.
        wanted = link_.pairing ||
                 (registry_.used(link_.slot) && registry_.at(link_.slot).autoReconnect);
        link_.state = LinkState::SECURING;
        link_.conn = conn;
        link_.deadlineMs = monoMs() + SECURE_TIMEOUT_MS;
        pairing = link_.pairing;
        // The user types the code on a keyboard; it has no display to compare with.
        passkeyOnly = !link_.driver || link_.driver->classId() == DeviceClass::KEYBOARD;
        if (pairing) pairState_ = PairState::SECURING;
    }
    LOG_I(TAG, "Client link up (handle=%u, %s)", conn, pairing ? "pairing" : "reconnect");
    if (!wanted || !b->initiateSecurity(conn, passkeyOnly)) b->disconnectHandle(conn);
}

void BleClientManager::onDisconnect(uint16_t conn) {
    IBleClientDriver* tell;
    {
        Lock lock(mutex_);
        if (link_.state == LinkState::IDLE || link_.conn != conn) return;
        tell = resetLink(monoMs());
    }
    LOG_I(TAG, "Client link down (handle=%u)", conn);
    if (tell) tell->onDisconnected();
}

void BleClientManager::onEncChange(uint16_t conn, int status) {
    IBleClientDriver* driver = nullptr;
    bool pairing = false;
    {
        Lock lock(mutex_);
        if (link_.state != LinkState::SECURING || link_.conn != conn) return;
        if (status == 0) {
            link_.state = LinkState::ACTIVE;
            driver = link_.driver;
            pairing = link_.pairing;
        }
    }
    auto* b = ble();
    if (!b) return;
    if (status != 0) {
        LOG_W(TAG, "Client link not secured (status=%d)", status);
        b->disconnectHandle(conn);
        return;
    }
    if (pairing) {
        ClientDevice dev;
        uint8_t idType = 0;
        if (!b->getPeerIdAddr(conn, dev.addr, &idType)) {
            b->disconnectHandle(conn);
            return;
        }
        dev.addrType = idType;
        dev.autoReconnect = true;
        Lock lock(mutex_);
        if (link_.state != LinkState::ACTIVE || link_.conn != conn) return;
        dev.classId = link_.driver ? link_.driver->classId() : DeviceClass::NONE;
        std::memcpy(dev.name, link_.name, sizeof(dev.name));
        // The link continues under the identity address.
        std::memcpy(link_.addr, dev.addr, sizeof(link_.addr));
        link_.addrType = dev.addrType;
        pendingDevice_ = dev;
        awaitingReady_ = true;
    }
    LOG_I(TAG, "Client link secured (handle=%u)", conn);
    if (driver) driver->onConnected(conn);
}

void BleClientManager::linkReady(uint16_t conn) {
    Lock lock(mutex_);
    if (link_.state != LinkState::ACTIVE || link_.conn != conn || !awaitingReady_) return;
    awaitingReady_ = false;
    commitPending_ = true;
}

void BleClientManager::linkUnusable(uint16_t conn) {
    Lock lock(mutex_);
    if (link_.state == LinkState::IDLE || link_.conn != conn) return;
    if (link_.slot < 0) {
        awaitingReady_ = false;
        commitPending_ = false;
        forgetPending_ = true;
        std::memcpy(forgetDevice_.addr, link_.addr, sizeof(forgetDevice_.addr));
        forgetDevice_.addrType = link_.addrType;
    } else {
        unusableSlot_ = link_.slot;
    }
}

void BleClientManager::onDiscovery(uint16_t conn, const hal::IBluetoothController::DiscoveredService* svc,
                                   bool complete) {
    if (!complete) return;
    if (IBleClientDriver* d = activeDriver(conn)) d->onServiceDiscovered(svc);
}

void BleClientManager::onRead(uint16_t conn, uint16_t attr, const uint8_t* data, uint16_t len) {
    if (IBleClientDriver* d = activeDriver(conn)) d->onRead(attr, data, len);
}

void BleClientManager::onWrite(uint16_t conn, uint16_t attr, int status) {
    if (IBleClientDriver* d = activeDriver(conn)) d->onWriteComplete(attr, status);
}

void BleClientManager::onNotify(uint16_t conn, uint16_t attr, const uint8_t* data, uint16_t len) {
    if (IBleClientDriver* d = activeDriver(conn)) d->onNotification(attr, data, len);
}

// ---------------------------------------------------------------------------
// Devices
// ---------------------------------------------------------------------------

bool BleClientManager::isBonded(const uint8_t addr[6], uint8_t addrType) {
    auto* b = ble();
    if (!b || !b->isEnabled()) return false;
    hal::BleBondInfo bonds[hal::IBluetoothController::MAX_BONDED_DEVICES];
    const uint8_t n = b->getBondedDevices(bonds, hal::IBluetoothController::MAX_BONDED_DEVICES);
    for (uint8_t i = 0; i < n; ++i) {
        if (bonds[i].addrType == addrType && std::memcmp(bonds[i].addr, addr, 6) == 0) return true;
    }
    return false;
}

bool BleClientManager::isClientDevice(const uint8_t addr[6], uint8_t addrType) const {
    Lock lock(mutex_);
    if (registry_.find(addr, addrType) >= 0) return true;
    return link_.state != LinkState::IDLE && link_.addrType == addrType &&
           std::memcmp(link_.addr, addr, sizeof(link_.addr)) == 0;
}

uint8_t BleClientManager::devices(DeviceInfo* out, uint8_t maxCount) const {
    if (!out) return 0;
    uint8_t n = 0;
    {
        Lock lock(mutex_);
        for (int i = 0; i < BleClientRegistry::CAPACITY && n < maxCount; ++i) {
            if (!registry_.used(i)) continue;
            out[n].slot = i;
            out[n].device = registry_.at(i);
            out[n].connected = link_.state == LinkState::ACTIVE && link_.slot == i;
            ++n;
        }
    }
    for (uint8_t i = 0; i < n; ++i) {
        out[i].bonded = isBonded(out[i].device.addr, out[i].device.addrType);
    }
    return n;
}

void BleClientManager::setConnected(int slot, bool on) {
    ClientDevice dev;
    uint16_t conn = kNoConn;
    {
        Lock lock(mutex_);
        if (!registry_.used(slot)) return;
        registry_.at(slot).autoReconnect = on;
        dev = registry_.at(slot);
        if (on) {
            // The next tick tries this device first.
            nextSlot_ = slot;
            lastEndMs_ = monoMs() - RECONNECT_GAP_MS;
        } else if (link_.slot == slot && link_.state != LinkState::IDLE) {
            conn = link_.conn;
        }
    }
    persist(slot, &dev, true);
    if (conn != kNoConn && ble()) ble()->disconnectHandle(conn);
}

void BleClientManager::forget(int slot) {
    ClientDevice dev;
    uint16_t conn = kNoConn;
    {
        Lock lock(mutex_);
        if (!registry_.used(slot)) return;
        dev = registry_.at(slot);
        if (link_.slot == slot && link_.state != LinkState::IDLE) conn = link_.conn;
        registry_.erase(slot);
    }
    persist(slot, nullptr, false);
    auto* b = ble();
    if (!b) return;
    if (conn != kNoConn) b->disconnectHandle(conn);
    b->forgetBond(dev.addr, dev.addrType);
    LOG_I(TAG, "Client device forgotten");
}

bool BleClientManager::describe(int slot, char* buf, size_t size) const {
    if (!buf || size == 0) return false;
    IBleClientDriver* driver;
    {
        Lock lock(mutex_);
        if (link_.state != LinkState::ACTIVE || link_.slot != slot || !link_.driver) return false;
        driver = link_.driver;
    }
    driver->describe(buf, size);
    return true;
}

// ---------------------------------------------------------------------------
// Main task
// ---------------------------------------------------------------------------

void BleClientManager::tick(uint32_t nowMs) {
    auto* b = ble();
    if (!b || !b->isEnabled()) return;

    ClientDevice commit;
    bool doCommit = false;
    uint16_t dropConn = kNoConn;
    bool idle = false;
    ClientDevice forget;
    bool doForget = false;
    int unusable = -1;
    {
        Lock lock(mutex_);
        if (commitPending_) {
            commit = pendingDevice_;
            doCommit = true;
        }
        if (forgetPending_) {
            forget = forgetDevice_;
            doForget = true;
            forgetPending_ = false;
        }
        unusable = unusableSlot_;
        unusableSlot_ = -1;
        if (link_.state == LinkState::CONNECTING && reached(nowMs, link_.deadlineMs)) {
            resetLink(nowMs);
        } else if (link_.state == LinkState::SECURING && reached(nowMs, link_.deadlineMs)) {
            dropConn = link_.conn;
        }
        idle = link_.state == LinkState::IDLE;
    }

    if (doCommit) {
        int slot;
        {
            Lock lock(mutex_);
            commitPending_ = false;
            slot = registry_.put(commit);
            if (link_.state == LinkState::ACTIVE && link_.pairing &&
                std::memcmp(link_.addr, commit.addr, sizeof(commit.addr)) == 0) {
                link_.slot = slot;
                link_.pairing = false;
            }
            pairState_ = slot >= 0 ? PairState::DONE : PairState::FAILED;
        }
        if (slot >= 0) {
            persist(slot, &commit, true);
            LOG_I(TAG, "Client device paired into slot %d", slot);
        } else {
            b->forgetBond(commit.addr, commit.addrType);
        }
    }
    if (dropConn != kNoConn) {
        LOG_W(TAG, "Client link not secured in time");
        b->disconnectHandle(dropConn);
    }
    if (doForget) {
        LOG_W(TAG, "New client device unusable, its bond is deleted");
        b->forgetBond(forget.addr, forget.addrType);
    }
    if (unusable >= 0) {
        LOG_W(TAG, "Client device in slot %d unusable, reconnect off", unusable);
        setConnected(unusable, false);
    }
    if (idle) startReconnect(nowMs);
}

void BleClientManager::startReconnect(uint32_t nowMs) {
    int slot = -1;
    ClientDevice dev;
    {
        Lock lock(mutex_);
        if (link_.state != LinkState::IDLE || !reached(nowMs, lastEndMs_ + RECONNECT_GAP_MS)) return;
        for (int i = 0; i < BleClientRegistry::CAPACITY && slot < 0; ++i) {
            const int s = (nextSlot_ + i) % BleClientRegistry::CAPACITY;
            if (registry_.used(s) && registry_.at(s).autoReconnect &&
                findDriver(registry_.at(s).classId)) {
                slot = s;
            }
        }
        if (slot < 0) return;
        dev = registry_.at(slot);
        nextSlot_ = (slot + 1) % BleClientRegistry::CAPACITY;
        // Counts as an attempt also when it does not start below.
        lastEndMs_ = nowMs;
    }
    if (!isBonded(dev.addr, dev.addrType)) return;
    {
        Lock lock(mutex_);
        if (link_.state != LinkState::IDLE) return;
        link_ = Link();
        link_.state = LinkState::CONNECTING;
        link_.slot = slot;
        link_.driver = findDriver(dev.classId);
        std::memcpy(link_.addr, dev.addr, sizeof(link_.addr));
        link_.addrType = dev.addrType;
        link_.deadlineMs = nowMs + RECONNECT_WINDOW_MS + kConnectGraceMs;
    }
    auto* b = ble();
    if (b && b->connectInBackground(dev.addr, dev.addrType, RECONNECT_WINDOW_MS)) return;
    Lock lock(mutex_);
    if (link_.state == LinkState::CONNECTING && !link_.pairing) resetLink(nowMs);
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------

void BleClientManager::loadRegistry() {
    uint8_t loaded = 0;
    uint8_t refused = 0;
    {
        Lock lock(mutex_);
        registry_.clear();
        core::NvsScope nvs(kNvsNamespace, NVS_READWRITE);
        if (!nvs) {
            LOG_W(TAG, "Device registry not opened: %s", esp_err_to_name(nvs.status()));
            return;
        }
        for (int i = 0; i < BleClientRegistry::CAPACITY; ++i) {
            char key[kNvsKeyLen];
            snprintf(key, sizeof(key), kNvsKeyFmt, static_cast<unsigned>(i));
            uint8_t rec[BleClientRegistry::RECORD_SIZE];
            size_t len = sizeof(rec);
            const esp_err_t err = nvs_get_blob(nvs, key, rec, &len);
            if (err == ESP_ERR_NVS_NOT_FOUND) continue;
            ClientDevice dev;
            if (err == ESP_OK && BleClientRegistry::decode(rec, len, &dev) && registry_.load(i, dev)) {
                ++loaded;
            } else if (nvs_erase_key(nvs, key) == ESP_OK) {
                ++refused;
            }
        }
        if (refused > 0 && nvs.commit() != ESP_OK) LOG_W(TAG, "Registry cleanup not committed");
    }
    LOG_I(TAG, "Client devices: %u loaded, %u unreadable records erased", loaded, refused);
}

void BleClientManager::persist(int slot, const ClientDevice* dev, bool used) const {
    core::NvsScope nvs(kNvsNamespace, NVS_READWRITE);
    if (!nvs) {
        LOG_E(TAG, "Device registry not opened: %s", esp_err_to_name(nvs.status()));
        return;
    }
    char key[kNvsKeyLen];
    snprintf(key, sizeof(key), kNvsKeyFmt, static_cast<unsigned>(slot));
    esp_err_t err;
    uint8_t rec[BleClientRegistry::RECORD_SIZE];
    if (used && dev && BleClientRegistry::encode(*dev, rec)) {
        err = nvs_set_blob(nvs, key, rec, sizeof(rec));
    } else {
        err = nvs_erase_key(nvs, key);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    if (err == ESP_OK) err = nvs.commit();
    if (err != ESP_OK) LOG_E(TAG, "Device registry write failed: %s", esp_err_to_name(err));
}

}  // namespace cdc::bleclient
