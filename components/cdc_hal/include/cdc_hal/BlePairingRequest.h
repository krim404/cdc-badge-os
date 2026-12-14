#pragma once

#include <cstdint>

namespace cdc::hal {

/**
 * User interaction a BLE pairing waits for (Core Spec Vol 3, Part H, 2.3.5).
 */
enum class BlePairingMethod : uint8_t {
    NONE = 0,
    NUMERIC_COMPARISON,  ///< The user confirms that both devices show the code
    PASSKEY_DISPLAY,     ///< The user types the code shown on the badge into the peer
};

/**
 * The one BLE pairing that waits for the user. While it waits, every further
 * request is refused, and an answer counts only for the connection and code
 * the request was shown with. Free of BLE stack types; not thread-safe.
 */
class BlePairingRequest {
public:
    /**
     * Start waiting for the user on a pairing.
     * \return false when another pairing already waits; the caller refuses the new one
     */
    bool begin(uint16_t conn, BlePairingMethod method, uint32_t code) {
        if (method_ != BlePairingMethod::NONE || method == BlePairingMethod::NONE) return false;
        conn_ = conn;
        method_ = method;
        code_ = code;
        return true;
    }

    /** Whether a pairing of a connection waits for the user. */
    bool waitsOn(uint16_t conn) const {
        return method_ != BlePairingMethod::NONE && conn_ == conn;
    }

    /** Whether the pairing of a connection with this code still waits for the user. */
    bool isPending(uint16_t conn, uint32_t code) const {
        return waitsOn(conn) && code_ == code;
    }

    /**
     * Take the user's answer: ends the waiting pairing of a connection with this code.
     * \return Method of the ended pairing, or NONE when no such pairing waits
     */
    BlePairingMethod take(uint16_t conn, uint32_t code) {
        if (!isPending(conn, code)) return BlePairingMethod::NONE;
        const BlePairingMethod method = method_;
        method_ = BlePairingMethod::NONE;
        return method;
    }

    /** End the waiting pairing of a connection, if any: pairing completed, failed or link dropped. */
    void end(uint16_t conn) {
        if (conn_ == conn) method_ = BlePairingMethod::NONE;
    }

private:
    BlePairingMethod method_ = BlePairingMethod::NONE;
    uint16_t conn_ = 0;
    uint32_t code_ = 0;
};

} // namespace cdc::hal
