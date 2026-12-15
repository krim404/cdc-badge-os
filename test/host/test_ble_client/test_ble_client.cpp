// Host unit tests for the BLE client layer (cdc_bleclient):
//   - a device record encodes to its fixed format and decodes back
//   - a record of another size or format, an address type above 1, class
//     NONE, unknown flags or an unterminated name is refused
//   - put() updates the slot of a known address, fills free slots and
//     refuses a new device when every slot is used; erase() frees a slot
//   - a driver matches by appearance, or by its service UUID only when no
//     appearance is advertised
// Run with: pio test -e native

#include <unity.h>

#include <cstring>

#include "../../../components/cdc_bleclient/src/AdvMatch.cpp"
#include "../../../components/cdc_bleclient/src/BleClientRegistry.cpp"
#include "../../../components/cdc_hal/src/BleAdvParser.cpp"

using cdc::bleclient::AdvMatch;
using cdc::bleclient::BleClientRegistry;
using cdc::bleclient::ClientDevice;
namespace DeviceClass = cdc::bleclient::DeviceClass;

namespace {

ClientDevice device(uint8_t last, const char* name) {
    ClientDevice d;
    const uint8_t addr[6] = {last, 0x22, 0x33, 0x44, 0x55, 0x66};
    std::memcpy(d.addr, addr, sizeof(addr));
    d.addrType = 1;
    d.classId = DeviceClass::KEYBOARD;
    d.autoReconnect = false;
    std::strncpy(d.name, name, sizeof(d.name) - 1);
    return d;
}

constexpr uint16_t kHidService = 0x1812;
constexpr uint16_t kKeyboardAppearance = 0x03C1;
constexpr uint16_t kAppearances[] = {kKeyboardAppearance};
const AdvMatch kKeyboard{kHidService, kAppearances, 1};

}  // namespace

void setUp() {}
void tearDown() {}

void test_record_round_trip() {
    const ClientDevice d = device(0x11, "K380 Keyb\xC3\xB6rd");
    uint8_t rec[BleClientRegistry::RECORD_SIZE];
    TEST_ASSERT_TRUE(BleClientRegistry::encode(d, rec));
    TEST_ASSERT_EQUAL_UINT8(BleClientRegistry::RECORD_FORMAT, rec[0]);
    TEST_ASSERT_EQUAL_UINT8(0x11, rec[1]);
    TEST_ASSERT_EQUAL_UINT8(1, rec[7]);
    TEST_ASSERT_EQUAL_UINT8(DeviceClass::KEYBOARD, rec[8]);
    TEST_ASSERT_EQUAL_UINT8(0, rec[9]);
    TEST_ASSERT_EQUAL_STRING(d.name, reinterpret_cast<const char*>(rec + 10));

    ClientDevice back;
    TEST_ASSERT_TRUE(BleClientRegistry::decode(rec, sizeof(rec), &back));
    TEST_ASSERT_EQUAL_MEMORY(d.addr, back.addr, 6);
    TEST_ASSERT_EQUAL_UINT8(d.addrType, back.addrType);
    TEST_ASSERT_EQUAL_UINT8(d.classId, back.classId);
    TEST_ASSERT_FALSE(back.autoReconnect);
    TEST_ASSERT_EQUAL_STRING(d.name, back.name);

    ClientDevice on = d;
    on.autoReconnect = true;
    TEST_ASSERT_TRUE(BleClientRegistry::encode(on, rec));
    TEST_ASSERT_EQUAL_UINT8(BleClientRegistry::FLAG_AUTO_RECONNECT, rec[9]);
    TEST_ASSERT_TRUE(BleClientRegistry::decode(rec, sizeof(rec), &back));
    TEST_ASSERT_TRUE(back.autoReconnect);
}

void test_record_refusals() {
    ClientDevice d = device(0x11, "x");
    uint8_t rec[BleClientRegistry::RECORD_SIZE];
    ClientDevice out;

    d.addrType = 2;
    TEST_ASSERT_FALSE(BleClientRegistry::encode(d, rec));
    d.addrType = 0;
    d.classId = DeviceClass::NONE;
    TEST_ASSERT_FALSE(BleClientRegistry::encode(d, rec));
    d.classId = DeviceClass::KEYBOARD;
    TEST_ASSERT_TRUE(BleClientRegistry::encode(d, rec));

    TEST_ASSERT_FALSE(BleClientRegistry::decode(rec, sizeof(rec) - 1, &out));
    uint8_t bad[BleClientRegistry::RECORD_SIZE];
    std::memcpy(bad, rec, sizeof(bad));
    bad[0] = BleClientRegistry::RECORD_FORMAT + 1;
    TEST_ASSERT_FALSE(BleClientRegistry::decode(bad, sizeof(bad), &out));
    std::memcpy(bad, rec, sizeof(bad));
    bad[7] = 3;
    TEST_ASSERT_FALSE(BleClientRegistry::decode(bad, sizeof(bad), &out));
    std::memcpy(bad, rec, sizeof(bad));
    bad[8] = DeviceClass::NONE;
    TEST_ASSERT_FALSE(BleClientRegistry::decode(bad, sizeof(bad), &out));
    std::memcpy(bad, rec, sizeof(bad));
    bad[9] = 0x80;
    TEST_ASSERT_FALSE(BleClientRegistry::decode(bad, sizeof(bad), &out));
    std::memcpy(bad, rec, sizeof(bad));
    std::memset(bad + 10, 'A', ClientDevice::NAME_SIZE);
    TEST_ASSERT_FALSE(BleClientRegistry::decode(bad, sizeof(bad), &out));
}

void test_put_find_erase_capacity() {
    BleClientRegistry reg;
    for (uint8_t i = 0; i < BleClientRegistry::CAPACITY; ++i) {
        TEST_ASSERT_EQUAL_INT(i, reg.put(device(i, "dev")));
    }
    TEST_ASSERT_EQUAL_UINT8(BleClientRegistry::CAPACITY, reg.count());
    TEST_ASSERT_EQUAL_INT(-1, reg.put(device(0x99, "new")));

    // A known address updates its slot.
    ClientDevice renamed = device(2, "renamed");
    TEST_ASSERT_EQUAL_INT(2, reg.put(renamed));
    TEST_ASSERT_EQUAL_STRING("renamed", reg.at(2).name);
    TEST_ASSERT_EQUAL_INT(2, reg.find(renamed.addr, renamed.addrType));
    TEST_ASSERT_EQUAL_INT(-1, reg.find(renamed.addr, 0));

    TEST_ASSERT_TRUE(reg.erase(1));
    TEST_ASSERT_FALSE(reg.used(1));
    TEST_ASSERT_EQUAL_INT(1, reg.put(device(0x99, "new")));
    TEST_ASSERT_FALSE(reg.erase(BleClientRegistry::CAPACITY));
}

void test_match_by_appearance_or_service() {
    // Flags, appearance 0x03C1, 16-bit UUID 0x1812.
    const uint8_t keyboard[] = {0x02, 0x01, 0x06, 0x03, 0x19, 0xC1, 0x03, 0x03, 0x03, 0x12, 0x18};
    TEST_ASSERT_TRUE(cdc::bleclient::matchesAdvertisement(kKeyboard, keyboard, sizeof(keyboard)));

    // Appearance alone.
    const uint8_t appearanceOnly[] = {0x03, 0x19, 0xC1, 0x03};
    TEST_ASSERT_TRUE(cdc::bleclient::matchesAdvertisement(kKeyboard, appearanceOnly, sizeof(appearanceOnly)));

    // A mouse advertises the HID service with the mouse appearance 0x03C2.
    const uint8_t mouse[] = {0x03, 0x19, 0xC2, 0x03, 0x03, 0x03, 0x12, 0x18};
    TEST_ASSERT_FALSE(cdc::bleclient::matchesAdvertisement(kKeyboard, mouse, sizeof(mouse)));

    // The HID service in an incomplete list, no appearance.
    const uint8_t serviceOnly[] = {0x05, 0x02, 0x0F, 0x18, 0x12, 0x18};
    TEST_ASSERT_TRUE(cdc::bleclient::matchesAdvertisement(kKeyboard, serviceOnly, sizeof(serviceOnly)));

    // Neither, and a truncated structure.
    const uint8_t other[] = {0x03, 0x03, 0x0F, 0x18};
    TEST_ASSERT_FALSE(cdc::bleclient::matchesAdvertisement(kKeyboard, other, sizeof(other)));
    const uint8_t truncated[] = {0x05, 0x03, 0x12};
    TEST_ASSERT_FALSE(cdc::bleclient::matchesAdvertisement(kKeyboard, truncated, sizeof(truncated)));
    TEST_ASSERT_FALSE(cdc::bleclient::matchesAdvertisement(kKeyboard, nullptr, 0));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_record_round_trip);
    RUN_TEST(test_record_refusals);
    RUN_TEST(test_put_find_erase_capacity);
    RUN_TEST(test_match_by_appearance_or_service);
    return UNITY_END();
}
