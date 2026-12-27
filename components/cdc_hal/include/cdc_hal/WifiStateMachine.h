#pragma once

#include "cdc_hal/IWifiController.h"
#include <cstdint>
#include <cstring>

namespace cdc::hal {

/**
 * Station driver operations used by WifiStateMachine. Free of driver types.
 */
class WifiLink {
public:
    /**
     * \brief Sets SSID, password and the weakest accepted security.
     * \return `true` if the driver accepted the settings.
     */
    virtual bool setStation(const char* ssid, const char* password, WifiSecurity threshold) = 0;

    /** \brief Takes the IPv4 address from DHCP. \return `true` on success. */
    virtual bool useDhcp() = 0;

    /**
     * \brief Uses a static IPv4 address; values in host order.
     * \return `true` on success.
     */
    virtual bool useStaticIp(uint32_t ip, uint32_t gateway, uint32_t netmask, uint32_t dns) = 0;

    /** \brief Starts associating. \return `true` if the driver accepted the request. */
    virtual bool connect() = 0;

    /** \brief Drops the link or the running association. */
    virtual void disconnect() = 0;

protected:
    ~WifiLink() = default;
};

/**
 * Station connection state machine, driven by driver events. Free of driver
 * and RTOS types; the owner serialises all calls.
 *
 * - begin() opens a session and starts an attempt. Within the attempt a drop
 *   is retried at once, up to MAX_RETRY times. Without an address by the
 *   attempt deadline, or after the last retry, the session ends in
 *   CONNECTION_FAILED and the link stays idle. failure() then names the most
 *   telling reason of the attempt: AUTH outlasts later unspecific drops, and
 *   AUTH and NO_AP outlast the deadline unless an association stands.
 * - begin() refuses a password a WPA or WPA2 network cannot have and reports
 *   it as AUTH.
 * - Once an address was assigned, a lost link or an attempt past its deadline
 *   is retried after a delay that doubles from RECONNECT_FIRST_MS up to
 *   RECONNECT_MAX_MS, for as long as the session lasts. The state reads
 *   CONNECTING while it waits.
 * - begin() during a session keeps its settings; when not connected it
 *   restarts the attempt with a fresh deadline, ending in GOT_IP or
 *   CONNECTION_FAILED.
 * - end() closes the session. No event reconnects afterwards; CONNECTED and
 *   GOT_IP events are ignored outside a session.
 * - dropPending() is true from a link drop requested by the machine until
 *   the driver reports the link down.
 * - holdForScan() keeps the driver from associating until releaseScan(); the
 *   driver accepts a scan only while it does not associate. A running
 *   association is dropped. Attempts and deadlines that fall due during the
 *   hold take effect at the first tick after the release; an attempt dropped
 *   or deferred by the hold restarts with a fresh deadline.
 */
class WifiStateMachine {
public:
    static constexpr uint8_t MAX_RETRY = 5;
    static constexpr uint32_t RECONNECT_FIRST_MS = 1000;
    static constexpr uint32_t RECONNECT_MAX_MS = 300000;
    static constexpr size_t WPA_PASSWORD_MIN_LEN = 8;

    explicit WifiStateMachine(WifiLink& link) : link_(link) {}

    /**
     * \brief Opens a session with the given settings, or reuses the open one.
     * \param config Station settings, read during the call.
     * \param nowMs Current time in milliseconds.
     * \param attemptMs Time limit of the attempt.
     * \return `true` if an attempt runs or the link has an address.
     */
    bool begin(const WifiStaConfig& config, uint32_t nowMs, uint32_t attemptMs) {
        attemptMs_ = attemptMs;
        if (session_) {
            if (state_ == WifiState::GOT_IP) return true;
            failure_ = WifiFailure::NONE;
            everUp_ = false;
            retries_ = 0;
            if (!retryPending_) {
                attemptEndMs_ = nowMs + attemptMs;
                return true;
            }
            retryPending_ = false;
            return startAttempt(nowMs);
        }

        if (!isPossiblePassword(config)) {
            fail(WifiFailure::AUTH, false);
            return false;
        }
        failure_ = WifiFailure::NONE;
        passwordless_ = isPasswordless(config.security);
        const bool configured =
            link_.setStation(config.ssid, config.password, config.security) &&
            (config.useDhcp ? link_.useDhcp()
                            : link_.useStaticIp(config.ip, config.gateway, config.netmask,
                                                config.gateway));
        if (!configured) {
            fail(WifiFailure::OTHER, false);
            return false;
        }
        session_ = true;
        everUp_ = false;
        retries_ = 0;
        reconnectDelayMs_ = RECONNECT_FIRST_MS;
        return startAttempt(nowMs);
    }

    /** \brief Closes the session and drops the link without reconnecting. */
    void end() {
        if (session_ && !retryPending_ && linkBusy()) {
            link_.disconnect();
            dropPending_ = true;
        }
        session_ = false;
        retryPending_ = false;
        state_ = WifiState::DISCONNECTED;
    }

    /** \brief Forgets everything except the last failure; the driver is stopped. */
    void reset() {
        session_ = false;
        retryPending_ = false;
        dropPending_ = false;
        scanHold_ = false;
        state_ = WifiState::DISCONNECTED;
    }

    /**
     * \brief Holds every association until releaseScan(); drops a running one.
     * \param nowMs Current time in milliseconds.
     */
    void holdForScan(uint32_t nowMs) {
        scanHold_ = true;
        if (session_ && !retryPending_ && state_ == WifiState::CONNECTING) {
            link_.disconnect();
            dropPending_ = true;
            deferAttempt(nowMs);
        }
    }

    /** \brief Ends the hold of holdForScan(). */
    void releaseScan() { scanHold_ = false; }

    /** \brief Driver event: associated with the access point. */
    void onConnected() {
        if (!session_ || retryPending_ || state_ != WifiState::CONNECTING) return;
        state_ = WifiState::CONNECTED;
    }

    /**
     * \brief Driver event: IPv4 address assigned.
     * \return `true` if the event was accepted.
     */
    bool onGotIp() {
        if (!session_ || state_ != WifiState::CONNECTED) return false;
        state_ = WifiState::GOT_IP;
        everUp_ = true;
        retries_ = 0;
        reconnectDelayMs_ = RECONNECT_FIRST_MS;
        failure_ = WifiFailure::NONE;
        return true;
    }

    /** \brief Driver event: the address was lost while the link stays up. */
    void onLostIp(uint32_t nowMs) {
        if (state_ != WifiState::GOT_IP) return;
        state_ = WifiState::CONNECTED;
        attemptEndMs_ = nowMs + attemptMs_;
    }

    /** \brief Driver event: the link is down or the association failed. */
    void onDisconnected(WifiFailure cause, uint32_t nowMs) {
        dropPending_ = false;
        if (!session_) {
            if (state_ != WifiState::CONNECTION_FAILED) state_ = WifiState::DISCONNECTED;
            return;
        }
        if (retryPending_) return;
        if (cause == WifiFailure::AUTH && passwordless_) cause = WifiFailure::OTHER;
        if (everUp_ || failure_ != WifiFailure::AUTH || cause != WifiFailure::OTHER) failure_ = cause;
        if (everUp_) {
            scheduleReconnect(nowMs);
        } else if (retries_ < MAX_RETRY) {
            ++retries_;
            state_ = WifiState::CONNECTING;
            if (scanHold_) {
                deferAttempt(nowMs);
            } else if (!link_.connect()) {
                fail(WifiFailure::OTHER, false);
            }
        } else {
            fail(failure_, false);
        }
    }

    /** \brief Advances attempt deadlines and reconnect delays. */
    void tick(uint32_t nowMs) {
        if (!session_ || scanHold_) return;
        if (retryPending_) {
            if (!reached(nowMs, retryAtMs_)) return;
            retryPending_ = false;
            startAttempt(nowMs);
            return;
        }
        if (!linkBusy() || state_ == WifiState::GOT_IP || !reached(nowMs, attemptEndMs_)) return;
        if (everUp_) {
            link_.disconnect();
            failure_ = WifiFailure::TIMEOUT;
            scheduleReconnect(nowMs);
        } else {
            const bool explained = state_ == WifiState::CONNECTING &&
                                   (failure_ == WifiFailure::AUTH || failure_ == WifiFailure::NO_AP);
            fail(explained ? failure_ : WifiFailure::TIMEOUT, true);
        }
    }

    WifiState state() const { return state_; }
    WifiFailure failure() const { return failure_; }
    bool dropPending() const { return dropPending_; }

private:
    /** \brief Wrap-safe check that `deadlineMs` has passed. */
    static bool reached(uint32_t nowMs, uint32_t deadlineMs) {
        return static_cast<int32_t>(nowMs - deadlineMs) >= 0;
    }

    /** \brief False for a password shorter than WPA and WPA2 personal allow. */
    static bool isPossiblePassword(const WifiStaConfig& config) {
        switch (config.security) {
            case WifiSecurity::WPA_PSK:
            case WifiSecurity::WPA2_PSK:
            case WifiSecurity::WPA_WPA2_PSK:
                return std::strlen(config.password) >= WPA_PASSWORD_MIN_LEN;
            default:
                return true;
        }
    }

    bool linkBusy() const {
        return state_ == WifiState::CONNECTING || state_ == WifiState::CONNECTED ||
               state_ == WifiState::GOT_IP;
    }

    bool startAttempt(uint32_t nowMs) {
        state_ = WifiState::CONNECTING;
        attemptEndMs_ = nowMs + attemptMs_;
        if (scanHold_) {
            deferAttempt(nowMs);
            return true;
        }
        if (link_.connect()) return true;
        if (everUp_) {
            failure_ = WifiFailure::OTHER;
            scheduleReconnect(nowMs);
            return false;
        }
        fail(WifiFailure::OTHER, false);
        return false;
    }

    /** \brief Leaves the link idle; the next tick starts the attempt. */
    void deferAttempt(uint32_t nowMs) {
        state_ = WifiState::CONNECTING;
        retryPending_ = true;
        retryAtMs_ = nowMs;
    }

    void scheduleReconnect(uint32_t nowMs) {
        state_ = WifiState::CONNECTING;
        retryPending_ = true;
        retryAtMs_ = nowMs + reconnectDelayMs_;
        reconnectDelayMs_ = (reconnectDelayMs_ >= RECONNECT_MAX_MS / 2) ? RECONNECT_MAX_MS
                                                                       : reconnectDelayMs_ * 2;
    }

    void fail(WifiFailure cause, bool dropLink) {
        if (dropLink) {
            link_.disconnect();
            dropPending_ = true;
        }
        failure_ = cause;
        session_ = false;
        retryPending_ = false;
        state_ = WifiState::CONNECTION_FAILED;
    }

    WifiLink& link_;
    WifiState state_ = WifiState::DISCONNECTED;
    WifiFailure failure_ = WifiFailure::NONE;
    bool session_ = false;
    bool everUp_ = false;
    bool passwordless_ = false;
    bool retryPending_ = false;
    bool dropPending_ = false;
    bool scanHold_ = false;
    uint8_t retries_ = 0;
    uint32_t attemptMs_ = 0;
    uint32_t attemptEndMs_ = 0;
    uint32_t retryAtMs_ = 0;
    uint32_t reconnectDelayMs_ = RECONNECT_FIRST_MS;
};

}  // namespace cdc::hal
