#pragma once

#include "cdc_core/IService.h"
#include <cstdint>
#include <cstddef>

namespace cdc::hal {

/**
 * WiFi operating modes
 */
enum class WifiMode : uint8_t {
    OFF,        // WiFi disabled
    STA,        // Station mode (connect to AP)
    AP,         // Access Point mode
    STA_AP      // Both modes simultaneously
};

/**
 * WiFi security types
 */
enum class WifiSecurity : uint8_t {
    OPEN,
    WEP,
    WPA_PSK,
    WPA2_PSK,
    WPA3_PSK,
    WPA2_ENTERPRISE,
    WPA_WPA2_PSK,          // WPA and WPA2 personal
    WPA2_WPA3_PSK,         // WPA3 transition mode: WPA2 and WPA3 personal
    WAPI_PSK,
    OWE,                   // Opportunistic Wireless Encryption, no password
    WPA_ENTERPRISE,
    WPA3_ENTERPRISE,       // WPA3-Enterprise, also its 192-bit mode
    WPA2_WPA3_ENTERPRISE,  // WPA3-Enterprise transition mode
    DPP                    // Device Provisioning Protocol
};

/** \brief True if joining a network of this type takes no password. */
constexpr bool isPasswordless(WifiSecurity security) {
    return security == WifiSecurity::OPEN || security == WifiSecurity::OWE;
}

/**
 * WiFi connection state
 */
enum class WifiState : uint8_t {
    DISCONNECTED,       // no connection wanted
    CONNECTING,         // connecting, or waiting to reconnect after a lost connection
    CONNECTED,          // associated, waiting for an IPv4 address
    CONNECTION_FAILED,  // the last connection attempt ended without an address
    GOT_IP
};

/**
 * Why the station link went down or a connection attempt failed
 */
enum class WifiFailure : uint8_t {
    NONE,
    NO_AP,      // no access point with the SSID and at least the configured security
    AUTH,       // password rejected: authentication or key handshake failed
    TIMEOUT,    // no address within the connect timeout
    OTHER
};

/**
 * Station settings applied by IWifiController::connect.
 * IPv4 values are in host order: a.b.c.d is (a << 24) | (b << 16) | (c << 8) | d.
 */
struct WifiStaConfig {
    const char* ssid = "";
    const char* password = "";
    WifiSecurity security = WifiSecurity::WPA2_PSK;  // weakest accepted security
    bool useDhcp = true;
    uint32_t ip = 0;       // static address, used when useDhcp is false
    uint32_t gateway = 0;  // static gateway, also the DNS server
    uint32_t netmask = 0;
};

/**
 * Soft-AP settings of the AP and STA_AP modes: a fixed SSID without any device
 * identifier, WPA2-PSK, and a password drawn at random at each enable().
 */
struct WifiApConfig {
    static constexpr char SSID[] = "CDC-Badge";
    static constexpr WifiSecurity SECURITY = WifiSecurity::WPA2_PSK;
    static constexpr uint8_t CHANNEL = 1;
    static constexpr uint8_t MAX_STATIONS = 4;
    /// Password length in characters (WPA2-PSK takes 8 to 63).
    static constexpr size_t PASSWORD_LEN = 12;
    /// 32 characters without the look-alikes l, o, 0 and 1.
    static constexpr char PASSWORD_ALPHABET[] = "abcdefghijkmnpqrstuvwxyz23456789";
    static constexpr size_t ALPHABET_SIZE = sizeof(PASSWORD_ALPHABET) - 1;
    static_assert((ALPHABET_SIZE & (ALPHABET_SIZE - 1)) == 0,
                  "alphabet size is a power of two, so each random byte maps without bias");

    char password[PASSWORD_LEN + 1] = {};

    /// Sets the password from PASSWORD_LEN random bytes, one character each.
    void setPassword(const uint8_t (&random)[PASSWORD_LEN]) {
        for (size_t i = 0; i < PASSWORD_LEN; ++i) {
            password[i] = PASSWORD_ALPHABET[random[i] % ALPHABET_SIZE];
        }
        password[PASSWORD_LEN] = '\0';
    }
};

/**
 * WiFi scan result entry
 */
struct WifiScanResult {
    char ssid[33];          // SSID (max 32 chars + null)
    uint8_t bssid[6];       // MAC address
    int8_t rssi;            // Signal strength in dBm
    uint8_t channel;        // WiFi channel
    WifiSecurity security;  // Security type
};

/** \brief True for a measurement frame count the FTM driver accepts: 0 (driver default), 16, 24, 32 or 64. */
constexpr bool isValidFtmFrameCount(uint8_t frames) {
    return frames == 0 || frames == 16 || frames == 24 || frames == 32 || frames == 64;
}

/**
 * Outcome of the last FTM (IEEE 802.11mc fine timing measurement) session
 * started with IWifiController::startFtm.
 */
struct FtmResult {
    enum class Status : uint8_t {
        IDLE,      // no session started since WiFi was enabled
        PENDING,   // the session runs
        OK,        // the responder answered with valid measurements
        FAILED     // see driverStatus
    };

    Status status = Status::IDLE;
    uint8_t driverStatus = 0;  // wifi_ftm_status_t of the driver report
    uint8_t frames = 0;        // measurement frames in the report
    int8_t rssi = 0;           // mean RSSI of the measurement frames in dBm
    uint32_t distCm = 0;       // driver estimate of the one-way distance in cm
    uint32_t rttNs = 0;        // driver estimate of the round-trip time in ns
};

/**
 * WiFi Controller Interface
 * Handles WiFi stack initialization and connection management
 */
class IWifiController : public core::IService {
public:
    virtual ~IWifiController() = default;

    /**
     * Enable WiFi with specified mode
     * @param mode Operating mode
     * @return true if successfully enabled
     */
    virtual bool enable(WifiMode mode = WifiMode::STA) = 0;

    /**
     * Disable WiFi (save power). Ends any connection, waits up to a bounded
     * time for the driver to report the link down, then stops the driver.
     */
    virtual void disable() = 0;

    /**
     * Check if WiFi is currently enabled
     */
    virtual bool isEnabled() const = 0;

    /**
     * Get current operating mode
     */
    virtual WifiMode getMode() const = 0;

    /**
     * Get current connection state
     */
    virtual WifiState getWifiState() const = 0;

    /**
     * Start connecting to an access point (station mode); returns at once.
     *
     * Applies the security threshold and the DHCP or static IPv4 settings,
     * then starts the attempt. The attempt ends in GOT_IP or CONNECTION_FAILED
     * within timeoutMs (see getWifiState, waitForConnection). A connection
     * that was up and is lost is retried with growing delays until
     * disconnect() or disable(). Called while a connection is up, nothing
     * changes; called while connecting or waiting to reconnect, the current
     * settings stay and the attempt starts over with timeoutMs.
     * @param config Station settings, read during the call
     * @param timeoutMs Time limit of the attempt in milliseconds
     * @return true if the attempt started or a connection is up
     */
    virtual bool connect(const WifiStaConfig& config, uint32_t timeoutMs) = 0;

    /**
     * Wait until the current attempt ends
     * @param timeoutMs Longest wait in milliseconds
     * @return true if an IPv4 address is assigned
     */
    virtual bool waitForConnection(uint32_t timeoutMs) = 0;

    /**
     * Reason of the last lost link or failed attempt
     */
    virtual WifiFailure getLastFailure() const = 0;

    /**
     * Disconnect from current network without reconnecting; the radio stays on
     */
    virtual void disconnect() = 0;

    /**
     * Check if connected to a network
     */
    virtual bool isConnected() const = 0;

    /**
     * Get current SSID (when connected)
     */
    virtual const char* getCurrentSsid() const = 0;

    /**
     * Get current IP address (when connected)
     * @param ip Output buffer for IP string (min 16 bytes)
     * @return true if IP available
     */
    virtual bool getIpAddress(char* ip, size_t len) const = 0;

    /**
     * Get WiFi MAC address
     * @param mac Output buffer (6 bytes)
     * @return true if address retrieved
     */
    virtual bool getMacAddress(uint8_t* mac) const = 0;

    /**
     * Get signal strength of current connection
     * @return RSSI in dBm, or 0 if not connected
     */
    virtual int8_t getRssi() const = 0;

    /**
     * Maximum number of access points retained/returned by getScanResults().
     * Single source of truth for both the controller's result buffer and any
     * caller-side buffers.
     */
    static constexpr uint8_t MAX_SCAN_RESULTS = 32;

    /**
     * Maximum number of networks retained/returned by getScanNetworks(). A
     * buffer of this many entries takes over 5 KB: keep it in PSRAM.
     */
    static constexpr uint8_t MAX_SCAN_NETWORKS = 128;

    /**
     * Start a WiFi scan
     * @param channel 2.4 GHz channel to scan (1..14), or 0 for all channels
     * @return true if scan started
     */
    virtual bool startScan(uint8_t channel = 0) = 0;

    /**
     * Check if scan is complete
     */
    virtual bool isScanComplete() const = 0;

    /**
     * Get the strongest access points of the last scan, strongest first; one
     * entry per access point, hidden ones with an empty SSID included
     * @param results Output array
     * @param maxResults Maximum entries to return
     * @return Number of results found
     */
    virtual uint8_t getScanResults(WifiScanResult* results, uint8_t maxResults) = 0;

    /**
     * Get the strongest networks of the last scan, strongest first; one entry
     * per pair of SSID and security type, taken from its strongest access
     * point, without hidden networks
     * @param results Output array
     * @param maxResults Maximum entries to return
     * @return Number of networks found
     */
    virtual uint8_t getScanNetworks(WifiScanResult* results, uint8_t maxResults) = 0;

    // Access Point mode functions (enable(WifiMode::AP) or enable(WifiMode::STA_AP))

    /**
     * Get the settings of the running access point
     * @return the soft-AP settings, or nullptr unless an AP mode is enabled
     */
    virtual const WifiApConfig* getApConfig() const = 0;

    /**
     * Get number of connected stations (AP mode)
     */
    virtual uint8_t getConnectedStations() const = 0;

    // FTM (IEEE 802.11mc round-trip time ranging)

    /**
     * Start a soft-AP that answers FTM requests: visible SSID, a random
     * locally administered BSSID, a random password nobody learns, one
     * station at most and a long beacon interval. With WiFi off the driver
     * starts in AP mode; in STA mode the AP is added (AP+STA) and shares the
     * station's channel; in an AP mode the AP takes these settings until
     * stopFtmResponder().
     * @param ssid Visible SSID, 1 to 32 bytes
     * @param bssidOut Receives the BSSID of the AP (6 bytes)
     * @param channelOut Receives the primary channel of the AP
     * @return false if a responder already runs, the SSID is invalid or the
     *         driver refused
     */
    virtual bool startFtmResponder(const char* ssid, uint8_t* bssidOut, uint8_t& channelOut) = 0;

    /**
     * Stop the FTM responder and return WiFi to the state before
     * startFtmResponder(). Does nothing if no responder runs.
     */
    virtual void stopFtmResponder() = 0;

    /**
     * Check if the FTM responder runs
     */
    virtual bool isFtmResponderActive() const = 0;

    /**
     * Start an FTM session as initiator; returns at once, the result follows
     * in getFtmResult(). Needs WiFi enabled with the station interface (STA
     * or STA_AP). Without an association to the responder the driver runs a
     * single burst.
     * @param bssid BSSID of the responder (6 bytes)
     * @param channel Primary channel of the responder
     * @param frames Measurement frames requested: 0 (driver default), 16, 24, 32 or 64
     * @return true if the session started
     */
    virtual bool startFtm(const uint8_t* bssid, uint8_t channel, uint8_t frames) = 0;

    /**
     * Get the outcome of the last FTM session
     */
    virtual FtmResult getFtmResult() const = 0;
};

// Factory function
IWifiController* getWifiControllerInstance();

} // namespace cdc::hal
