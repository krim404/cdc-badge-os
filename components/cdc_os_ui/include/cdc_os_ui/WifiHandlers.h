#pragma once

#include "cdc_hal/IWifiController.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace cdc::ui {

// WiFi timeout constants (milliseconds)
static constexpr uint32_t WIFI_CONNECT_TIMEOUT_DEFAULT_MS = 15000;
static constexpr uint32_t WIFI_CONNECT_TIMEOUT_MIN_MS     = 3000;
static constexpr uint32_t WIFI_CONNECT_TIMEOUT_MAX_MS     = 60000;
static constexpr uint32_t WIFI_SCAN_TIMEOUT_MS = 10000;
static constexpr uint32_t NTP_SYNC_TIMEOUT_MS = 10000;
// Wait of WifiHandlers::connect beyond the controller's attempt deadline
static constexpr uint32_t WIFI_CONNECT_RESULT_MARGIN_MS = 1000;

// WiFi Setup Wizard State
struct WifiWizard {
    char ssid[33] = {};
    char password[65] = {};
    hal::WifiSecurity security = hal::WifiSecurity::WPA2_PSK;
    bool useDhcp = true;
    char staticIp[16] = {};
    char gateway[16] = {};
    char netmask[16] = "255.255.255.0";
    bool fromScan = false;

    void reset();
};

// WiFi Stored Configuration
struct WifiConfig {
    char ssid[33] = {};
    char password[65] = {};
    uint8_t security = 0;
    bool useDhcp = true;
    uint32_t staticIp = 0;
    uint32_t gateway = 0;
    uint32_t netmask = 0;
    bool valid = false;

    /**
     * \brief Station settings for \ref hal::IWifiController::connect.
     * \return Settings that point into this configuration.
     */
    hal::WifiStaConfig station() const {
        hal::WifiStaConfig s;
        s.ssid = ssid;
        s.password = password;
        s.security = static_cast<hal::WifiSecurity>(security);
        s.useDhcp = useDhcp;
        s.ip = staticIp;
        s.gateway = gateway;
        s.netmask = netmask;
        return s;
    }
};

/**
 * \brief WiFi management for the menus, the shell and plugin holds.
 *
 * Called from the main task, the plugin task and worker tasks. The stored
 * configuration is guarded by a mutex and handed out as a copy; the intent,
 * the hold count, the config-changed flag and the last error are atomic.
 * Tear-down decisions run under a second mutex, so a release and a change of
 * the intent never interleave. The wizard and the pending connect result
 * belong to the main task.
 *
 * A network entered by the user is on trial (tryConfig()) until its first
 * connection attempt ends: every connect uses it instead of the saved one, and
 * it is saved once it got an address. After a failed attempt it is saved only
 * when no network was saved and the password was not rejected; otherwise it is
 * dropped with the intent, and the saved network stays as it was.
 */
class WifiHandlers {
public:
    static WifiHandlers& instance();

    // Config persistence
    void loadConfig();

    /**
     * \brief Saves the wizard configuration to NVS and reloads it. The next
     *        connect ends a running connection and applies the new settings.
     */
    void saveConfig();

    /** \brief Puts the wizard configuration on trial for the next connect. */
    void tryConfig();

    /** \brief Copy of the stored configuration. */
    WifiConfig config() const;

    /** \brief Copy of the configuration the next connect uses: the one on trial, else the stored one. */
    WifiConfig activeConfig() const;
    WifiWizard& wizard() { return wizard_; }

    /**
     * \brief Fills the wizard with the stored configuration, so single fields
     *        can be changed before saveConfig().
     * \return `false` while no configuration is stored.
     */
    bool editConfig();

    /**
     * \brief Fills the wizard with credentials: DHCP and WPA2-PSK, or open
     *        when the password is empty.
     *
     * \param ssid Null-terminated SSID (max 32 chars, truncated if longer).
     * \param password Null-terminated password (nullptr or "" for open networks).
     */
    void setCredentials(const char* ssid, const char* password);

    /**
     * \brief Forgets the saved network: erases the NVS namespaces "wifi" and
     *        "nvs.net80211" (station configuration of the WiFi driver), the
     *        wizard state and the cached configuration, and clears the intent.
     * \return `true` if both namespaces were erased.
     */
    bool clearConfig();

    /**
     * \brief Reads the persisted connect timeout (NVS key "tout").
     * \return Timeout in ms, clamped to [WIFI_CONNECT_TIMEOUT_MIN_MS,
     *         WIFI_CONNECT_TIMEOUT_MAX_MS]; default
     *         WIFI_CONNECT_TIMEOUT_DEFAULT_MS if unset.
     */
    uint32_t getConnectTimeoutMs() const;

    /**
     * \brief Persists the connect timeout to NVS.
     * \param ms Timeout in ms; must lie within
     *           [WIFI_CONNECT_TIMEOUT_MIN_MS, WIFI_CONNECT_TIMEOUT_MAX_MS].
     * \return `true` on success, `false` if the value is out of range or NVS
     *         could not be opened.
     */
    bool setConnectTimeoutMs(uint32_t ms);

    // Connection management

    /**
     * \brief Connects with \ref activeConfig and waits for the result.
     *
     * Turns the radio on if needed and blocks for at most the connect timeout
     * plus \ref WIFI_CONNECT_RESULT_MARGIN_MS, or `maxWaitMs` when that is
     * shorter. When the attempt fails the radio is turned off again.
     *
     * \param maxWaitMs Longest wait in milliseconds, 0 for no extra limit.
     * \param showProgress Shows the "Connecting" toast meanwhile.
     * \return `true` if an IPv4 address is assigned.
     */
    bool connect(uint32_t maxWaitMs = 0, bool showProgress = true);

    /**
     * \brief Ends the connection and turns the radio off.
     */
    void disconnect();

    bool isConnected() const;

    /**
     * \brief Ensures the device is connected to WiFi and optionally syncs
     *        time, leaving the connection up for the caller to use.
     *
     * Idempotent: if already connected, returns true after triggering an NTP
     * sync only when the system clock has not been set yet.
     *
     * The caller owns the lifetime of the connection and must call
     * \ref disconnect() when done. There is no auto-shutdown.
     *
     * \param maxWaitMs Longest wait for a new connection in milliseconds, 0
     *        for no extra limit (see \ref connect).
     * \param showProgress As in \ref connect.
     * \return `true` if WiFi is connected on return.
     */
    bool ensureConnected(uint32_t maxWaitMs = 0, bool showProgress = true);

    /**
     * \brief Result of a connection started by \ref setUserEnabled, run once
     *        on the main task by \ref poll. `connected` is `false` on failure;
     *        \ref getLastError then names the reason.
     */
    using ConnectResultFn = void (*)(bool connected);

    /**
     * \brief Sets the user/system WiFi intent and applies it immediately.
     *
     * Persists the intent flag (NVS key "ena") and either starts connecting
     * with \ref activeConfig, without waiting, or tears WiFi down.
     * Tear-down is deferred while plugin holders are still active (see
     * \ref acquire); the radio only goes down once no holder remains and the
     * user intent is off. A connection attempt that fails turns the radio off
     * (see \ref poll); the intent stays set for the next boot unless a
     * configuration on trial was dropped.
     *
     * \param enabled `true` to turn WiFi on, `false` to turn it off.
     * \param onResult When enabling, optional callback for the result.
     * \return When enabling, `true` if a connection is up or being made;
     *         when disabling, always `true`.
     */
    bool setUserEnabled(bool enabled, ConnectResultFn onResult = nullptr);

    /**
     * \brief Returns the persisted user/system WiFi intent.
     * \return `true` if WiFi was last turned on by the user/system.
     */
    bool isUserEnabled() const { return userEnabled_; }

    /**
     * \brief Persists the user/system WiFi intent without bringing the radio
     *        up or down.
     *
     * Unlike \ref setUserEnabled, this only stores the intent flag and updates
     * the cached value without connecting. Used during settings restore to
     * avoid a blocking connect.
     *
     * \param enabled Intent to persist.
     */
    void persistUserIntent(bool enabled) {
        userEnabled_ = enabled;
        persistUserEnabled(enabled);
    }

    /**
     * \brief Acquires a hold on the WiFi connection for a plugin/host caller.
     *
     * Increments the holder count and ensures WiFi is connected. While at
     * least one holder is active, \ref release and \ref setUserEnabled(false)
     * will not tear the connection down. Pairs with \ref release.
     *
     * Any task may call it. While no network is saved and WiFi is not
     * connected, it fails at once ("No WLAN configured") and asks the UI task
     * to open the WiFi setup flow (\ref takeSetupRequest); the caller tries
     * again once the user saved a network. A flow the user leaves without a
     * network pauses these requests for a few minutes.
     *
     * \param maxWaitMs Longest wait for a new connection in milliseconds, 0
     *        for no extra limit (see \ref connect).
     * \param mayShowUi false for a caller that may show nothing: no
     *        "Connecting" toast and no setup request.
     * \return `true` if WiFi is connected on return.
     */
    bool acquire(uint32_t maxWaitMs = 0, bool mayShowUi = true);

    /**
     * \brief Takes the setup request of a failed \ref acquire (UI task).
     * \return `true` once per request.
     */
    bool takeSetupRequest() { return setupRequested_.exchange(false); }

    /**
     * \brief Acquires a hold on the WiFi radio without joining a network.
     *
     * Increments the holder count and switches the radio on in station mode
     * when it is off; a connection that is up or being made stays. Pairs with
     * \ref release like \ref acquire.
     *
     * \return `true` if the radio is on on return.
     */
    bool acquireRadio();

    /**
     * \brief Releases a previously acquired WiFi hold.
     *
     * Decrements the holder count and tears the connection down only when no
     * holder remains and the user intent is off. Safe to call when the count
     * is already zero.
     */
    void release();

    /**
     * \brief Loads the WiFi configuration at boot. WiFi stays off: the intent
     *        starts off at every boot, and a connection comes up only on
     *        demand (\ref acquire, \ref requestWifiConnection) or when the
     *        user switches WiFi on.
     */
    void loadOnBoot();

    /**
     * \brief Main-loop step: once a connection attempt has ended,
     *        turns the radio off if the attempt failed, then runs the pending
     *        \ref ConnectResultFn.
     */
    void poll();

    /**
     * \brief Synchronizes system time via NTP.
     *
     * Always queries the NTP servers, whether or not the clock is set; callers
     * that only want a sync while the clock is unset check `IRtc::isTimeSet()`
     * first. Reuses an active connection or opens one with \ref connect. When
     * `disconnectAfter` is `true` (default) and this call opened the
     * connection, WiFi is torn down on return unless the user intent or a
     * holder keeps it up. When `false`, the caller manages the WiFi lifetime.
     *
     * Blocks for at most \ref NTP_SYNC_TIMEOUT_MS after connecting. The
     * received time is applied through `IRtc::setTimestamp`, so a time before
     * the firmware build date is refused. SNTP accepts only an answer from the
     * server it asked that echoes the request timestamp (SNTP_CHECK_RESPONSE
     * 2, set in the top-level CMakeLists.txt) and stops again on return; no
     * background sync runs.
     *
     * \return `true` if a received time was accepted; otherwise
     *         \ref getLastError names the reason ("NTP time rejected",
     *         "NTP timeout" or a connect error).
     */
    bool syncNtp(bool disconnectAfter = true);

    /**
     * \brief Runs the NTP query of \ref syncNtp on the active connection only.
     *
     * Opens no connection and touches neither flash nor NVS on the calling
     * task (the time is applied on the lwIP task), so it may run on a task
     * whose stack lives in PSRAM. Blocks for at most \ref NTP_SYNC_TIMEOUT_MS.
     *
     * One SNTP run at a time: a call made while another task's run is in
     * progress waits for that run and returns its result.
     *
     * \return `true` if a received time was accepted; otherwise
     *         \ref getLastError names the reason ("WiFi not connected",
     *         "NTP time rejected" or "NTP timeout").
     */
    bool queryNtp();

    // Helper: IP validation
    static bool isValidIpAddress(const char* ip);

    /**
     * \brief Writes a packed IPv4 address (WifiConfig) as dotted quad.
     * \param ip Packed address, first octet in the high byte.
     * \param out Destination, at least 16 bytes for the full text.
     * \param outSize Capacity of \p out in bytes.
     */
    static void formatIpAddress(uint32_t ip, char* out, size_t outSize);

    // Get connection error message
    const char* getLastError() const { return lastError_.load(); }

    /** \brief True if the last connection attempt failed because the access point rejected the password. */
    bool passwordRejected() const { return lastFailure_ == hal::WifiFailure::AUTH; }

private:
    WifiHandlers() = default;

    mutable std::mutex configMutex_;   ///< Guards config_ and trial_.
    WifiConfig config_;
    WifiConfig trial_;                 ///< Configuration on trial, valid while there is one.
    WifiWizard wizard_;
    std::atomic<const char*> lastError_{nullptr};
    std::atomic<hal::WifiFailure> lastFailure_{hal::WifiFailure::NONE};

    std::mutex ntpMutex_;           ///< Held for the length of one SNTP run.
    bool ntpLastSynced_ = false;    ///< Result of the last SNTP run, guarded by ntpMutex_.

    std::mutex intentMutex_;           ///< Held while a tear-down is decided.
    std::atomic<bool> userEnabled_{false};
    std::atomic<int> holdCount_{0};
    std::atomic<bool> configChanged_{false};
    std::mutex startMutex_;                 ///< Held while an attempt is started or a trial is settled.
    std::atomic<bool> trialStarted_{false}; ///< The current or last attempt uses trial_.
    ConnectResultFn pendingResult_ = nullptr;
    std::atomic<bool> setupRequested_{false};

    static bool isValidIpOctet(int val);
    uint32_t parseIpAddress(const char* ip) const;

    WifiConfig wizardConfig() const;
    bool persistConfig(const WifiConfig& cfg);
    void settleTrial();

    void persistUserEnabled(bool enabled);
    void maybeRelease();
    void releaseIfUnused();
    void dropHold();
    bool startConnect();
    void noteFailure();
    void stopAfterFailure();
};

/** \brief Outcome of \ref requestWifiConnection. */
enum class WifiRequestResult : uint8_t {
    CONNECTED,  ///< Connected; the caller holds one WifiHandlers hold.
    FAILED,     ///< No connection: connect failed, no WiFi hardware or a request already waits.
    CANCELLED,  ///< The user left the setup flow without saving a network, or the badge locked.
};

/** \brief Callback of \ref requestWifiConnection, run on the UI task. */
using WifiConnectionFn = void (*)(WifiRequestResult result, void* userData);

/**
 * \brief On-demand WiFi for a feature: the one way a UI feature gets a
 *        connection. Call it on the UI task only.
 *
 * - Connected already, or a network saved: takes a hold like
 *   WifiHandlers::acquire() (connects with the "Connecting" toast, blocking)
 *   and calls \p done before returning.
 * - No network saved: opens the WiFi setup flow (scan, pick, password, IP
 *   mode) over the current view. Once a network was entered it returns to
 *   that view, takes the hold and calls \p done. Leaving the flow, or a lock
 *   that closes it, calls \p done with CANCELLED from the next UI step.
 *
 * A failed connect shows its reason before \p done runs with FAILED.
 *
 * With CONNECTED the caller owns exactly one hold and ends it with
 * WifiHandlers::release() when done; WiFi then goes down unless the user
 * switched it on or another holder keeps it. The user intent (Connect /
 * Disconnect, restored at boot) is never changed, so WiFi stays on demand.
 * One request waits for the setup flow at a time: another one made meanwhile
 * gets FAILED at once.
 *
 * \param done Result callback; nullptr makes the call a no-op.
 * \param userData Passed back to \p done.
 */
void requestWifiConnection(WifiConnectionFn done, void* userData);

} // namespace cdc::ui
