/**
 * \file
 * \brief Paired BLE client devices and their persisted record format.
 */

#include "cdc_bleclient/BleClientRegistry.h"
#include "cdc_bleclient/IBleClientDriver.h"

#include <cstring>

namespace cdc::bleclient {

namespace {
constexpr size_t kOffFormat = 0;
constexpr size_t kOffAddr = 1;
constexpr size_t kOffAddrType = 7;
constexpr size_t kOffClass = 8;
constexpr size_t kOffFlags = 9;
constexpr size_t kOffName = 10;
constexpr uint8_t kMaxAddrType = 1;
static_assert(kOffName + ClientDevice::NAME_SIZE == BleClientRegistry::RECORD_SIZE,
              "record layout");
}  // namespace

bool BleClientRegistry::encode(const ClientDevice& dev, uint8_t (&out)[RECORD_SIZE]) {
    if (dev.addrType > kMaxAddrType || dev.classId == DeviceClass::NONE) return false;
    std::memset(out, 0, sizeof(out));
    out[kOffFormat] = RECORD_FORMAT;
    std::memcpy(out + kOffAddr, dev.addr, sizeof(dev.addr));
    out[kOffAddrType] = dev.addrType;
    out[kOffClass] = dev.classId;
    out[kOffFlags] = dev.autoReconnect ? FLAG_AUTO_RECONNECT : 0;
    std::memcpy(out + kOffName, dev.name, ClientDevice::NAME_SIZE - 1);
    return true;
}

bool BleClientRegistry::decode(const uint8_t* in, size_t len, ClientDevice* out) {
    if (!in || !out || len != RECORD_SIZE || in[kOffFormat] != RECORD_FORMAT) return false;
    if (in[kOffAddrType] > kMaxAddrType || in[kOffClass] == DeviceClass::NONE) return false;
    if ((in[kOffFlags] & ~FLAG_AUTO_RECONNECT) != 0) return false;
    if (std::memchr(in + kOffName, '\0', ClientDevice::NAME_SIZE) == nullptr) return false;
    ClientDevice dev;
    std::memcpy(dev.addr, in + kOffAddr, sizeof(dev.addr));
    dev.addrType = in[kOffAddrType];
    dev.classId = in[kOffClass];
    dev.autoReconnect = (in[kOffFlags] & FLAG_AUTO_RECONNECT) != 0;
    std::memcpy(dev.name, in + kOffName, ClientDevice::NAME_SIZE);
    *out = dev;
    return true;
}

int BleClientRegistry::find(const uint8_t addr[6], uint8_t addrType) const {
    if (!addr) return -1;
    for (int i = 0; i < CAPACITY; ++i) {
        if (used_[i] && slots_[i].addrType == addrType &&
            std::memcmp(slots_[i].addr, addr, sizeof(slots_[i].addr)) == 0) {
            return i;
        }
    }
    return -1;
}

int BleClientRegistry::put(const ClientDevice& dev) {
    int slot = find(dev.addr, dev.addrType);
    for (int i = 0; slot < 0 && i < CAPACITY; ++i) {
        if (!used_[i]) slot = i;
    }
    if (slot < 0) return -1;
    slots_[slot] = dev;
    slots_[slot].name[ClientDevice::NAME_SIZE - 1] = '\0';
    used_[slot] = true;
    return slot;
}

bool BleClientRegistry::load(int slot, const ClientDevice& dev) {
    if (!validSlot(slot)) return false;
    slots_[slot] = dev;
    used_[slot] = true;
    return true;
}

bool BleClientRegistry::erase(int slot) {
    if (!validSlot(slot)) return false;
    slots_[slot] = ClientDevice();
    used_[slot] = false;
    return true;
}

bool BleClientRegistry::used(int slot) const {
    return validSlot(slot) && used_[slot];
}

uint8_t BleClientRegistry::count() const {
    uint8_t n = 0;
    for (bool u : used_) n += u ? 1 : 0;
    return n;
}

void BleClientRegistry::clear() {
    for (int i = 0; i < CAPACITY; ++i) erase(i);
}

}  // namespace cdc::bleclient
