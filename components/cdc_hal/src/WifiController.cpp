/**
 * ESP32 WiFi Controller Implementation
 * Full WiFi stack management with station and AP modes
 */

#include "cdc_hal/IWifiController.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_hal/WifiScanTable.h"
#include "cdc_hal/WifiStateMachine.h"
#include "cdc_hal/hw_config.h"
#include "cdc_core/Raii.h"
#include "cdc_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_attr.h"
#include "lwip/ip4_addr.h"
#include "mbedtls/platform_util.h"
#include <atomic>
#include <cstring>

static const char* TAG = "WiFi-Ctrl";

/** \brief Event-group bits: connection state changed, station link went down. */
#define WIFI_STATE_CHANGED_BIT BIT0
#define WIFI_LINK_DOWN_BIT     BIT1

namespace cdc::hal {

/** \brief Period of the state machine tick (attempt deadlines, reconnect delays). */
static constexpr uint64_t MACHINE_TICK_PERIOD_US = 250 * 1000;

/** \brief Longest wait for the driver to report a requested link drop. */
static constexpr uint32_t LINK_DROP_WAIT_MS = 1000;

/** \brief Storage of the scan tables, valid while `scanComplete_` is set. */
EXT_RAM_BSS_ATTR static WifiScanResult s_scanAps[IWifiController::MAX_SCAN_RESULTS];
EXT_RAM_BSS_ATTR static WifiScanResult s_scanNetworks[IWifiController::MAX_SCAN_NETWORKS];

/** \brief Driver events handled by the controller, one registration each. */
struct HandledEvent {
    esp_event_base_t base;
    int32_t id;
};

static const HandledEvent HANDLED_EVENTS[] = {
    {WIFI_EVENT, WIFI_EVENT_STA_CONNECTED},
    {WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED},
    {WIFI_EVENT, WIFI_EVENT_SCAN_DONE},
    {WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED},
    {WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED},
    {WIFI_EVENT, WIFI_EVENT_FTM_REPORT},
    {IP_EVENT, IP_EVENT_STA_GOT_IP},
    {IP_EVENT, IP_EVENT_STA_LOST_IP},
};
static constexpr size_t HANDLED_EVENT_COUNT = sizeof(HANDLED_EVENTS) / sizeof(HANDLED_EVENTS[0]);

/** \brief Beacon interval of the FTM responder AP in time units (1 TU = 1024 us). */
static constexpr uint16_t FTM_RESPONDER_BEACON_TU = 1000;

/** \brief Stations the FTM responder AP admits; FTM itself needs no association. */
static constexpr uint8_t FTM_RESPONDER_MAX_STATIONS = 1;

/** \brief Channels the FTM responder picks from when no station link fixes the channel. */
static constexpr uint8_t FTM_RESPONDER_CHANNELS[] = {1, 6, 11};

/** \brief Most measurement frames read from one FTM report (largest frm_count). */
static constexpr uint8_t FTM_MAX_REPORT_ENTRIES = 64;

/** \brief Requested period between FTM bursts in 100 ms units (driver default). */
static constexpr uint16_t FTM_BURST_PERIOD = 2;

/** \brief Locally administered, unicast bits of the first MAC byte. */
static constexpr uint8_t MAC_LOCAL_BIT = 0x02;
static constexpr uint8_t MAC_UNICAST_MASK = 0xFC;

/** \brief Measurement frames of the last FTM report; written on the event task only. */
EXT_RAM_BSS_ATTR static wifi_ftm_report_entry_t s_ftmEntries[FTM_MAX_REPORT_ENTRIES];

/** \brief Current time in milliseconds since boot. */
static uint32_t nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

/**
 * \brief Logs a failed driver call.
 * \return `true` if `err` is `ESP_OK`.
 */
static bool espOk(const char* what, esp_err_t err) {
    if (err == ESP_OK) return true;
    LOG_E(TAG, "%s failed: %s", what, esp_err_to_name(err));
    return false;
}

/** \brief Maps a security type to the driver's auth-mode threshold. */
static wifi_auth_mode_t authModeFor(WifiSecurity security) {
    switch (security) {
        case WifiSecurity::OPEN:            return WIFI_AUTH_OPEN;
        case WifiSecurity::WEP:             return WIFI_AUTH_WEP;
        case WifiSecurity::WPA_PSK:         return WIFI_AUTH_WPA_PSK;
        case WifiSecurity::WPA2_PSK:        return WIFI_AUTH_WPA2_PSK;
        case WifiSecurity::WPA3_PSK:        return WIFI_AUTH_WPA3_PSK;
        case WifiSecurity::WPA2_ENTERPRISE: return WIFI_AUTH_WPA2_ENTERPRISE;
        // Mixed and transition networks all offer WPA2, the threshold for them.
        case WifiSecurity::WPA_WPA2_PSK:    return WIFI_AUTH_WPA2_PSK;
        case WifiSecurity::WPA2_WPA3_PSK:   return WIFI_AUTH_WPA2_PSK;
        case WifiSecurity::WAPI_PSK:        return WIFI_AUTH_WAPI_PSK;
        case WifiSecurity::OWE:             return WIFI_AUTH_OWE;
        case WifiSecurity::WPA_ENTERPRISE:  return WIFI_AUTH_WPA_ENTERPRISE;
        case WifiSecurity::WPA3_ENTERPRISE: return WIFI_AUTH_WPA3_ENTERPRISE;
        case WifiSecurity::WPA2_WPA3_ENTERPRISE: return WIFI_AUTH_WPA2_ENTERPRISE;
        case WifiSecurity::DPP:             return WIFI_AUTH_DPP;
    }
    return WIFI_AUTH_WPA2_PSK;
}

/** \brief Maps the driver's auth mode of a scanned network to its security type. */
static WifiSecurity securityOf(wifi_auth_mode_t mode) {
    switch (mode) {
        case WIFI_AUTH_OPEN:                    return WifiSecurity::OPEN;
        case WIFI_AUTH_WEP:                     return WifiSecurity::WEP;
        case WIFI_AUTH_WPA_PSK:                 return WifiSecurity::WPA_PSK;
        case WIFI_AUTH_WPA2_PSK:                return WifiSecurity::WPA2_PSK;
        case WIFI_AUTH_WPA_WPA2_PSK:            return WifiSecurity::WPA_WPA2_PSK;
        case WIFI_AUTH_WPA2_ENTERPRISE:         return WifiSecurity::WPA2_ENTERPRISE;
        case WIFI_AUTH_WPA3_PSK:
        case WIFI_AUTH_WPA3_EXT_PSK:
        case WIFI_AUTH_WPA3_EXT_PSK_MIXED_MODE: return WifiSecurity::WPA3_PSK;
        case WIFI_AUTH_WPA2_WPA3_PSK:           return WifiSecurity::WPA2_WPA3_PSK;
        case WIFI_AUTH_WAPI_PSK:                return WifiSecurity::WAPI_PSK;
        case WIFI_AUTH_OWE:                     return WifiSecurity::OWE;
        case WIFI_AUTH_WPA3_ENT_192:
        case WIFI_AUTH_WPA3_ENTERPRISE:         return WifiSecurity::WPA3_ENTERPRISE;
        case WIFI_AUTH_WPA2_WPA3_ENTERPRISE:    return WifiSecurity::WPA2_WPA3_ENTERPRISE;
        case WIFI_AUTH_WPA_ENTERPRISE:          return WifiSecurity::WPA_ENTERPRISE;
        case WIFI_AUTH_DPP:                     return WifiSecurity::DPP;
        case WIFI_AUTH_MAX:                     break;
    }
    return WifiSecurity::WPA2_PSK;
}

/** \brief Maps a driver disconnect reason to a failure class. */
static WifiFailure failureFor(uint16_t reason) {
    switch (reason) {
        case WIFI_REASON_NO_AP_FOUND:
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return WifiFailure::NO_AP;
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_MIC_FAILURE:
        case WIFI_REASON_802_1X_AUTH_FAILED:
            return WifiFailure::AUTH;
        default:
            return WifiFailure::OTHER;
    }
}

/**
 * WifiLink on the ESP-IDF station driver and its esp_netif.
 */
class EspWifiLink : public WifiLink {
public:
    explicit EspWifiLink(esp_netif_t* const& netif) : netif_(netif) {}

    bool setStation(const char* ssid, const char* password, WifiSecurity threshold) override {
        wifi_config_t config = {};
        memcpy(config.sta.ssid, ssid, strnlen(ssid, sizeof(config.sta.ssid)));
        memcpy(config.sta.password, password, strnlen(password, sizeof(config.sta.password)));
        config.sta.threshold.authmode = authModeFor(threshold);
        config.sta.owe_enabled = threshold == WifiSecurity::OWE;
        return espOk("esp_wifi_set_config", esp_wifi_set_config(WIFI_IF_STA, &config));
    }

    bool useDhcp() override {
        const esp_err_t err = esp_netif_dhcpc_start(netif_);
        return err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED || espOk("esp_netif_dhcpc_start", err);
    }

    bool useStaticIp(uint32_t ip, uint32_t gateway, uint32_t netmask, uint32_t dns) override {
        const esp_err_t err = esp_netif_dhcpc_stop(netif_);
        if (err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED && !espOk("esp_netif_dhcpc_stop", err)) {
            return false;
        }
        esp_netif_ip_info_t info = {};
        info.ip.addr = esp_netif_htonl(ip);
        info.gw.addr = esp_netif_htonl(gateway);
        info.netmask.addr = esp_netif_htonl(netmask);
        if (!espOk("esp_netif_set_ip_info", esp_netif_set_ip_info(netif_, &info))) {
            return false;
        }
        esp_netif_dns_info_t dnsInfo = {};
        dnsInfo.ip.type = ESP_IPADDR_TYPE_V4;
        dnsInfo.ip.u_addr.ip4.addr = esp_netif_htonl(dns);
        return espOk("esp_netif_set_dns_info",
                     esp_netif_set_dns_info(netif_, ESP_NETIF_DNS_MAIN, &dnsInfo));
    }

    bool connect() override {
        return espOk("esp_wifi_connect", esp_wifi_connect());
    }

    void disconnect() override {
        espOk("esp_wifi_disconnect", esp_wifi_disconnect());
    }

private:
    esp_netif_t* const& netif_;
};

/**
 * ESP32 WiFi Controller Implementation
 *
 * enable(), disable(), connect() and disconnect() run under one recursive
 * lifecycle mutex. The connection state lives in a WifiStateMachine guarded
 * by its own mutex, fed by driver events and a periodic tick.
 */
class WifiController : public IWifiController {
public:
    WifiController() = default;

    // IService implementation
    bool init() override;
    bool start() override;
    void stop() override;
    core::ServiceState getState() const override { return state_; }
    const char* getName() const override { return "wifi"; }

    // IWifiController implementation
    bool enable(WifiMode mode = WifiMode::STA) override;
    void disable() override;
    bool isEnabled() const override { return enabled_; }
    WifiMode getMode() const override { return currentMode_; }
    WifiState getWifiState() const override;

    bool connect(const WifiStaConfig& config, uint32_t timeoutMs) override;
    bool waitForConnection(uint32_t timeoutMs) override;
    WifiFailure getLastFailure() const override;
    void disconnect() override;
    bool isConnected() const override { return getWifiState() == WifiState::GOT_IP; }
    const char* getCurrentSsid() const override { return currentSsid_; }
    bool getIpAddress(char* ip, size_t len) const override;
    bool getMacAddress(uint8_t* mac) const override;
    int8_t getRssi() const override;

    bool startScan(uint8_t channel) override;
    bool isScanComplete() const override;
    uint8_t getScanResults(WifiScanResult* results, uint8_t maxResults) override;
    uint8_t getScanNetworks(WifiScanResult* results, uint8_t maxResults) override;

    const WifiApConfig* getApConfig() const override;
    uint8_t getConnectedStations() const override;

    bool startFtmResponder(const char* ssid, uint8_t* bssidOut, uint8_t& channelOut) override;
    void stopFtmResponder() override;
    bool isFtmResponderActive() const override { return ftmResponder_; }
    bool startFtm(const uint8_t* bssid, uint8_t channel, uint8_t frames) override;
    FtmResult getFtmResult() const override;

    // Event handlers (called from WiFi event callbacks and the tick timer)
    void onWifiEvent(int32_t eventId, void* eventData);
    void onIpEvent(int32_t eventId, void* eventData);
    void onTick();

private:
    bool initNetif();
    void deinitNetif();
    bool registerEvents();
    void unregisterEvents(size_t count);
    void teardown();
    void waitForDrop();
    bool startAp();
    void storeScanResults();
    void restoreApAfterScan();
    void setFtmResult(const FtmResult& result);
    void storeFtmReport(const wifi_event_ftm_report_t& event);

    /** \brief Runs `step` on the state machine under its mutex, then wakes waiters. */
    template <typename Step>
    void withMachine(Step&& step) {
        {
            core::MutexGuard guard(machineMutex_);
            step();
        }
        xEventGroupSetBits(eventGroup_, WIFI_STATE_CHANGED_BIT);
    }

    core::ServiceState state_ = core::ServiceState::UNINITIALIZED;
    bool enabled_ = false;
    WifiMode currentMode_ = WifiMode::OFF;

    // Network interfaces
    esp_netif_t* staNetif_ = nullptr;
    esp_netif_t* apNetif_ = nullptr;

    // Connection state
    EspWifiLink link_{staNetif_};
    WifiStateMachine machine_{link_};
    SemaphoreHandle_t lifecycleMutex_ = nullptr;
    SemaphoreHandle_t machineMutex_ = nullptr;
    esp_timer_handle_t tickTimer_ = nullptr;

    // Event handling
    EventGroupHandle_t eventGroup_ = nullptr;

    // Soft-AP settings while an AP mode is enabled
    WifiApConfig apConfig_;

    // FTM responder: the soft-AP uses responderSsid_ and responderChannel_
    // while ftmResponder_ is set. responderStartedWifi_: WiFi was off before
    // the responder; responderAddedAp_: the responder turned STA into STA_AP.
    bool ftmResponder_ = false;
    bool responderStartedWifi_ = false;
    bool responderAddedAp_ = false;
    char responderSsid_[33] = {0};
    uint8_t responderChannel_ = 0;

    // Outcome of the last FTM initiator session, guarded by ftmLock_
    FtmResult ftmResult_;
    mutable portMUX_TYPE ftmLock_ = portMUX_INITIALIZER_UNLOCKED;

    // Connection info
    char currentSsid_[33] = {0};
    esp_ip4_addr_t currentIp_ = {0};

    // Scan state: the tables hold the last scan once
    // `scanComplete_` is set; `scanRestoresAp_` while the driver runs in AP+STA
    // for a scan started in AP mode
    std::atomic<bool> scanComplete_{false};
    std::atomic<bool> scanRestoresAp_{false};
    WifiScanTable scanAps_{s_scanAps, MAX_SCAN_RESULTS, false};
    WifiScanTable scanNetworks_{s_scanNetworks, MAX_SCAN_NETWORKS, true};

    // Singleton for event callbacks (public for static event handlers)
public:
    static WifiController* instance_;
};

WifiController* WifiController::instance_ = nullptr;

/**
 * \brief ESP-IDF event bridge to controller instance.
 * \param arg Optional callback context (unused).
 * \param eventBase `WIFI_EVENT` or `IP_EVENT`.
 * \param eventId Event id.
 * \param eventData Event payload.
 */
static void eventBridge(void* arg, esp_event_base_t eventBase,
                        int32_t eventId, void* eventData) {
    (void)arg;
    if (!WifiController::instance_) return;
    if (eventBase == WIFI_EVENT) {
        WifiController::instance_->onWifiEvent(eventId, eventData);
    } else {
        WifiController::instance_->onIpEvent(eventId, eventData);
    }
}

/** \brief Tick timer bridge to controller instance. */
static void tickBridge(void* arg) {
    (void)arg;
    if (WifiController::instance_) {
        WifiController::instance_->onTick();
    }
}

/**
 * \brief Initializes controller resources, locks, tick timer and event group.
 * \return `true` on successful initialization.
 */
bool WifiController::init() {
    if (state_ != core::ServiceState::UNINITIALIZED) {
        return state_ == core::ServiceState::INITIALIZED ||
               state_ == core::ServiceState::STARTED;
    }

    instance_ = this;

    eventGroup_ = xEventGroupCreate();
    lifecycleMutex_ = xSemaphoreCreateRecursiveMutex();
    machineMutex_ = xSemaphoreCreateMutex();
    if (!eventGroup_ || !lifecycleMutex_ || !machineMutex_) {
        LOG_E(TAG, "Failed to create event group or locks");
        state_ = core::ServiceState::ERROR;
        return false;
    }

    esp_timer_create_args_t timerArgs = {};
    timerArgs.callback = &tickBridge;
    timerArgs.dispatch_method = ESP_TIMER_TASK;
    timerArgs.name = "wifi_sm";
    if (!espOk("esp_timer_create", esp_timer_create(&timerArgs, &tickTimer_))) {
        state_ = core::ServiceState::ERROR;
        return false;
    }

    state_ = core::ServiceState::INITIALIZED;
    LOG_I(TAG, "WiFi controller initialized");
    return true;
}

/**
 * \brief Starts Wi-Fi controller service state.
 * \return `true` if service is started after the call.
 */
bool WifiController::start() {
    if (state_ == core::ServiceState::INITIALIZED ||
        state_ == core::ServiceState::STOPPED) {
        state_ = core::ServiceState::STARTED;
        return true;
    }
    return state_ == core::ServiceState::STARTED;
}

/**
 * \brief Stops Wi-Fi controller and disables active Wi-Fi stack.
 */
void WifiController::stop() {
    if (state_ == core::ServiceState::STARTED) {
        if (enabled_) {
            disable();
        }
        state_ = core::ServiceState::STOPPED;
    }
}

/**
 * \brief Initializes network stack and default event loop.
 * \return `true` on success.
 */
bool WifiController::initNetif() {
    // Initialize TCP/IP stack (once)
    static bool tcpipInitialized = false;
    if (!tcpipInitialized) {
        esp_err_t ret = esp_netif_init();
        if (ret != ESP_OK) {
            LOG_E(TAG, "esp_netif_init failed: %s", esp_err_to_name(ret));
            return false;
        }

        ret = esp_event_loop_create_default();
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            // ESP_ERR_INVALID_STATE means already created, which is fine
            LOG_E(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(ret));
            return false;
        }

        tcpipInitialized = true;
    }

    return true;
}

/**
 * \brief Destroys created STA/AP network interfaces.
 */
void WifiController::deinitNetif() {
    if (staNetif_) {
        esp_netif_destroy(staNetif_);
        staNetif_ = nullptr;
    }
    if (apNetif_) {
        esp_netif_destroy(apNetif_);
        apNetif_ = nullptr;
    }
}

/**
 * \brief Registers the handler for each handled event. The default netif
 *        handlers are registered first, so they run before this one.
 * \return `true` if every registration succeeded.
 */
bool WifiController::registerEvents() {
    for (size_t i = 0; i < HANDLED_EVENT_COUNT; ++i) {
        if (!espOk("esp_event_handler_register",
                   esp_event_handler_register(HANDLED_EVENTS[i].base, HANDLED_EVENTS[i].id,
                                              &eventBridge, nullptr))) {
            unregisterEvents(i);
            return false;
        }
    }
    return true;
}

/**
 * \brief Unregisters the first `count` handled events.
 */
void WifiController::unregisterEvents(size_t count) {
    for (size_t i = 0; i < count; ++i) {
        espOk("esp_event_handler_unregister",
              esp_event_handler_unregister(HANDLED_EVENTS[i].base, HANDLED_EVENTS[i].id,
                                           &eventBridge));
    }
}

/**
 * \brief Restart hook: ends the connection and stops the driver through
 *        disable() before the driver's own shutdown handler runs.
 */
static void wifiShutdownHandler() {
    if (auto* wifi = getWifiControllerInstance()) {
        wifi->disable();
    }
}

/**
 * \brief Stops and deinitializes the driver and resets runtime state.
 */
void WifiController::teardown() {
    esp_unregister_shutdown_handler(wifiShutdownHandler);
    const esp_err_t timerErr = esp_timer_stop(tickTimer_);
    if (timerErr != ESP_ERR_INVALID_STATE) {
        espOk("esp_timer_stop", timerErr);
    }
    espOk("esp_wifi_stop", esp_wifi_stop());
    espOk("esp_wifi_deinit", esp_wifi_deinit());
    unregisterEvents(HANDLED_EVENT_COUNT);
    deinitNetif();

    enabled_ = false;
    currentMode_ = WifiMode::OFF;
    mbedtls_platform_zeroize(apConfig_.password, sizeof(apConfig_.password));
    currentSsid_[0] = '\0';
    currentIp_.addr = 0;
    scanComplete_ = false;
    scanRestoresAp_ = false;
    ftmResponder_ = false;
    responderStartedWifi_ = false;
    responderAddedAp_ = false;
    setFtmResult(FtmResult{});
    withMachine([this] { machine_.reset(); });
}

/**
 * \brief Waits, bounded, until the driver reports a link drop the state
 *        machine requested.
 */
void WifiController::waitForDrop() {
    const TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(LINK_DROP_WAIT_MS);
    for (;;) {
        bool pending = false;
        {
            core::MutexGuard guard(machineMutex_);
            pending = machine_.dropPending();
        }
        if (!pending) return;
        const TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= limit) {
            LOG_W(TAG, "Link drop not reported within %lu ms", (unsigned long)LINK_DROP_WAIT_MS);
            return;
        }
        xEventGroupWaitBits(eventGroup_, WIFI_LINK_DOWN_BIT, pdTRUE, pdFALSE, limit - elapsed);
    }
}

/**
 * \brief Enables Wi-Fi in requested mode and starts driver.
 * \param mode Requested Wi-Fi mode.
 * \return `true` on success.
 */
bool WifiController::enable(WifiMode mode) {
    core::RecursiveMutexGuard guard(lifecycleMutex_);

    if (mode == WifiMode::OFF) {
        disable();
        return true;
    }

    if (enabled_ && currentMode_ == mode) {
        return true;
    }

    if (state_ != core::ServiceState::STARTED) {
        LOG_E(TAG, "Cannot enable - service not started");
        return false;
    }

    // Disable first if changing mode
    if (enabled_) {
        disable();
    }

    if (!initNetif()) {
        return false;
    }

    // Create network interfaces based on mode
    if (mode == WifiMode::STA || mode == WifiMode::STA_AP) {
        staNetif_ = esp_netif_create_default_wifi_sta();
    }
    if (mode == WifiMode::AP || mode == WifiMode::STA_AP) {
        apNetif_ = esp_netif_create_default_wifi_ap();
    }
    const bool staMissing = (mode == WifiMode::STA || mode == WifiMode::STA_AP) && !staNetif_;
    const bool apMissing = (mode == WifiMode::AP || mode == WifiMode::STA_AP) && !apNetif_;
    if (staMissing || apMissing) {
        LOG_E(TAG, "esp_netif_create_default_wifi failed");
        deinitNetif();
        return false;
    }

    // Note: CONFIG_ESP_PHY_ENABLE_USB=y in sdkconfig.cdc_badge_usb
    // causes ESP-IDF to automatically call phy_bbpll_en_usb(true)
    // during PHY initialization, so no manual workaround needed.

    // Initialize WiFi
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t ret = esp_wifi_init(&cfg);
    if (ret != ESP_OK) {
        LOG_E(TAG, "esp_wifi_init failed: %s", esp_err_to_name(ret));
        deinitNetif();
        return false;
    }

    // The driver keeps its configuration in RAM only; the saved network lives
    // in the NVS namespace "wifi" of WifiHandlers.
    if (!espOk("esp_wifi_set_storage", esp_wifi_set_storage(WIFI_STORAGE_RAM)) ||
        !registerEvents()) {
        espOk("esp_wifi_deinit", esp_wifi_deinit());
        deinitNetif();
        return false;
    }

    // Set mode
    wifi_mode_t wifiMode = WIFI_MODE_NULL;
    switch (mode) {
        case WifiMode::STA:    wifiMode = WIFI_MODE_STA; break;
        case WifiMode::AP:     wifiMode = WIFI_MODE_AP; break;
        case WifiMode::STA_AP: wifiMode = WIFI_MODE_APSTA; break;
        default: break;
    }

    const bool ap = mode == WifiMode::AP || mode == WifiMode::STA_AP;
    if (!espOk("esp_wifi_set_mode", esp_wifi_set_mode(wifiMode)) ||
        (ap && !startAp()) ||
        !espOk("esp_wifi_start", esp_wifi_start()) ||
        !espOk("esp_timer_start_periodic",
               esp_timer_start_periodic(tickTimer_, MACHINE_TICK_PERIOD_US))) {
        teardown();
        return false;
    }

    enabled_ = true;
    currentMode_ = mode;
    withMachine([this] { machine_.reset(); });
    // Registered after the driver's default handlers, so it runs before their
    // esp_wifi_stop() (esp_restart() calls the handlers newest first).
    espOk("esp_register_shutdown_handler", esp_register_shutdown_handler(wifiShutdownHandler));

    LOG_I(TAG, "WiFi enabled (mode=%d)", static_cast<int>(mode));
    return true;
}

/**
 * \brief Ends the connection, waits for the link drop, then stops the driver.
 */
void WifiController::disable() {
    core::RecursiveMutexGuard guard(lifecycleMutex_);
    if (!enabled_) {
        return;
    }

    withMachine([this] { machine_.end(); });
    waitForDrop();
    teardown();

    LOG_I(TAG, "WiFi disabled");
}

/**
 * \brief Starts connecting the STA interface to an access point.
 * \param config Station settings.
 * \param timeoutMs Time limit of the attempt.
 * \return `true` if the attempt started or a connection is up.
 */
bool WifiController::connect(const WifiStaConfig& config, uint32_t timeoutMs) {
    core::RecursiveMutexGuard guard(lifecycleMutex_);
    if (!enabled_ || (currentMode_ != WifiMode::STA &&
                      currentMode_ != WifiMode::STA_AP)) {
        LOG_E(TAG, "Cannot connect - WiFi not in STA mode");
        return false;
    }

    waitForDrop();
    bool started = false;
    withMachine([&] { started = machine_.begin(config, nowMs(), timeoutMs); });
    if (started) {
        strncpy(currentSsid_, config.ssid, sizeof(currentSsid_) - 1);
        currentSsid_[sizeof(currentSsid_) - 1] = '\0';
    }
    return started;
}

/**
 * \brief Waits until the current attempt ends.
 * \param timeoutMs Longest wait in milliseconds.
 * \return `true` if an IPv4 address is assigned.
 */
bool WifiController::waitForConnection(uint32_t timeoutMs) {
    const TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(timeoutMs);
    for (;;) {
        xEventGroupClearBits(eventGroup_, WIFI_STATE_CHANGED_BIT);
        const WifiState state = getWifiState();
        if (state == WifiState::GOT_IP) return true;
        if (state != WifiState::CONNECTING && state != WifiState::CONNECTED) return false;
        const TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= limit) return false;
        xEventGroupWaitBits(eventGroup_, WIFI_STATE_CHANGED_BIT, pdTRUE, pdFALSE, limit - elapsed);
    }
}

/**
 * \brief Returns the connection state.
 */
WifiState WifiController::getWifiState() const {
    core::MutexGuard guard(machineMutex_);
    return machine_.state();
}

/**
 * \brief Returns the reason of the last lost link or failed attempt.
 */
WifiFailure WifiController::getLastFailure() const {
    core::MutexGuard guard(machineMutex_);
    return machine_.failure();
}

/**
 * \brief Ends the connection without reconnecting; the radio stays on.
 */
void WifiController::disconnect() {
    core::RecursiveMutexGuard guard(lifecycleMutex_);
    withMachine([this] { machine_.end(); });
    currentSsid_[0] = '\0';
    currentIp_.addr = 0;
}

/**
 * \brief Returns current STA IPv4 address as text.
 * \param ip Output text buffer.
 * \param len Output buffer size.
 * \return `true` if IP address was written.
 */
bool WifiController::getIpAddress(char* ip, size_t len) const {
    if (!ip || len < 16 || currentIp_.addr == 0) {
        return false;
    }

    snprintf(ip, len, IPSTR, IP2STR(&currentIp_));
    return true;
}

/**
 * \brief Reads MAC address of active Wi-Fi interface.
 * \param mac Output 6-byte MAC buffer.
 * \return `true` on success.
 */
bool WifiController::getMacAddress(uint8_t* mac) const {
    if (!mac) return false;

    wifi_mode_t mode;
    esp_wifi_get_mode(&mode);

    wifi_interface_t iface = (mode == WIFI_MODE_AP) ? WIFI_IF_AP : WIFI_IF_STA;
    return esp_wifi_get_mac(iface, mac) == ESP_OK;
}

/**
 * \brief Returns RSSI of current STA connection.
 * \return RSSI in dBm, or `0` if unavailable.
 */
int8_t WifiController::getRssi() const {
    if (getWifiState() != WifiState::GOT_IP) {
        return 0;
    }

    wifi_ap_record_t apInfo;
    if (esp_wifi_sta_get_ap_info(&apInfo) == ESP_OK) {
        return apInfo.rssi;
    }
    return 0;
}

/**
 * \brief Starts an asynchronous scan of one channel, or of all channels for
 *        `channel` 0, in any enabled mode. In AP mode the
 *        driver runs in AP+STA until the scan ends, then returns to AP; the
 *        access point and its settings stay up throughout. A station
 *        association in progress pauses until the scan ends.
 * \return `true` if scan start succeeded.
 */
bool WifiController::startScan(uint8_t channel) {
    core::RecursiveMutexGuard guard(lifecycleMutex_);
    if (!enabled_) {
        LOG_W(TAG, "startScan() - WiFi off");
        return false;
    }

    withMachine([this] { machine_.holdForScan(nowMs()); });
    waitForDrop();

    // The driver scans only with the station interface up.
    const bool addSta = currentMode_ == WifiMode::AP && !scanRestoresAp_;
    if (addSta) {
        if (!espOk("esp_wifi_set_mode", esp_wifi_set_mode(WIFI_MODE_APSTA))) {
            withMachine([this] { machine_.releaseScan(); });
            return false;
        }
        scanRestoresAp_ = true;
    }
    scanComplete_ = false;

    wifi_scan_config_t scanConfig = {};
    scanConfig.show_hidden = true;
    scanConfig.channel = channel;
    if (!espOk("esp_wifi_scan_start", esp_wifi_scan_start(&scanConfig, false))) {
        if (addSta) restoreApAfterScan();
        withMachine([this] { machine_.releaseScan(); });
        return false;
    }
    return true;
}

/**
 * \brief Returns whether the last scan has completed.
 * \return `true` if scan results are ready.
 */
bool WifiController::isScanComplete() const {
    return scanComplete_;
}

/**
 * \brief Copies the results of the last scan into the caller's buffer.
 * \param results Output result array.
 * \param maxResults Maximum writable entries.
 * \return Number of copied scan entries.
 */
uint8_t WifiController::getScanResults(WifiScanResult* results, uint8_t maxResults) {
    return results && scanComplete_ ? scanAps_.copyTo(results, maxResults) : 0;
}

/**
 * \brief Copies the networks of the last scan into the caller's buffer.
 * \param results Output result array.
 * \param maxResults Maximum writable entries.
 * \return Number of copied networks.
 */
uint8_t WifiController::getScanNetworks(WifiScanResult* results, uint8_t maxResults) {
    return results && scanComplete_ ? scanNetworks_.copyTo(results, maxResults) : 0;
}

/**
 * \brief Moves the driver's scan records one by one into the scan tables,
 *        which frees the driver's list; runs on the event task when a scan ends.
 */
void WifiController::storeScanResults() {
    scanAps_.clear();
    scanNetworks_.clear();

    wifi_ap_record_t record = {};
    esp_err_t err = ESP_OK;
    while ((err = esp_wifi_scan_get_ap_record(&record)) == ESP_OK) {
        WifiScanResult result = {};
        strncpy(result.ssid, reinterpret_cast<const char*>(record.ssid), sizeof(result.ssid) - 1);
        memcpy(result.bssid, record.bssid, sizeof(result.bssid));
        result.rssi = record.rssi;
        result.channel = record.primary;
        result.security = securityOf(record.authmode);
        scanAps_.add(result);
        if (result.ssid[0] != '\0') scanNetworks_.add(result);
    }
    // ESP_FAIL reports the end of the list.
    if (err != ESP_FAIL) {
        espOk("esp_wifi_scan_get_ap_record", err);
        espOk("esp_wifi_clear_ap_list", esp_wifi_clear_ap_list());
    }
}

/**
 * \brief Returns the driver to AP mode if a scan switched it to AP+STA.
 */
void WifiController::restoreApAfterScan() {
    if (scanRestoresAp_.exchange(false)) {
        espOk("esp_wifi_set_mode", esp_wifi_set_mode(WIFI_MODE_AP));
    }
}

/**
 * \brief Gives the soft-AP interface a random locally administered unicast
 *        MAC, or its factory MAC when `random` is false. Needs the AP
 *        interface in the driver mode; a refusal keeps the current MAC.
 */
static void setApMac(bool random) {
    uint8_t mac[6];
    if (random) {
        esp_fill_random(mac, sizeof(mac));
        mac[0] = (mac[0] & MAC_UNICAST_MASK) | MAC_LOCAL_BIT;
    } else if (!espOk("esp_read_mac", esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP))) {
        return;
    }
    espOk("esp_wifi_set_mac (AP)", esp_wifi_set_mac(WIFI_IF_AP, mac));
}

/**
 * \brief Draws a new soft-AP password and applies the AP settings to the
 *        driver; runs between esp_wifi_set_mode and esp_wifi_start.
 * \return `true` on success.
 */
bool WifiController::startAp() {
    uint8_t random[WifiApConfig::PASSWORD_LEN];
    ISecureElement* se = getSecureElementInstance();
    if (!se || !se->getRandom(random, sizeof(random))) {
        LOG_E(TAG, "No random bytes for the AP password");
        return false;
    }
    apConfig_.setPassword(random);
    mbedtls_platform_zeroize(random, sizeof(random));
    setApMac(ftmResponder_);

    wifi_config_t wifiConfig = {};
    static_assert(sizeof(WifiApConfig::SSID) <= sizeof(wifiConfig.ap.ssid), "AP SSID fits");
    const char* ssid = WifiApConfig::SSID;
    size_t ssidLen = sizeof(WifiApConfig::SSID) - 1;
    uint8_t channel = WifiApConfig::CHANNEL;
    if (ftmResponder_) {
        ssid = responderSsid_;
        ssidLen = strnlen(responderSsid_, sizeof(wifiConfig.ap.ssid));
        channel = responderChannel_;
        wifiConfig.ap.max_connection = FTM_RESPONDER_MAX_STATIONS;
        wifiConfig.ap.beacon_interval = FTM_RESPONDER_BEACON_TU;
        wifiConfig.ap.ftm_responder = true;
    } else {
        wifiConfig.ap.max_connection = WifiApConfig::MAX_STATIONS;
    }
    std::memcpy(wifiConfig.ap.ssid, ssid, ssidLen);
    wifiConfig.ap.ssid_len = static_cast<uint8_t>(ssidLen);
    std::memcpy(wifiConfig.ap.password, apConfig_.password, WifiApConfig::PASSWORD_LEN);
    wifiConfig.ap.channel = channel;
    wifiConfig.ap.authmode = authModeFor(WifiApConfig::SECURITY);

    const bool ok = espOk("esp_wifi_set_config (AP)", esp_wifi_set_config(WIFI_IF_AP, &wifiConfig));
    mbedtls_platform_zeroize(&wifiConfig, sizeof(wifiConfig));
    if (ok) LOG_I(TAG, "AP configured: %.*s (channel %u%s)", static_cast<int>(ssidLen), ssid,
                  channel, ftmResponder_ ? ", FTM responder" : "");
    return ok;
}

/**
 * \brief Returns the soft-AP settings while an AP mode is enabled.
 * \return The settings, or `nullptr`.
 */
const WifiApConfig* WifiController::getApConfig() const {
    const bool ap = currentMode_ == WifiMode::AP || currentMode_ == WifiMode::STA_AP;
    return enabled_ && ap ? &apConfig_ : nullptr;
}

/**
 * \brief Returns number of stations connected to soft-AP.
 * \return Connected station count.
 */
uint8_t WifiController::getConnectedStations() const {
    if (currentMode_ != WifiMode::AP && currentMode_ != WifiMode::STA_AP) {
        return 0;
    }

    wifi_sta_list_t staList;
    if (esp_wifi_ap_get_sta_list(&staList) == ESP_OK) {
        return staList.num;
    }
    return 0;
}

/**
 * \brief Starts the FTM responder soft-AP, see IWifiController.
 */
bool WifiController::startFtmResponder(const char* ssid, uint8_t* bssidOut, uint8_t& channelOut) {
    core::RecursiveMutexGuard guard(lifecycleMutex_);
    const size_t ssidLen = ssid ? strnlen(ssid, sizeof(responderSsid_)) : 0;
    if (ftmResponder_ || !bssidOut || ssidLen == 0 || ssidLen >= sizeof(responderSsid_)) {
        return false;
    }
    if (state_ != core::ServiceState::STARTED) {
        LOG_E(TAG, "Cannot start FTM responder - service not started");
        return false;
    }

    std::memcpy(responderSsid_, ssid, ssidLen);
    responderSsid_[ssidLen] = '\0';
    responderChannel_ = FTM_RESPONDER_CHANNELS[esp_random() % sizeof(FTM_RESPONDER_CHANNELS)];
    ftmResponder_ = true;

    bool ok = false;
    if (!enabled_) {
        ok = enable(WifiMode::AP);
        responderStartedWifi_ = ok;
    } else if (currentMode_ == WifiMode::STA) {
        ok = espOk("esp_wifi_set_mode", esp_wifi_set_mode(WIFI_MODE_APSTA));
        if (ok) {
            responderAddedAp_ = true;
            currentMode_ = WifiMode::STA_AP;
            ok = startAp();
        }
    } else {
        ok = startAp();
    }

    uint8_t primary = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    if (ok) {
        ok = espOk("esp_wifi_get_mac (AP)", esp_wifi_get_mac(WIFI_IF_AP, bssidOut)) &&
             espOk("esp_wifi_get_channel", esp_wifi_get_channel(&primary, &second));
    }
    if (!ok) {
        stopFtmResponder();
        return false;
    }
    channelOut = primary;
    LOG_I(TAG, "FTM responder up: " MACSTR " channel %u", MAC2STR(bssidOut), primary);
    return true;
}

/**
 * \brief Stops the FTM responder and restores the previous WiFi state.
 */
void WifiController::stopFtmResponder() {
    core::RecursiveMutexGuard guard(lifecycleMutex_);
    if (!ftmResponder_) return;
    ftmResponder_ = false;

    if (responderStartedWifi_) {
        disable();
    } else if (responderAddedAp_) {
        espOk("esp_wifi_set_mode", esp_wifi_set_mode(WIFI_MODE_STA));
        currentMode_ = WifiMode::STA;
    } else if (enabled_) {
        startAp();
    }
    responderStartedWifi_ = false;
    responderAddedAp_ = false;
    mbedtls_platform_zeroize(responderSsid_, sizeof(responderSsid_));
    LOG_I(TAG, "FTM responder stopped");
}

/**
 * \brief Starts an FTM initiator session, see IWifiController.
 */
bool WifiController::startFtm(const uint8_t* bssid, uint8_t channel, uint8_t frames) {
    core::RecursiveMutexGuard guard(lifecycleMutex_);
    if (!bssid || !enabled_ || (currentMode_ != WifiMode::STA && currentMode_ != WifiMode::STA_AP)) {
        return false;
    }
    if (!isValidFtmFrameCount(frames)) return false;

    wifi_ftm_initiator_cfg_t cfg = {};
    std::memcpy(cfg.resp_mac, bssid, sizeof(cfg.resp_mac));
    cfg.channel = channel;
    cfg.frm_count = frames;
    cfg.burst_period = FTM_BURST_PERIOD;
    cfg.use_get_report_api = true;

    FtmResult pending;
    pending.status = FtmResult::Status::PENDING;
    setFtmResult(pending);
    if (!espOk("esp_wifi_ftm_initiate_session", esp_wifi_ftm_initiate_session(&cfg))) {
        FtmResult failed;
        failed.status = FtmResult::Status::FAILED;
        failed.driverStatus = FTM_STATUS_FAIL;
        setFtmResult(failed);
        return false;
    }
    return true;
}

FtmResult WifiController::getFtmResult() const {
    portENTER_CRITICAL(&ftmLock_);
    const FtmResult copy = ftmResult_;
    portEXIT_CRITICAL(&ftmLock_);
    return copy;
}

void WifiController::setFtmResult(const FtmResult& result) {
    portENTER_CRITICAL(&ftmLock_);
    ftmResult_ = result;
    portEXIT_CRITICAL(&ftmLock_);
}

/**
 * \brief Records an FTM report and frees the driver's copy; runs on the event task.
 */
void WifiController::storeFtmReport(const wifi_event_ftm_report_t& event) {
    FtmResult result;
    result.driverStatus = static_cast<uint8_t>(event.status);
    result.distCm = event.dist_est;
    result.rttNs = event.rtt_est;

    const uint8_t count = event.ftm_report_num_entries < FTM_MAX_REPORT_ENTRIES
                          ? event.ftm_report_num_entries : FTM_MAX_REPORT_ENTRIES;
    if (count > 0 && espOk("esp_wifi_ftm_get_report", esp_wifi_ftm_get_report(s_ftmEntries, count))) {
        int32_t rssiSum = 0;
        for (uint8_t i = 0; i < count; ++i) rssiSum += s_ftmEntries[i].rssi;
        result.frames = count;
        result.rssi = static_cast<int8_t>(rssiSum / count);
    } else {
        esp_wifi_ftm_get_report(nullptr, 0);
    }
    result.status = event.status == FTM_STATUS_SUCCESS ? FtmResult::Status::OK
                                                       : FtmResult::Status::FAILED;
    setFtmResult(result);
}

/**
 * \brief Handles Wi-Fi events from ESP-IDF event loop.
 * \param eventId Event identifier.
 * \param eventData Event payload.
 */
void WifiController::onWifiEvent(int32_t eventId, void* eventData) {
    switch (eventId) {
        case WIFI_EVENT_STA_CONNECTED:
            withMachine([this] { machine_.onConnected(); });
            LOG_I(TAG, "Connected to AP");
            break;

        case WIFI_EVENT_STA_DISCONNECTED: {
            const auto* event = static_cast<const wifi_event_sta_disconnected_t*>(eventData);
            const uint16_t reason = event ? event->reason : 0;
            currentIp_.addr = 0;
            withMachine([this, reason] { machine_.onDisconnected(failureFor(reason), nowMs()); });
            xEventGroupSetBits(eventGroup_, WIFI_LINK_DOWN_BIT);
            LOG_I(TAG, "Link down (reason %u)", static_cast<unsigned>(reason));
            break;
        }

        case WIFI_EVENT_SCAN_DONE:
            storeScanResults();
            restoreApAfterScan();
            withMachine([this] { machine_.releaseScan(); });
            scanComplete_ = true;
            LOG_I(TAG, "Scan complete (%u networks)", static_cast<unsigned>(scanNetworks_.count()));
            break;

        case WIFI_EVENT_AP_STACONNECTED: {
            auto* event = (wifi_event_ap_staconnected_t*)eventData;
            LOG_I(TAG, "Station " MACSTR " connected", MAC2STR(event->mac));
            break;
        }

        case WIFI_EVENT_AP_STADISCONNECTED: {
            auto* event = (wifi_event_ap_stadisconnected_t*)eventData;
            LOG_I(TAG, "Station " MACSTR " disconnected", MAC2STR(event->mac));
            break;
        }

        case WIFI_EVENT_FTM_REPORT:
            if (eventData) storeFtmReport(*static_cast<const wifi_event_ftm_report_t*>(eventData));
            break;

        default:
            break;
    }
}

/**
 * \brief Handles IP-related events from ESP-IDF event loop.
 * \param eventId Event identifier.
 * \param eventData Event payload.
 */
void WifiController::onIpEvent(int32_t eventId, void* eventData) {
    if (eventId == IP_EVENT_STA_GOT_IP) {
        auto* event = (ip_event_got_ip_t*)eventData;
        bool accepted = false;
        withMachine([&] {
            accepted = machine_.onGotIp();
            if (accepted) currentIp_ = event->ip_info.ip;
        });
        if (accepted) {
            LOG_I(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        }
    } else if (eventId == IP_EVENT_STA_LOST_IP) {
        currentIp_.addr = 0;
        withMachine([this] { machine_.onLostIp(nowMs()); });
        LOG_W(TAG, "Lost IP address");
    }
}

/**
 * \brief Advances attempt deadlines and reconnect delays (tick timer).
 */
void WifiController::onTick() {
    withMachine([this] { machine_.tick(nowMs()); });
}

/** \brief Singleton Wi-Fi controller instance. */
static WifiController g_wifiController;

/**
 * \brief Returns the singleton Wi-Fi controller service instance.
 * \return Pointer to the global `IWifiController` implementation.
 */
IWifiController* getWifiControllerInstance() {
    return &g_wifiController;
}

} // namespace cdc::hal
