#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::mod_otphid {

/**
 * \brief Yubico HMAC-SHA1 challenge-response over HID feature reports.
 *
 * Implements the device side of the YubiKey slot-2 challenge-response exchange
 * that KeePassXC / ykchalresp speak over the OTP HID feature-report channel:
 *
 *  - The host writes a 70-byte Yubico frame (64-byte payload + slot + CRC16 +
 *    filler) in 8-byte feature reports, each carrying 7 data bytes plus a
 *    sequence/flag byte (`seq | SLOT_WRITE_FLAG`). \ref onSetReport reassembles
 *    the frame and validates the CRC16 (ISO13239) on the SET path.
 *  - The HMAC itself is computed by the shared `IChallengeResponder` service
 *    (the designated USB-CR entry in the 2FA module); this class never hashes.
 *    While usb_applets_locked() is true a challenge is dropped unanswered.
 *  - While the response is computed, the GET path returns the status frame
 *    without flags. When the entry requires touch, the response is withheld
 *    behind an E-Paper confirmation bound to this challenge; meanwhile GET
 *    reports `RESP_TIMEOUT_WAIT_FLAG` with the seconds left (15 s), so the
 *    host extends its wait. Closing the dialog without Y declines.
 *  - Once ready, \ref onGetReport streams the 22-byte response (20-byte digest
 *    + CRC16) as four data reports with `RESP_PENDING_FLAG` and sequence 0 to
 *    3, then one report with `RESP_PENDING_FLAG` and sequence 0 that ends the
 *    response. An unread response expires after 2 s.
 *  - `DUMMY_REPORT_WRITE` (0x8f) from the host aborts the exchange.
 *
 * Cross-task discipline (mirrors mod_2fa BLE CR): the TinyUSB feature-report
 * callbacks (\ref onSetReport, \ref onGetReport) only buffer state; all crypto,
 * UI and ServiceRegistry access happen on the main task in \ref tick.
 */
class OtpHidCr {
public:
    static OtpHidCr& instance();

    /**
     * \brief Resets all CR state and wipes its buffers (interface register
     *        and unregister, USB disconnect).
     */
    void reset();

    /**
     * \brief HID GET_FEATURE handler (TinyUSB task): status or CR readback.
     * \param buffer Destination, must hold at least 8 bytes.
     * \param reqlen Requested length.
     * \return Bytes written (8 on success, 0 otherwise).
     */
    uint16_t onGetReport(uint8_t* buffer, uint16_t reqlen);

    /**
     * \brief HID SET_FEATURE handler (TinyUSB task): challenge frame assembly.
     * \param buffer Feature-report payload.
     * \param bufsize Payload length.
     */
    void onSetReport(uint8_t const* buffer, uint16_t bufsize);

    /**
     * \brief Main-task tick: refreshes the slot-2 configuration the status
     *        frame reports, computes a pending challenge and gates on touch.
     * \param nowMs Current uptime in milliseconds.
     */
    void tick(uint32_t nowMs);

    /**
     * \brief Computes the CRC16 (ISO13239) over \p data.
     * \param data Input bytes.
     * \param len Input length.
     * \return 16-bit CRC.
     */
    static uint16_t crc16(const uint8_t* data, size_t len) {
        constexpr uint16_t kCrc16Init = 0xFFFF;
        constexpr uint16_t kCrc16PolyReflected = 0x8408;
        uint16_t crc = kCrc16Init;
        for (size_t i = 0; i < len; i++) {
            crc ^= data[i];
            for (int b = 0; b < 8; b++) {
                int lsb = crc & 1;
                crc >>= 1;
                if (lsb) crc ^= kCrc16PolyReflected;
            }
        }
        return crc;
    }

private:
    OtpHidCr() = default;

    void deliverConfirmedResponse(uint32_t requestId);
    static void onTouchConfirm(void* userData);
};

} // namespace cdc::mod_otphid
