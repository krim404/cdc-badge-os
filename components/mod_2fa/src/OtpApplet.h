/*
 * Yubico OTP applet (AID A0 00 00 05 27 20 01): programs and uses the two slots
 * of OtpSlots over the shared CCID interface, with the protocol of ykman otp.
 *
 * SELECT and READ STATUS (INS 03) answer the 6-byte status: version (3),
 * programming sequence, touch level (2, little endian). INS 01 carries the
 * command in P1:
 *
 *   01, 03  write slot 1 or 2: 52-byte configuration, 6-byte access code
 *   04, 05  update flags and access code of slot 1 or 2: same data
 *   06      swap the slots: 6-byte access code
 *   10      serial number (4 bytes)
 *   20, 28  Yubico OTP challenge to slot 1 or 2: 6 bytes in, 16 bytes out
 *   30, 38  HMAC-SHA1 challenge to slot 1 or 2: up to 64 bytes in, 20 bytes out
 *   08, 09  NDEF: refused, the badge has no NFC
 *
 * A write, update or swap that changes a slot in use needs a confirmation on
 * the badge. A write answers the new status. Hosts take it as done only when the sequence
 * went up by one, or went to 0 with both slots empty. No command types.
 */
#pragma once

#include <cstdint>

#include "cdc_scard/applet.h"

namespace cdc::mod_2fa {

/// What a confirmation on the badge is for.
enum class OtpConfirm : uint8_t { CHALLENGE, ERASE, OVERWRITE, UPDATE, SWAP };

/** \brief Asks the user to allow \p what for \p slot (0 or 1, ignored for SWAP) and waits for the answer. */
using OtpConfirmFn = bool (*)(OtpConfirm what, uint8_t slot);

/** \brief The applet; \p confirm is called on the CCID worker under the dispatcher lock. */
const scard_applet_t* otp_applet(OtpConfirmFn confirm);

}  // namespace cdc::mod_2fa
