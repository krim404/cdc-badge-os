/**
 * \file
 * \brief Host unit test for the beacon (cdc_msg/BeaconManager): its name and
 *        its advertising.
 *
 * Compiles components/cdc_msg/src/BeaconManager.cpp against a string model of
 * NVS and a model of the Bluetooth controller. The factory default name is the same
 * on every badge and never carries the badge name from NVS "display"/"name";
 * only a beacon name the owner sets is advertised instead.
 *
 * Contracts of the advertising:
 * - Switching the beacon on starts Bluetooth and reports when that fails.
 * - Switching it off while Bluetooth is off keeps the service UUID off the
 *   air when Bluetooth comes back.
 * - Advertising that ended without a report starts again after a second; the
 *   beacon does not count as active meanwhile.
 */

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "esp_timer.h"
#include "nvs.h"
#include "cdc_hal/IBluetoothController.h"

#include "../../../components/cdc_msg/src/BeaconManager.cpp"

#include <unity.h>

using cdc::msg::BeaconManager;

/** \brief ESP_ERR_NVS_NOT_FOUND of ESP-IDF. */
static constexpr esp_err_t kNvsNotFound = 0x1102;
/** \brief Key of the badge name in NVS namespace "display". */
static constexpr const char* kDisplayNameKey = "display/name";
/** \brief Key of the beacon name in NVS namespace "msg". */
static constexpr const char* kBeaconNameKey = "msg/bname";
static constexpr const char* kOwnerName = "Alice Example";
static constexpr const char* kChosenName = "Alice";

// NVS model: values (u8 as decimal text) keyed by "<namespace>/<key>"; a handle is the index of its
// namespace in s_handles plus one.
static std::map<std::string, std::string> s_nvs;
static std::vector<std::string> s_handles;

static std::string nvsKey(nvs_handle_t handle, const char* key) {
    return s_handles.at(handle - 1) + "/" + key;
}

esp_err_t nvs_open(const char* ns, nvs_open_mode_t, nvs_handle_t* handle) {
    s_handles.push_back(ns);
    *handle = static_cast<nvs_handle_t>(s_handles.size());
    return ESP_OK;
}

void nvs_close(nvs_handle_t) {}

esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }

esp_err_t nvs_get_u8(nvs_handle_t handle, const char* key, uint8_t* out) {
    auto it = s_nvs.find(nvsKey(handle, key));
    if (it == s_nvs.end()) return kNvsNotFound;
    *out = static_cast<uint8_t>(std::stoul(it->second));
    return ESP_OK;
}

esp_err_t nvs_set_u8(nvs_handle_t handle, const char* key, uint8_t value) {
    s_nvs[nvsKey(handle, key)] = std::to_string(value);
    return ESP_OK;
}

esp_err_t nvs_get_str(nvs_handle_t handle, const char* key, char* out, size_t* len) {
    auto it = s_nvs.find(nvsKey(handle, key));
    if (it == s_nvs.end()) return kNvsNotFound;
    if (*len < it->second.size() + 1) return ESP_FAIL;
    std::memcpy(out, it->second.c_str(), it->second.size() + 1);
    *len = it->second.size() + 1;
    return ESP_OK;
}

esp_err_t nvs_set_str(nvs_handle_t handle, const char* key, const char* value) {
    s_nvs[nvsKey(handle, key)] = value;
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char* key) {
    return s_nvs.erase(nvsKey(handle, key)) ? ESP_OK : kNvsNotFound;
}

/** \brief Bluetooth controller model: power, the registered UUID and whether it is on the air. */
class FakeBle : public cdc::hal::IBluetoothController {
public:
    bool up = false;
    bool startFails = false;
    bool uuid = false;
    bool onAir = false;
    int starts = 0;

    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState::STARTED; }
    const char* getName() const override { return "fake_ble"; }
    bool enable() override {
        up = !startFails;
        onAir = up;
        return up;
    }
    void disable() override { up = onAir = false; }
    bool isEnabled() const override { return up; }
    bool getMacAddress(uint8_t*) const override { return false; }
    void setDeviceName(const char*) override {}
    const char* getDeviceName() const override { return ""; }
    bool isConnected() const override { return false; }
    void disconnect() override {}
    int8_t getRssi() const override { return 0; }
    void startAdvertising() override {
        ++starts;
        onAir = up;
    }
    bool isAdvertising() const override { return onAir; }
    bool addAdvertisingUuid(const cdc::hal::BleUuid&) override { return uuid = true; }
    void removeAdvertisingUuid(const cdc::hal::BleUuid&) override { uuid = false; }
};
static FakeBle s_ble;

namespace cdc::hal {
IBluetoothController* getBluetoothControllerInstance() { return &s_ble; }
}  // namespace cdc::hal

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

/** \brief Name a freshly booted badge advertises with the current NVS content. */
static std::string bootName() {
    BeaconManager beacon;
    beacon.load();
    return beacon.getName();
}

void setUp(void) {
    s_nvs.clear();
    s_handles.clear();
    s_ble = FakeBle();
}
void tearDown(void) {}

static void test_default_name_is_neutral(void) {
    const std::string blank = bootName();
    TEST_ASSERT_FALSE(blank.empty());

    s_nvs[kDisplayNameKey] = kOwnerName;
    const std::string named = bootName();

    TEST_ASSERT_EQUAL_STRING(blank.c_str(), named.c_str());
    TEST_ASSERT_NULL(std::strstr(named.c_str(), kOwnerName));
}

static void test_owner_sets_beacon_name(void) {
    s_nvs[kDisplayNameKey] = kOwnerName;
    const std::string neutral = bootName();

    BeaconManager beacon;
    beacon.load();
    beacon.setName(kChosenName);
    TEST_ASSERT_EQUAL_STRING(kChosenName, beacon.getName());
    TEST_ASSERT_EQUAL_STRING(kChosenName, bootName().c_str());

    beacon.setName("");
    TEST_ASSERT_EQUAL_UINT(0, s_nvs.count(kBeaconNameKey));
    TEST_ASSERT_EQUAL_STRING(neutral.c_str(), beacon.getName());
    TEST_ASSERT_EQUAL_STRING(neutral.c_str(), bootName().c_str());
}

static void test_switching_on_starts_bluetooth(void) {
    BeaconManager beacon;
    beacon.setEnabled(false);
    TEST_ASSERT_TRUE(beacon.setEnabled(true));
    TEST_ASSERT_TRUE(s_ble.up);
    TEST_ASSERT_TRUE(s_ble.uuid);
    TEST_ASSERT_TRUE(beacon.isActive());
}

static void test_failed_bluetooth_start_is_reported(void) {
    BeaconManager beacon;
    beacon.setEnabled(false);
    s_ble.startFails = true;
    TEST_ASSERT_FALSE(beacon.setEnabled(true));
    TEST_ASSERT_TRUE(beacon.isEnabled());
    TEST_ASSERT_FALSE(beacon.isActive());
}

static void test_switched_off_without_bluetooth_stays_off_the_air(void) {
    BeaconManager beacon;
    TEST_ASSERT_TRUE(beacon.setEnabled(true));
    s_ble.disable();
    beacon.reconcile();
    beacon.setEnabled(false);
    s_ble.enable();
    beacon.reconcile();
    TEST_ASSERT_FALSE(s_ble.uuid);
}

static void test_silent_end_of_advertising_is_repaired(void) {
    constexpr int64_t kSecondUs = 1000000;
    BeaconManager beacon;
    beacon.setEnabled(true);
    g_nowUs += 10 * kSecondUs;
    beacon.reconcile();
    s_ble.onAir = false;
    s_ble.starts = 0;
    TEST_ASSERT_FALSE(beacon.isActive());

    g_nowUs += kSecondUs / 2;
    beacon.reconcile();
    TEST_ASSERT_EQUAL(0, s_ble.starts);
    g_nowUs += kSecondUs / 2;
    beacon.reconcile();
    TEST_ASSERT_EQUAL(1, s_ble.starts);
    TEST_ASSERT_TRUE(beacon.isActive());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_default_name_is_neutral);
    RUN_TEST(test_owner_sets_beacon_name);
    RUN_TEST(test_switching_on_starts_bluetooth);
    RUN_TEST(test_failed_bluetooth_start_is_reported);
    RUN_TEST(test_switched_off_without_bluetooth_stays_off_the_air);
    RUN_TEST(test_silent_end_of_advertising_is_repaired);
    return UNITY_END();
}
