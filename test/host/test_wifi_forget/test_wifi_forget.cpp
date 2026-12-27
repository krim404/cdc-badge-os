/**
 * \file
 * \brief Host unit test for forgetting the saved WiFi network and for the
 *        SNTP time handler and query.
 *
 * Compiles components/cdc_os_ui/src/WifiHandlers.cpp against a model of NVS,
 * a fake RTC and a fake connected WiFi controller. Covers
 * \ref cdc::ui::WifiHandlers::clearConfig (no key of the saved network and
 * none of the WiFi driver remains in NVS, the wizard holds no password),
 * `sntp_sync_time` (only a time the RTC accepts completes the sync) and
 * \ref cdc::ui::WifiHandlers::queryNtp (one SNTP run at a time: a query made
 * during another thread's run shares its result, a later query runs again).
 * Covers the trial of an entered network: a failed one never replaces the saved
 * network, a rejected password is never saved, and the connect result is
 * reported with the radio already off after a failure.
 */

#include "../../../components/cdc_os_ui/src/WifiHandlers.cpp"

#include <unity.h>

#include <chrono>
#include <cstdlib>
#include <initializer_list>
#include <map>
#include <string>
#include <thread>
#include <vector>

using cdc::ui::WifiHandlers;

static constexpr const char* kWifiNs = "wifi";
static constexpr const char* kDriverNs = "nvs.net80211";

// ---------------------------------------------------------------------------
// NVS model: namespace -> key -> value (all types stored as text)
// ---------------------------------------------------------------------------

struct NvsModel {
    std::map<std::string, std::map<std::string, std::string>> ns;
    std::vector<std::string> handles;
    esp_err_t eraseError = ESP_OK;
    std::vector<std::string> purged;  ///< Namespaces whose erased values are overwritten.
};
static NvsModel s_nvs;

static std::map<std::string, std::string>* entries(nvs_handle_t h) {
    if (h == 0 || h > s_nvs.handles.size()) return nullptr;
    return &s_nvs.ns[s_nvs.handles[h - 1]];
}

esp_err_t nvs_open(const char* ns, nvs_open_mode_t mode, nvs_handle_t* handle) {
    if (mode == NVS_READONLY && s_nvs.ns.find(ns) == s_nvs.ns.end()) return ESP_ERR_NVS_NOT_FOUND;
    s_nvs.ns[ns];
    s_nvs.handles.push_back(ns);
    *handle = static_cast<nvs_handle_t>(s_nvs.handles.size());
    return ESP_OK;
}
void nvs_close(nvs_handle_t) {}
esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }

esp_err_t nvs_purge_all(nvs_handle_t h) {
    s_nvs.purged.push_back(s_nvs.handles[h - 1]);
    return ESP_OK;
}

esp_err_t nvs_erase_all(nvs_handle_t h) {
    if (s_nvs.eraseError != ESP_OK) return s_nvs.eraseError;
    entries(h)->clear();
    return ESP_OK;
}

static esp_err_t setText(nvs_handle_t h, const char* key, const std::string& v) {
    (*entries(h))[key] = v;
    return ESP_OK;
}
esp_err_t nvs_set_u8(nvs_handle_t h, const char* key, uint8_t v) { return setText(h, key, std::to_string(v)); }
esp_err_t nvs_set_u32(nvs_handle_t h, const char* key, uint32_t v) { return setText(h, key, std::to_string(v)); }
esp_err_t nvs_set_str(nvs_handle_t h, const char* key, const char* v) { return setText(h, key, v); }

static const std::string* getText(nvs_handle_t h, const char* key) {
    auto* e = entries(h);
    auto it = e->find(key);
    return it == e->end() ? nullptr : &it->second;
}
esp_err_t nvs_get_u8(nvs_handle_t h, const char* key, uint8_t* v) {
    const std::string* t = getText(h, key);
    if (!t) return ESP_ERR_NVS_NOT_FOUND;
    *v = static_cast<uint8_t>(std::stoul(*t));
    return ESP_OK;
}
esp_err_t nvs_get_u32(nvs_handle_t h, const char* key, uint32_t* v) {
    const std::string* t = getText(h, key);
    if (!t) return ESP_ERR_NVS_NOT_FOUND;
    *v = static_cast<uint32_t>(std::stoul(*t));
    return ESP_OK;
}
esp_err_t nvs_get_str(nvs_handle_t h, const char* key, char* v, size_t* len) {
    const std::string* t = getText(h, key);
    if (!t) return ESP_ERR_NVS_NOT_FOUND;
    if (t->size() + 1 > *len) return ESP_FAIL;
    std::memcpy(v, t->c_str(), t->size() + 1);
    *len = t->size() + 1;
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// Fake RTC: accepts times from kEarliest on
// ---------------------------------------------------------------------------

static constexpr time_t kEarliest = 1700000000;

class FakeRtc : public cdc::hal::IRtc {
public:
    time_t setTo = 0;
    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState::STARTED; }
    const char* getName() const override { return "rtc"; }
    void getTime(struct tm*) const override {}
    void getTimeStr(char*, size_t) const override {}
    void getDateStr(char*, size_t) const override {}
    bool setTime(int, int, int) override { return false; }
    bool setDate(int, int, int) override { return false; }
    bool setTimestamp(time_t t) override {
        if (t < kEarliest) return false;
        setTo = t;
        return true;
    }
    time_t getTimestamp() const override { return setTo; }
    bool isTimeSet() const override { return setTo != 0; }
    time_t getLastSetTime() const override { return setTo; }
    cdc::hal::ExternalClockReading syncExternalClock(cdc::hal::ClockSync) override { return {}; }
    void releaseExternalClock() override {}
    void setTimezoneOffset(int8_t) override {}
    int8_t getTimezoneOffset() const override { return 0; }
    void setDaylightSaving(bool) override {}
    bool isDaylightSaving() const override { return false; }
};
static FakeRtc s_rtc;

// ---------------------------------------------------------------------------
// Fake WiFi controller: always connected, counts connection checks
// ---------------------------------------------------------------------------

class FakeWifi : public cdc::hal::IWifiController {
public:
    mutable std::atomic<int> connectedChecks{0};
    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState::STARTED; }
    const char* getName() const override { return "wifi"; }
    bool enable(cdc::hal::WifiMode) override { return true; }
    void disable() override {}
    bool isEnabled() const override { return true; }
    cdc::hal::WifiMode getMode() const override { return cdc::hal::WifiMode::STA; }
    cdc::hal::WifiState getWifiState() const override { return {}; }
    bool connect(const cdc::hal::WifiStaConfig&, uint32_t) override { return true; }
    bool waitForConnection(uint32_t) override { return true; }
    cdc::hal::WifiFailure getLastFailure() const override { return {}; }
    void disconnect() override {}
    bool isConnected() const override { ++connectedChecks; return true; }
    const char* getCurrentSsid() const override { return ""; }
    bool getIpAddress(char*, size_t) const override { return false; }
    bool getMacAddress(uint8_t*) const override { return false; }
    int8_t getRssi() const override { return 0; }
    bool startScan(uint8_t) override { return false; }
    bool isScanComplete() const override { return false; }
    uint8_t getScanResults(cdc::hal::WifiScanResult*, uint8_t) override { return 0; }
    uint8_t getScanNetworks(cdc::hal::WifiScanResult*, uint8_t) override { return 0; }
    const cdc::hal::WifiApConfig* getApConfig() const override { return nullptr; }
    uint8_t getConnectedStations() const override { return 0; }
    bool startFtmResponder(const char*, uint8_t*, uint8_t&) override { return false; }
    void stopFtmResponder() override {}
    bool isFtmResponderActive() const override { return false; }
    bool startFtm(const uint8_t*, uint8_t, uint8_t) override { return false; }
    cdc::hal::FtmResult getFtmResult() const override { return {}; }
};
static FakeWifi s_wifi;

/// Controller whose attempts end as the test sets `state` and `failure`.
class AttemptWifi : public FakeWifi {
public:
    bool on = false;
    cdc::hal::WifiState state = cdc::hal::WifiState::DISCONNECTED;
    cdc::hal::WifiFailure failure = cdc::hal::WifiFailure::NONE;
    std::string ssid;
    bool enable(cdc::hal::WifiMode) override { return on = true; }
    void disable() override {
        on = false;
        state = cdc::hal::WifiState::DISCONNECTED;
    }
    bool isEnabled() const override { return on; }
    bool isConnected() const override { return state == cdc::hal::WifiState::GOT_IP; }
    cdc::hal::WifiState getWifiState() const override { return state; }
    cdc::hal::WifiFailure getLastFailure() const override { return failure; }
    void disconnect() override { state = cdc::hal::WifiState::DISCONNECTED; }
    bool connect(const cdc::hal::WifiStaConfig& config, uint32_t) override {
        ssid = config.ssid;
        state = cdc::hal::WifiState::CONNECTING;
        failure = cdc::hal::WifiFailure::NONE;
        return true;
    }
    void end(cdc::hal::WifiState s, cdc::hal::WifiFailure f) {
        state = s;
        failure = f;
    }
};
static cdc::hal::IWifiController* s_activeWifi = nullptr;

namespace cdc::hal {
IRtc* getRtcInstance() { return &s_rtc; }
IWifiController* getWifiControllerInstance() { return s_activeWifi; }
}  // namespace cdc::hal

// ---------------------------------------------------------------------------
// SNTP status as kept by ESP-IDF; esp_sntp_init counts the runs and, when
// s_completeOnInit is set, completes the sync at once
// ---------------------------------------------------------------------------

static std::atomic<sntp_sync_status_t> s_syncStatus{SNTP_SYNC_STATUS_RESET};
static std::atomic<int> s_sntpRuns{0};
static bool s_completeOnInit = false;
extern "C" void sntp_set_sync_status(sntp_sync_status_t status) { s_syncStatus = status; }
void esp_sntp_setoperatingmode(esp_sntp_operatingmode_t) {}
void esp_sntp_setservername(uint8_t, const char*) {}
sntp_sync_status_t esp_sntp_get_sync_status() { return s_syncStatus; }
void esp_sntp_init() {
    ++s_sntpRuns;
    if (s_completeOnInit) s_syncStatus = SNTP_SYNC_STATUS_COMPLETED;
}
void esp_sntp_stop() {}

void vTaskDelay(TickType_t ticks) { std::this_thread::sleep_for(std::chrono::milliseconds(ticks)); }
int64_t esp_timer_get_time() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------
// Platform pieces WifiHandlers.cpp links against but these tests never reach
// ---------------------------------------------------------------------------

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}
namespace cdc::ui {
I18n& I18n::instance() { std::abort(); }
const char* I18n::tr(const char* key) const { return key; }
ViewStack& ViewStack::instance() { std::abort(); }
void ViewStack::hideModal() {}
void ViewStack::render(bool) {}
void showToastTask(const char*, uint16_t) {}
void hideToast() {}
}  // namespace cdc::ui

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

void setUp() {
    s_nvs = NvsModel{};
    s_rtc.setTo = 0;
    s_syncStatus = SNTP_SYNC_STATUS_RESET;
    s_sntpRuns = 0;
    s_completeOnInit = false;
    s_wifi.connectedChecks = 0;
    s_activeWifi = nullptr;
}
void tearDown() {}

/// \brief Fills both namespaces as a saved network and the driver leave them.
static void saveNetwork() {
    WifiHandlers::instance().setCredentials("HomeNet", "secret-passphrase");
    WifiHandlers::instance().saveConfig();
    nvs_handle_t h = 0;
    nvs_open(kDriverNs, NVS_READWRITE, &h);
    nvs_set_str(h, "sta.ssid", "HomeNet");
    nvs_set_str(h, "sta.pswd", "secret-passphrase");
}

void test_clear_config_leaves_no_wifi_key(void) {
    saveNetwork();
    auto& wh = WifiHandlers::instance();
    TEST_ASSERT_FALSE(s_nvs.ns[kWifiNs].empty());
    TEST_ASSERT_TRUE(wh.config().valid);

    TEST_ASSERT_TRUE(wh.clearConfig());

    TEST_ASSERT_TRUE(s_nvs.ns[kWifiNs].empty());
    TEST_ASSERT_TRUE(s_nvs.ns[kDriverNs].empty());
    TEST_ASSERT_EQUAL(2, s_nvs.purged.size());
    TEST_ASSERT_FALSE(wh.config().valid);
    TEST_ASSERT_EQUAL_STRING("", wh.config().password);
    TEST_ASSERT_EQUAL_STRING("", wh.wizard().password);
    TEST_ASSERT_FALSE(wh.isUserEnabled());
}

void test_clear_config_reports_erase_failure(void) {
    saveNetwork();
    s_nvs.eraseError = ESP_FAIL;
    TEST_ASSERT_FALSE(WifiHandlers::instance().clearConfig());
}

void test_sntp_time_refused_by_rtc_does_not_complete(void) {
    struct timeval tv = {kEarliest - 1, 0};
    sntp_sync_time(&tv);
    TEST_ASSERT_EQUAL(SNTP_SYNC_STATUS_RESET, s_syncStatus);
    TEST_ASSERT_EQUAL(0, s_rtc.setTo);
}

void test_sntp_time_accepted_by_rtc_completes(void) {
    struct timeval tv = {kEarliest, 0};
    sntp_sync_time(&tv);
    TEST_ASSERT_EQUAL(SNTP_SYNC_STATUS_COMPLETED, s_syncStatus);
    TEST_ASSERT_EQUAL(kEarliest, s_rtc.setTo);
}

void test_sntp_moves_a_set_clock_by_a_day_at_most(void) {
    constexpr time_t kNow = kEarliest + 100 * 86400;
    s_rtc.setTo = kNow;
    for (const time_t far : {kNow + 86401, kNow - 86401}) {
        struct timeval tv = {far, 0};
        sntp_sync_time(&tv);
        TEST_ASSERT_EQUAL(SNTP_SYNC_STATUS_RESET, s_syncStatus);
        TEST_ASSERT_EQUAL(kNow, s_rtc.setTo);
    }
    struct timeval near = {kNow - 86400, 0};
    sntp_sync_time(&near);
    TEST_ASSERT_EQUAL(SNTP_SYNC_STATUS_COMPLETED, s_syncStatus);
    TEST_ASSERT_EQUAL(kNow - 86400, s_rtc.setTo);
}

void test_query_during_a_run_shares_its_result(void) {
    s_activeWifi = &s_wifi;
    auto& wh = WifiHandlers::instance();
    bool first = false;
    bool second = false;

    std::thread a([&] { first = wh.queryNtp(); });
    while (s_sntpRuns == 0) std::this_thread::yield();
    std::thread b([&] { second = wh.queryNtp(); });
    while (s_wifi.connectedChecks < 2) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(cdc::ui::NTP_POLL_INTERVAL_MS / 2));
    s_syncStatus = SNTP_SYNC_STATUS_COMPLETED;
    a.join();
    b.join();

    TEST_ASSERT_TRUE(first);
    TEST_ASSERT_TRUE(second);
    TEST_ASSERT_EQUAL(1, s_sntpRuns.load());
    TEST_ASSERT_NULL(wh.getLastError());
}

void test_query_after_a_run_runs_again(void) {
    s_activeWifi = &s_wifi;
    s_completeOnInit = true;
    auto& wh = WifiHandlers::instance();

    TEST_ASSERT_TRUE(wh.queryNtp());
    TEST_ASSERT_TRUE(wh.queryNtp());
    TEST_ASSERT_EQUAL(2, s_sntpRuns.load());
}

static int s_results = 0;
static bool s_connected = false;
static bool s_radioOnAtResult = false;
static void onResult(bool connected) {
    ++s_results;
    s_connected = connected;
    s_radioOnAtResult = s_activeWifi->isEnabled();
}

/// \brief Tries "NewNet" and lets the attempt end as given.
static void tryNewNet(AttemptWifi& wifi, cdc::hal::WifiState state, cdc::hal::WifiFailure failure) {
    s_activeWifi = &wifi;
    s_results = 0;
    auto& wh = WifiHandlers::instance();
    wh.setCredentials("NewNet", "other-passphrase");
    wh.tryConfig();
    TEST_ASSERT_TRUE(wh.setUserEnabled(true, onResult));
    TEST_ASSERT_EQUAL_STRING("NewNet", wifi.ssid.c_str());
    wh.poll();
    TEST_ASSERT_EQUAL(0, s_results);
    TEST_ASSERT_TRUE(s_nvs.ns[kWifiNs]["ssid"] != "NewNet");
    wifi.end(state, failure);
    wh.poll();
    TEST_ASSERT_EQUAL(1, s_results);
}

void test_failed_trial_keeps_the_saved_network(void) {
    using cdc::hal::WifiFailure;
    auto& wh = WifiHandlers::instance();
    for (int i = 0; i < 2; ++i) {
        saveNetwork();
        AttemptWifi wifi;
        const WifiFailure failure = i == 0 ? WifiFailure::AUTH : WifiFailure::NO_AP;
        tryNewNet(wifi, cdc::hal::WifiState::CONNECTION_FAILED, failure);
        TEST_ASSERT_FALSE(s_connected);
        TEST_ASSERT_FALSE(s_radioOnAtResult);
        TEST_ASSERT_EQUAL(i == 0, wh.passwordRejected());
        TEST_ASSERT_EQUAL_STRING("HomeNet", s_nvs.ns[kWifiNs]["ssid"].c_str());
        TEST_ASSERT_EQUAL_STRING("secret-passphrase", s_nvs.ns[kWifiNs]["pass"].c_str());
        TEST_ASSERT_EQUAL_STRING("HomeNet", wh.activeConfig().ssid);
        TEST_ASSERT_FALSE(wh.isUserEnabled());

        TEST_ASSERT_TRUE(wh.setUserEnabled(true, onResult));
        TEST_ASSERT_EQUAL_STRING("HomeNet", wifi.ssid.c_str());
        wh.setUserEnabled(false);
    }
}

void test_rejected_password_is_never_saved(void) {
    auto& wh = WifiHandlers::instance();
    wh.clearConfig();
    AttemptWifi wifi;
    tryNewNet(wifi, cdc::hal::WifiState::CONNECTION_FAILED, cdc::hal::WifiFailure::AUTH);
    TEST_ASSERT_TRUE(s_nvs.ns[kWifiNs]["ssid"].empty());
    TEST_ASSERT_TRUE(s_nvs.ns[kWifiNs]["pass"].empty());
    TEST_ASSERT_FALSE(wh.activeConfig().valid);
}

void test_unreachable_first_network_is_saved(void) {
    auto& wh = WifiHandlers::instance();
    wh.clearConfig();
    AttemptWifi wifi;
    tryNewNet(wifi, cdc::hal::WifiState::CONNECTION_FAILED, cdc::hal::WifiFailure::NO_AP);
    TEST_ASSERT_EQUAL_STRING("NewNet", s_nvs.ns[kWifiNs]["ssid"].c_str());
    TEST_ASSERT_TRUE(wh.config().valid);
}

void test_working_trial_replaces_the_saved_network(void) {
    saveNetwork();
    auto& wh = WifiHandlers::instance();
    AttemptWifi wifi;
    tryNewNet(wifi, cdc::hal::WifiState::GOT_IP, cdc::hal::WifiFailure::NONE);
    TEST_ASSERT_TRUE(s_connected);
    TEST_ASSERT_TRUE(s_radioOnAtResult);
    TEST_ASSERT_TRUE(wh.isUserEnabled());
    TEST_ASSERT_EQUAL_STRING("NewNet", s_nvs.ns[kWifiNs]["ssid"].c_str());
    TEST_ASSERT_EQUAL_STRING("other-passphrase", wh.config().password);
    wh.setUserEnabled(false);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_clear_config_leaves_no_wifi_key);
    RUN_TEST(test_clear_config_reports_erase_failure);
    RUN_TEST(test_sntp_time_refused_by_rtc_does_not_complete);
    RUN_TEST(test_sntp_time_accepted_by_rtc_completes);
    RUN_TEST(test_sntp_moves_a_set_clock_by_a_day_at_most);
    RUN_TEST(test_query_during_a_run_shares_its_result);
    RUN_TEST(test_query_after_a_run_runs_again);
    RUN_TEST(test_failed_trial_keeps_the_saved_network);
    RUN_TEST(test_rejected_password_is_never_saved);
    RUN_TEST(test_unreachable_first_network_is_saved);
    RUN_TEST(test_working_trial_replaces_the_saved_network);
    return UNITY_END();
}
