#include "cdc_os_ui/WifiHandlers.h"
#include "cdc_hal/IWifiController.h"
#include "cdc_hal/IRtc.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ToastView.h"
#include "cdc_log.h"
#include "nvs.h"
#include "esp_idf_version.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <atomic>
#include <cstring>
#include <cstdio>
#include <cstdlib>

namespace cdc::ui {

static const char* TAG = "WiFi";

/** \brief NVS namespace of the saved network. */
static constexpr const char* NVS_NAMESPACE = "wifi";
/** \brief NVS namespace in which the ESP-IDF WiFi driver keeps its station
 *         configuration. */
static constexpr const char* DRIVER_NVS_NAMESPACE = "nvs.net80211";

static constexpr const char* NTP_SERVERS[] = {"time.krim.dev", "pool.ntp.org", "time.google.com"};
static constexpr uint32_t NTP_POLL_INTERVAL_MS = 100;

/** \brief Largest step an unauthenticated NTP answer may move a clock that is set. */
static constexpr int64_t NTP_MAX_STEP_S = 24 * 60 * 60;

/** \brief Set when the last NTP answer was refused by \ref sntp_sync_time. */
static std::atomic<bool> s_ntpRejected{false};

/**
 * \brief Resets Wi-Fi wizard state to defaults.
 * \return void
 */
void WifiWizard::reset() {
    memset(this, 0, sizeof(*this));
    useDhcp = true;
    strncpy(netmask, "255.255.255.0", sizeof(netmask));
}

/**
 * \brief Returns singleton Wi-Fi handlers instance.
 * \return Reference to global `WifiHandlers` instance.
 */
WifiHandlers& WifiHandlers::instance() {
    static WifiHandlers s_instance;
    return s_instance;
}

/**
 * \brief Validates a single IPv4 octet.
 * \param val Octet value.
 * \return `true` if value is in `[0,255]`.
 */
bool WifiHandlers::isValidIpOctet(int val) {
    return val >= 0 && val <= 255;
}

/**
 * \brief Validates dotted IPv4 address string.
 * \param ip IPv4 address string.
 * \return `true` if address is syntactically and numerically valid.
 */
bool WifiHandlers::isValidIpAddress(const char* ip) {
    if (!ip || !ip[0]) return false;
    int a, b, c, d;
    if (sscanf(ip, "%d.%d.%d.%d", &a, &b, &c, &d) != 4) return false;
    return isValidIpOctet(a) && isValidIpOctet(b) && isValidIpOctet(c) && isValidIpOctet(d);
}

/**
 * \brief Parses dotted IPv4 string into packed `uint32_t`.
 * \param ip IPv4 address string.
 * \return Packed IPv4 value or `0` on parse/validation error.
 */
uint32_t WifiHandlers::parseIpAddress(const char* ip) const {
    int a, b, c, d;
    if (sscanf(ip, "%d.%d.%d.%d", &a, &b, &c, &d) != 4) return 0;
    if (!isValidIpOctet(a) || !isValidIpOctet(b) || !isValidIpOctet(c) || !isValidIpOctet(d)) return 0;
    return (static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(c) << 8) | static_cast<uint32_t>(d);
}

void WifiHandlers::formatIpAddress(uint32_t ip, char* out, size_t outSize) {
    snprintf(out, outSize, "%u.%u.%u.%u", static_cast<unsigned>((ip >> 24) & 0xFF),
             static_cast<unsigned>((ip >> 16) & 0xFF), static_cast<unsigned>((ip >> 8) & 0xFF),
             static_cast<unsigned>(ip & 0xFF));
}

/**
 * \brief Returns the persisted connect timeout, clamped to the valid range.
 */
uint32_t WifiHandlers::getConnectTimeoutMs() const {
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) != ESP_OK) {
        return WIFI_CONNECT_TIMEOUT_DEFAULT_MS;
    }
    uint32_t ms = WIFI_CONNECT_TIMEOUT_DEFAULT_MS;
    nvs_get_u32(nvs, "tout", &ms);
    nvs_close(nvs);
    if (ms < WIFI_CONNECT_TIMEOUT_MIN_MS) ms = WIFI_CONNECT_TIMEOUT_MIN_MS;
    if (ms > WIFI_CONNECT_TIMEOUT_MAX_MS) ms = WIFI_CONNECT_TIMEOUT_MAX_MS;
    return ms;
}

/**
 * \brief Persists the connect timeout if the value is in range.
 */
bool WifiHandlers::setConnectTimeoutMs(uint32_t ms) {
    if (ms < WIFI_CONNECT_TIMEOUT_MIN_MS || ms > WIFI_CONNECT_TIMEOUT_MAX_MS) {
        return false;
    }
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) != ESP_OK) return false;
    esp_err_t err = nvs_set_u32(nvs, "tout", ms);
    if (err == ESP_OK) nvs_commit(nvs);
    nvs_close(nvs);
    return err == ESP_OK;
}

/**
 * \brief Fills the wizard with credentials (DHCP, WPA2 or open without password).
 */
void WifiHandlers::setCredentials(const char* ssid, const char* password) {
    wizard_.reset();
    if (ssid) {
        strncpy(wizard_.ssid, ssid, sizeof(wizard_.ssid) - 1);
    }
    if (password) {
        strncpy(wizard_.password, password, sizeof(wizard_.password) - 1);
    }
    wizard_.security = wizard_.password[0] ? hal::WifiSecurity::WPA2_PSK
                                           : hal::WifiSecurity::OPEN;
    wizard_.useDhcp = true;
}

bool WifiHandlers::editConfig() {
    const WifiConfig cfg = config();
    if (!cfg.valid) return false;
    wizard_.reset();
    strncpy(wizard_.ssid, cfg.ssid, sizeof(wizard_.ssid) - 1);
    strncpy(wizard_.password, cfg.password, sizeof(wizard_.password) - 1);
    wizard_.security = static_cast<hal::WifiSecurity>(cfg.security);
    wizard_.useDhcp = cfg.useDhcp;
    if (!cfg.useDhcp) {
        formatIpAddress(cfg.staticIp, wizard_.staticIp, sizeof(wizard_.staticIp));
        formatIpAddress(cfg.gateway, wizard_.gateway, sizeof(wizard_.gateway));
        formatIpAddress(cfg.netmask, wizard_.netmask, sizeof(wizard_.netmask));
    }
    return true;
}

/**
 * \brief Erases every key of an NVS namespace. From ESP-IDF 6.0 on the erased
 *        values are overwritten in flash too; before, they stay readable there
 *        until NVS reclaims the page.
 * \return `true` if the namespace is empty afterwards.
 */
static bool eraseNamespace(const char* ns) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_erase_all(nvs);
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
        if (err == ESP_OK) err = nvs_purge_all(nvs);
#endif
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        LOG_E(TAG, "Erasing NVS namespace %s failed (%d)", ns, err);
    }
    return err == ESP_OK;
}

/**
 * \brief Erases the saved network in NVS, the copy of the WiFi driver
 *        included, and in RAM.
 */
bool WifiHandlers::clearConfig() {
    const bool saved = eraseNamespace(NVS_NAMESPACE);
    const bool driver = eraseNamespace(DRIVER_NVS_NAMESPACE);
    wizard_.reset();
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        config_ = {};
        trial_ = {};
        trialStarted_ = false;
    }
    userEnabled_ = false;
    return saved && driver;
}

/**
 * \brief Loads Wi-Fi configuration from NVS.
 * \return void
 */
void WifiHandlers::loadConfig() {
    WifiConfig cfg;
    bool enabled = false;
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t ena = 0;
        nvs_get_u8(nvs, "ena", &ena);
        enabled = (ena != 0);

        size_t len = sizeof(cfg.ssid);
        if (nvs_get_str(nvs, "ssid", cfg.ssid, &len) == ESP_OK && len > 1) {
            len = sizeof(cfg.password);
            nvs_get_str(nvs, "pass", cfg.password, &len);
            nvs_get_u8(nvs, "sec", &cfg.security);

            uint8_t dhcp = 1;
            nvs_get_u8(nvs, "dhcp", &dhcp);
            cfg.useDhcp = (dhcp != 0);

            nvs_get_u32(nvs, "ip", &cfg.staticIp);
            nvs_get_u32(nvs, "gw", &cfg.gateway);
            nvs_get_u32(nvs, "nm", &cfg.netmask);
            cfg.valid = true;
        }
        nvs_close(nvs);
    }

    {
        std::lock_guard<std::mutex> lock(configMutex_);
        config_ = cfg;
    }
    userEnabled_ = enabled;
}

/**
 * \brief Returns a copy of the stored configuration.
 */
WifiConfig WifiHandlers::config() const {
    std::lock_guard<std::mutex> lock(configMutex_);
    return config_;
}

/**
 * \brief Returns the wizard state as a configuration.
 */
WifiConfig WifiHandlers::wizardConfig() const {
    WifiConfig cfg;
    std::memcpy(cfg.ssid, wizard_.ssid, sizeof(cfg.ssid));
    std::memcpy(cfg.password, wizard_.password, sizeof(cfg.password));
    cfg.security = static_cast<uint8_t>(wizard_.security);
    cfg.useDhcp = wizard_.useDhcp;
    if (!wizard_.useDhcp) {
        cfg.staticIp = parseIpAddress(wizard_.staticIp);
        cfg.gateway = parseIpAddress(wizard_.gateway);
        cfg.netmask = parseIpAddress(wizard_.netmask);
    }
    cfg.valid = cfg.ssid[0] != '\0';
    return cfg;
}

/**
 * \brief Writes a configuration to NVS and makes it the stored one.
 * \return `true` if every value was written.
 */
bool WifiHandlers::persistConfig(const WifiConfig& cfg) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, "ssid", cfg.ssid);
        if (err == ESP_OK) err = nvs_set_str(nvs, "pass", cfg.password);
        if (err == ESP_OK) err = nvs_set_u8(nvs, "sec", cfg.security);
        if (err == ESP_OK) err = nvs_set_u8(nvs, "dhcp", cfg.useDhcp ? 1 : 0);
        if (err == ESP_OK && !cfg.useDhcp) {
            err = nvs_set_u32(nvs, "ip", cfg.staticIp);
            if (err == ESP_OK) err = nvs_set_u32(nvs, "gw", cfg.gateway);
            if (err == ESP_OK) err = nvs_set_u32(nvs, "nm", cfg.netmask);
        }
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        LOG_E(TAG, "Saving the network failed (%d)", err);
        return false;
    }
    std::lock_guard<std::mutex> lock(configMutex_);
    config_ = cfg;
    return true;
}

/**
 * \brief Saves current wizard Wi-Fi configuration to NVS.
 * \return void
 */
void WifiHandlers::saveConfig() {
    if (!persistConfig(wizardConfig())) return;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        trial_ = {};
        trialStarted_ = false;
    }
    configChanged_ = true;
}

/**
 * \brief Returns a copy of the configuration on trial, else of the stored one.
 */
WifiConfig WifiHandlers::activeConfig() const {
    std::lock_guard<std::mutex> lock(configMutex_);
    return trial_.valid ? trial_ : config_;
}

/**
 * \brief Puts the wizard configuration on trial for the next connect.
 */
void WifiHandlers::tryConfig() {
    const WifiConfig cfg = wizardConfig();
    std::lock_guard<std::mutex> lock(configMutex_);
    trial_ = cfg;
    trialStarted_ = false;
    configChanged_ = true;
}

/**
 * \brief Ends the trial once the attempt made with it has ended: saves the
 *        configuration or drops it together with the intent.
 */
void WifiHandlers::settleTrial() {
    if (!trialStarted_) return;
    std::lock_guard<std::mutex> start(startMutex_);
    auto* wifi = hal::getWifiControllerInstance();
    const hal::WifiState state = wifi->getWifiState();
    if (state == hal::WifiState::CONNECTING || state == hal::WifiState::CONNECTED) return;

    WifiConfig cfg;
    bool save = state == hal::WifiState::GOT_IP;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        if (!trialStarted_.exchange(false)) return;
        cfg = trial_;
        trial_ = {};
        if (!config_.valid && wifi->getLastFailure() != hal::WifiFailure::AUTH) save = true;
    }
    if (save) {
        persistConfig(cfg);
    } else {
        persistUserIntent(false);
    }
}

/**
 * \brief Returns whether Wi-Fi is currently connected.
 * \return `true` if station is connected.
 */
bool WifiHandlers::isConnected() const {
    auto* wifi = hal::getWifiControllerInstance();
    return wifi && wifi->isConnected();
}

/**
 * \brief Turns the radio on and starts connecting with the active
 *        configuration; does not wait for the result.
 * \return `true` if a connection is up or being made.
 */
bool WifiHandlers::startConnect() {
    std::lock_guard<std::mutex> start(startMutex_);
    lastFailure_ = hal::WifiFailure::NONE;
    const WifiConfig cfg = activeConfig();
    if (!cfg.valid) {
        lastError_ = "No config";
        return false;
    }

    auto* wifi = hal::getWifiControllerInstance();
    if (!wifi) {
        lastError_ = "No WiFi HW";
        return false;
    }

    if (!wifi->isEnabled() && !wifi->enable(hal::WifiMode::STA)) {
        lastError_ = "WiFi init failed";
        return false;
    }

    if (configChanged_.exchange(false)) {
        wifi->disconnect();
        std::lock_guard<std::mutex> lock(configMutex_);
        trialStarted_ = trial_.valid;
    }

    if (!wifi->connect(cfg.station(), getConnectTimeoutMs())) {
        noteFailure();
        return false;
    }
    return true;
}

/**
 * \brief Sets the last error from the controller's failure reason.
 */
void WifiHandlers::noteFailure() {
    auto* wifi = hal::getWifiControllerInstance();
    lastFailure_ = wifi ? wifi->getLastFailure() : hal::WifiFailure::OTHER;
    switch (lastFailure_) {
        case hal::WifiFailure::NO_AP:   lastError_ = "Network not found"; break;
        case hal::WifiFailure::AUTH:    lastError_ = "Auth failed"; break;
        case hal::WifiFailure::TIMEOUT: lastError_ = "Timeout"; break;
        default:                        lastError_ = "Connect failed"; break;
    }
}

/**
 * \brief Turns the radio off when the last connection attempt failed.
 */
void WifiHandlers::stopAfterFailure() {
    auto* wifi = hal::getWifiControllerInstance();
    if (wifi && wifi->isEnabled() &&
        wifi->getWifiState() == hal::WifiState::CONNECTION_FAILED) {
        wifi->disable();
    }
}

/**
 * \brief Connects to Wi-Fi using the active configuration and waits for the result.
 * \param maxWaitMs Longest wait in milliseconds, 0 for no extra limit.
 * \param showProgress Shows the "Connecting" toast meanwhile.
 * \return `true` on successful connection.
 */
bool WifiHandlers::connect(uint32_t maxWaitMs, bool showProgress) {
    if (!startConnect()) {
        settleTrial();
        stopAfterFailure();
        return false;
    }

    if (showProgress) {
        char toastMsg[96];
        std::snprintf(toastMsg, sizeof(toastMsg), "%s\n%s",
                      cdc::ui::tr("core.wifi_connecting"), activeConfig().ssid);
        showToastTask(toastMsg, 0);
    }

    auto* wifi = hal::getWifiControllerInstance();
    uint32_t waitMs = getConnectTimeoutMs() + WIFI_CONNECT_RESULT_MARGIN_MS;
    if (maxWaitMs != 0 && maxWaitMs < waitMs) waitMs = maxWaitMs;
    bool connected = wifi->waitForConnection(waitMs);

    if (showProgress) {
        hideToast();
        ViewStack::instance().render();
    }

    if (!connected) {
        noteFailure();
        settleTrial();
        stopAfterFailure();
        return false;
    }

    settleTrial();
    lastError_ = nullptr;
    return true;
}

/**
 * \brief Ends the connection and turns the radio off.
 * \return void
 */
void WifiHandlers::disconnect() {
    auto* wifi = hal::getWifiControllerInstance();
    if (wifi && wifi->isEnabled()) {
        wifi->disable();
    }
}

/**
 * \brief Synchronizes system time via NTP: one SNTP run, stopped again once
 *        a time was accepted or \ref NTP_SYNC_TIMEOUT_MS has passed.
 * \return `true` if a received time was accepted.
 */
bool WifiHandlers::syncNtp(bool disconnectAfter) {
    auto* wifi = hal::getWifiControllerInstance();
    if (!wifi) {
        lastError_ = "No WiFi HW";
        return false;
    }

    // Track if we established the connection ourselves
    bool weConnected = false;

    // If not connected, try to connect using saved config
    if (!wifi->isConnected()) {
        if (!connect()) {
            return false;
        }
        weConnected = true;
    }

    const bool synced = queryNtp();

    // Only tear down if we opened the connection AND the caller asked us to
    if (weConnected && disconnectAfter) {
        maybeRelease();
    }
    return synced;
}

/**
 * \brief One SNTP run on the active connection, stopped again once a time
 *        was accepted or \ref NTP_SYNC_TIMEOUT_MS has passed. A call during
 *        another task's run waits for it and returns its result.
 * \return `true` if a received time was accepted.
 */
bool WifiHandlers::queryNtp() {
    auto* wifi = hal::getWifiControllerInstance();
    if (!wifi || !wifi->isConnected()) {
        lastError_ = "WiFi not connected";
        return false;
    }

    std::unique_lock<std::mutex> lock(ntpMutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        lock.lock();
        return ntpLastSynced_;
    }

    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    for (uint8_t i = 0; i < sizeof(NTP_SERVERS) / sizeof(NTP_SERVERS[0]); ++i) {
        esp_sntp_setservername(i, NTP_SERVERS[i]);
    }
    sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
    s_ntpRejected = false;
    esp_sntp_init();

    const int64_t startMs = esp_timer_get_time() / 1000;
    bool synced = false;
    while (!synced && !s_ntpRejected && esp_timer_get_time() / 1000 - startMs < NTP_SYNC_TIMEOUT_MS) {
        synced = esp_sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED;
        if (!synced) vTaskDelay(pdMS_TO_TICKS(NTP_POLL_INTERVAL_MS));
    }
    esp_sntp_stop();
    ntpLastSynced_ = synced;

    if (synced) {
        lastError_ = nullptr;
        return true;
    }

    lastError_ = s_ntpRejected ? "NTP time rejected" : "NTP timeout";
    return false;
}

/**
 * \brief Ensures WiFi is connected; runs NTP sync only when the time is unset.
 *
 * Connection stays open after return. The caller must call \ref disconnect()
 * when done. Triggers an NTP sync that reuses the connection (no tear-down).
 *
 * \param maxWaitMs Longest wait for a new connection, 0 for no extra limit.
 * \param showProgress As in \ref connect.
 * \return `true` on a usable connection.
 */
bool WifiHandlers::ensureConnected(uint32_t maxWaitMs, bool showProgress) {
    auto* wifi = hal::getWifiControllerInstance();
    if (!wifi) {
        lastError_ = "No WiFi HW";
        return false;
    }

    auto syncTimeIfNeeded = [this]() {
        auto* rtc = hal::getRtcInstance();
        if (!rtc || !rtc->isTimeSet()) {
            syncNtp(/*disconnectAfter=*/false);  // best-effort, ignore result
        }
    };

    if (wifi->isConnected()) {
        syncTimeIfNeeded();
        return true;
    }
    if (!activeConfig().valid) {
        loadConfig();
    }
    if (!activeConfig().valid) {
        lastError_ = "No WLAN configured";
        return false;
    }
    if (!connect(maxWaitMs, showProgress)) {
        return false;
    }
    syncTimeIfNeeded();
    return true;
}

/**
 * \brief Persists the user/system WiFi intent flag (NVS key "ena").
 */
void WifiHandlers::persistUserEnabled(bool enabled) {
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) != ESP_OK) return;
    nvs_set_u8(nvs, "ena", enabled ? 1 : 0);
    nvs_commit(nvs);
    nvs_close(nvs);
}

/**
 * \brief Tears WiFi down when no holder remains and intent is off. The caller
 *        holds intentMutex_.
 */
void WifiHandlers::releaseIfUnused() {
    if (!userEnabled_ && holdCount_.load() <= 0) {
        disconnect();
    }
}

/**
 * \brief Tears WiFi down only when no holder remains and intent is off.
 */
void WifiHandlers::maybeRelease() {
    std::lock_guard<std::mutex> lock(intentMutex_);
    releaseIfUnused();
}

/**
 * \brief Removes one hold; a count of zero stays zero.
 */
void WifiHandlers::dropHold() {
    int held = holdCount_.load();
    while (held > 0 && !holdCount_.compare_exchange_weak(held, held - 1)) {
    }
}

/**
 * \brief Applies and persists the user/system WiFi intent.
 */
bool WifiHandlers::setUserEnabled(bool enabled, ConnectResultFn onResult) {
    std::lock_guard<std::mutex> lock(intentMutex_);
    userEnabled_ = enabled;
    persistUserEnabled(enabled);
    pendingResult_ = nullptr;

    if (enabled) {
        if (!activeConfig().valid) loadConfig();
        if (!activeConfig().valid) {
            lastError_ = "No WLAN configured";
            return false;
        }
        if (!startConnect()) {
            settleTrial();
            stopAfterFailure();
            return false;
        }
        pendingResult_ = onResult;
        return true;
    }

    releaseIfUnused();
    return true;
}

/**
 * \brief Acquires a plugin/host hold and ensures WiFi is connected.
 */
bool WifiHandlers::acquire(uint32_t maxWaitMs, bool mayShowUi) {
    if (!activeConfig().valid && !isConnected()) {
        lastError_ = "No WLAN configured";
        if (mayShowUi) setupRequested_ = true;
        return false;
    }
    ++holdCount_;
    if (ensureConnected(maxWaitMs, mayShowUi)) return true;
    dropHold();
    return false;
}

/**
 * \brief Acquires a plugin/host hold on the radio alone.
 */
bool WifiHandlers::acquireRadio() {
    ++holdCount_;
    auto* wifi = hal::getWifiControllerInstance();
    if (!wifi) {
        lastError_ = "No WiFi HW";
    } else if (wifi->isEnabled() || wifi->enable(hal::WifiMode::STA)) {
        return true;
    } else {
        lastError_ = "WiFi start failed";
    }
    dropHold();
    return false;
}

/**
 * \brief Releases a plugin/host hold and tears WiFi down if appropriate.
 */
void WifiHandlers::release() {
    dropHold();
    maybeRelease();
}

/**
 * \brief Starts reconnecting at boot if WiFi intent was persisted as enabled.
 */
void WifiHandlers::loadOnBoot() {
    loadConfig();
    userEnabled_ = false;
}

/**
 * \brief Turns the radio off after a failed attempt and reports the end of a
 *        started connection.
 */
void WifiHandlers::poll() {
    auto* wifi = hal::getWifiControllerInstance();
    if (!wifi) return;

    const hal::WifiState state = wifi->getWifiState();
    if (state == hal::WifiState::CONNECTING || state == hal::WifiState::CONNECTED) return;

    const bool connected = state == hal::WifiState::GOT_IP;
    if (pendingResult_) {
        if (connected) {
            lastError_ = nullptr;
        } else {
            noteFailure();
        }
    }
    settleTrial();
    stopAfterFailure();
    if (ConnectResultFn done = pendingResult_) {
        pendingResult_ = nullptr;
        done(connected);
    }
}

} // namespace cdc::ui

/**
 * \brief Applies a time received over SNTP. Replaces the weak handler of
 *        ESP-IDF: the time goes through `IRtc::setTimestamp`, which refuses a
 *        time before the firmware build date, and the sync only completes when
 *        it was accepted. SNTP is not authenticated, so a clock that is set
 *        moves by at most \ref NTP_MAX_STEP_S; the user sets it by hand for a
 *        larger step. Runs on the lwIP task.
 */
extern "C" void sntp_sync_time(struct timeval* tv) {
    auto* rtc = cdc::hal::getRtcInstance();
    const bool stepOk = rtc && (!rtc->isTimeSet() || std::llabs(static_cast<int64_t>(tv->tv_sec) -
                                                              rtc->getTimestamp()) <= cdc::ui::NTP_MAX_STEP_S);
    if (rtc && !stepOk) LOG_W(cdc::ui::TAG, "NTP time refused: too far from the clock");
    if (stepOk && rtc->setTimestamp(tv->tv_sec)) {
        sntp_set_sync_status(SNTP_SYNC_STATUS_COMPLETED);
    } else {
        cdc::ui::s_ntpRejected = true;
    }
}
