#include "OtpApplet.h"

#include "OtpSlots.h"
#include "cdc_core/Crypto.h"
#include "cdc_core/feedback_report.h"
#include "cdc_scard/apdu.h"
#include "cdc_scard/mgmt.h"

#include <cstring>

namespace cdc::mod_2fa {

namespace {

using Result = OtpSlots::Result;

constexpr uint8_t INS_COMMAND = 0x01;
constexpr uint8_t INS_STATUS = 0x03;
constexpr uint8_t SELECT_BY_AID = 0x04;

constexpr uint8_t CMD_WRITE_1 = 0x01;
constexpr uint8_t CMD_WRITE_2 = 0x03;
constexpr uint8_t CMD_UPDATE_1 = 0x04;
constexpr uint8_t CMD_UPDATE_2 = 0x05;
constexpr uint8_t CMD_SWAP = 0x06;
constexpr uint8_t CMD_NDEF_1 = 0x08;
constexpr uint8_t CMD_NDEF_2 = 0x09;
constexpr uint8_t CMD_SERIAL = 0x10;
constexpr uint8_t CMD_OTP_CHALLENGE_1 = 0x20;
constexpr uint8_t CMD_OTP_CHALLENGE_2 = 0x28;
constexpr uint8_t CMD_HMAC_CHALLENGE_1 = 0x30;
constexpr uint8_t CMD_HMAC_CHALLENGE_2 = 0x38;

constexpr uint16_t SW_OK = 0x9000;
constexpr uint16_t SW_STORE_FAILED = 0x6581;
constexpr uint16_t SW_WRONG_LENGTH = 0x6700;
constexpr uint16_t SW_AUTH_REQUIRED = 0x6982;
constexpr uint16_t SW_NOT_SATISFIED = 0x6985;
constexpr uint16_t SW_WRONG_DATA = 0x6A80;
constexpr uint16_t SW_NOT_FOUND = 0x6A82;
constexpr uint16_t SW_NO_SPACE = 0x6A84;
constexpr uint16_t SW_WRONG_P1P2 = 0x6A86;
constexpr uint16_t SW_INS_NOT_SUPPORTED = 0x6D00;
constexpr uint16_t SW_CLA_NOT_SUPPORTED = 0x6E00;

constexpr size_t STATUS_LEN = 6;
constexpr size_t SERIAL_LEN = 4;
constexpr uint8_t SLOTS_VALID = 0x03;  // touch level bits of the slots in use

OtpConfirmFn g_confirm = nullptr;

// Programming sequence since the last SELECT, which sets it to 1, or to 0 with
// both slots empty: ykman 5 does not accept a step from 255 to 0.
uint8_t g_sequence = 0;

uint16_t status_word(Result result) {
    switch (result) {
        case Result::OK:             return SW_OK;
        case Result::MALFORMED:      return SW_WRONG_DATA;
        case Result::ACCESS_CODE:    return SW_AUTH_REQUIRED;
        case Result::NOT_CONFIGURED: return SW_NOT_FOUND;
        case Result::NOT_ALLOWED:
        case Result::UNAVAILABLE:    return SW_NOT_SATISFIED;
        case Result::FULL:           return SW_NO_SPACE;
        default:                     return SW_STORE_FAILED;
    }
}

int answer_status(uint8_t* resp, size_t resp_max) {
    const uint8_t status[STATUS_LEN] = {SCARD_YK_VERSION_MAJOR, SCARD_YK_VERSION_MINOR, SCARD_YK_VERSION_PATCH,
                                        g_sequence, OtpSlots::instance().touchLevel(), 0};
    return (int)apdu_build_response(resp, resp_max, status, sizeof(status), SW_OK);
}

int cmd_select(uint8_t* resp, size_t resp_max) {
    g_sequence = (OtpSlots::instance().touchLevel() & SLOTS_VALID) != 0 ? 1 : 0;
    return answer_status(resp, resp_max);
}

bool confirmed(OtpConfirm what, uint8_t slot) { return g_confirm && g_confirm(what, slot); }

/// Runs a change of the slots: apply(false) checks it, apply(true) stores it.
/// The user is asked in between when a slot of \p affected (bits of
/// SLOTS_VALID) is in use or the stored slots are unreadable.
template <typename Apply>
int change(feedback_op_t op, OtpConfirm what, uint8_t slot, uint8_t affected, Apply apply, uint8_t* resp,
           size_t resp_max) {
    OtpSlots& slots = OtpSlots::instance();
    Result result = apply(false);
    const bool replaces = (slots.touchLevel() & affected) != 0 || slots.unreadable();
    if (result == Result::OK && replaces && !confirmed(what, slot)) {
        result = Result::NOT_ALLOWED;
    }
    if (result == Result::OK) result = apply(true);
    feedback_report(FEEDBACK_SVC_OTP, op, result == Result::OK ? FEEDBACK_OK : FEEDBACK_FAILED);
    if (result != Result::OK) return (int)apdu_sw(resp, status_word(result));
    const bool empty = (slots.touchLevel() & SLOTS_VALID) == 0;
    g_sequence = empty && g_sequence > 0 ? 0 : (uint8_t)(g_sequence + 1);
    return answer_status(resp, resp_max);
}

int cmd_write(const apdu_t& a, uint8_t slot, bool update, uint8_t* resp, size_t resp_max) {
    if (a.lc != OtpSlots::CONFIG_LEN + OtpSlots::ACCESS_CODE_LEN) return (int)apdu_sw(resp, SW_WRONG_LENGTH);
    const uint8_t* access = a.data + OtpSlots::CONFIG_LEN;
    OtpSlots& slots = OtpSlots::instance();
    const uint8_t affected = (uint8_t)(1u << slot);
    if (update) {
        return change(FEEDBACK_OP_KEY_UPDATE, OtpConfirm::UPDATE, slot, affected,
                      [&](bool commit) { return slots.update(slot, a.data, access, commit); }, resp, resp_max);
    }
    static constexpr uint8_t kEmpty[OtpSlots::CONFIG_LEN] = {};
    const bool erase = memcmp(a.data, kEmpty, sizeof(kEmpty)) == 0;
    return change(erase ? FEEDBACK_OP_KEY_DELETE : FEEDBACK_OP_KEY_IMPORT,
                  erase ? OtpConfirm::ERASE : OtpConfirm::OVERWRITE, slot, affected,
                  [&](bool commit) { return slots.write(slot, a.data, access, commit); }, resp, resp_max);
}

int cmd_swap(const apdu_t& a, uint8_t* resp, size_t resp_max) {
    if (a.lc != OtpSlots::ACCESS_CODE_LEN) return (int)apdu_sw(resp, SW_WRONG_LENGTH);
    return change(FEEDBACK_OP_KEY_UPDATE, OtpConfirm::SWAP, 0, SLOTS_VALID,
                  [&](bool commit) { return OtpSlots::instance().swap(a.data, commit); }, resp, resp_max);
}

int cmd_challenge(const apdu_t& a, uint8_t slot, OtpKind kind, uint8_t* resp, size_t resp_max) {
    OtpSlots& slots = OtpSlots::instance();
    const bool hmac = kind == OtpKind::HMAC_CHALLENGE;
    if (hmac ? a.lc == 0 || a.lc > OtpSlots::HMAC_CHALLENGE_LEN : a.lc != OtpSlots::OTP_CHALLENGE_LEN) {
        return (int)apdu_sw(resp, SW_WRONG_LENGTH);
    }
    if (slots.kind(slot) != kind) return (int)apdu_sw(resp, SW_NOT_FOUND);
    if (slots.challengeNeedsTouch(slot) && !confirmed(OtpConfirm::CHALLENGE, slot)) {
        feedback_report(FEEDBACK_SVC_OTP, FEEDBACK_OP_CODE, FEEDBACK_FAILED);
        // KeePassXC takes 6985 for a slot that waits for touch and 6A82 for an empty one.
        return (int)apdu_sw(resp, SW_NOT_SATISFIED);
    }

    static_assert(OtpSlots::HMAC_LEN >= OtpSlots::OTP_LEN, "one buffer for both answers");
    uint8_t answer[OtpSlots::HMAC_LEN];
    uint8_t challenge[OtpSlots::HMAC_CHALLENGE_LEN] = {};
    memcpy(challenge, a.data, a.lc);
    const Result result = hmac ? slots.hmac(slot, challenge, answer) : slots.otpChallenge(slot, challenge, answer);
    crypto::wipe(challenge, sizeof(challenge));
    feedback_report_session(FEEDBACK_SVC_OTP, FEEDBACK_OP_CODE, result == Result::OK ? FEEDBACK_OK : FEEDBACK_FAILED);
    if (result != Result::OK) return (int)apdu_sw(resp, status_word(result));
    const int n = (int)apdu_build_response(resp, resp_max, answer, hmac ? OtpSlots::HMAC_LEN : OtpSlots::OTP_LEN, SW_OK);
    crypto::wipe(answer, sizeof(answer));
    return n;
}

int cmd_serial(uint8_t* resp, size_t resp_max) {
    uint8_t serial[SERIAL_LEN];
    if (!scard_mgmt_serial(serial)) return (int)apdu_sw(resp, SW_NOT_FOUND);
    return (int)apdu_build_response(resp, resp_max, serial, sizeof(serial), SW_OK);
}

int process_command(const apdu_t& a, uint8_t* resp, size_t resp_max) {
    if (a.p2 != 0) return (int)apdu_sw(resp, SW_WRONG_P1P2);
    switch (a.p1) {
        case CMD_WRITE_1:          return cmd_write(a, 0, false, resp, resp_max);
        case CMD_WRITE_2:          return cmd_write(a, 1, false, resp, resp_max);
        case CMD_UPDATE_1:         return cmd_write(a, 0, true, resp, resp_max);
        case CMD_UPDATE_2:         return cmd_write(a, 1, true, resp, resp_max);
        case CMD_SWAP:             return cmd_swap(a, resp, resp_max);
        case CMD_NDEF_1:
        case CMD_NDEF_2:           return (int)apdu_sw(resp, SW_NOT_SATISFIED);
        case CMD_SERIAL:           return cmd_serial(resp, resp_max);
        case CMD_OTP_CHALLENGE_1:  return cmd_challenge(a, 0, OtpKind::OTP_CHALLENGE, resp, resp_max);
        case CMD_OTP_CHALLENGE_2:  return cmd_challenge(a, 1, OtpKind::OTP_CHALLENGE, resp, resp_max);
        case CMD_HMAC_CHALLENGE_1: return cmd_challenge(a, 0, OtpKind::HMAC_CHALLENGE, resp, resp_max);
        case CMD_HMAC_CHALLENGE_2: return cmd_challenge(a, 1, OtpKind::HMAC_CHALLENGE, resp, resp_max);
        default:                   return (int)apdu_sw(resp, SW_WRONG_P1P2);
    }
}

int process_apdu(const uint8_t* cmd, size_t cmd_len, uint8_t* resp, size_t resp_max) {
    apdu_t a;
    if (!apdu_parse(cmd, cmd_len, &a)) return (int)apdu_sw(resp, SW_WRONG_LENGTH);
    if (a.cla != CLA_ISO7816) return (int)apdu_sw(resp, SW_CLA_NOT_SUPPORTED);
    switch (a.ins) {
        case INS_SELECT:
            return a.p1 == SELECT_BY_AID ? cmd_select(resp, resp_max) : (int)apdu_sw(resp, SW_WRONG_P1P2);
        case INS_STATUS:  return answer_status(resp, resp_max);
        case INS_COMMAND: return process_command(a, resp, resp_max);
        default:          return (int)apdu_sw(resp, SW_INS_NOT_SUPPORTED);
    }
}

// No credential authorizes a use of a slot, and an access code protects only
// against changes: the locked badge answers the status and the serial number.
bool refused_while_locked(const apdu_t* a) {
    return a->ins != INS_SELECT && a->ins != INS_STATUS && !(a->ins == INS_COMMAND && a->p1 == CMD_SERIAL);
}

}  // namespace

const scard_applet_t* otp_applet(OtpConfirmFn confirm) {
    static const uint8_t kAid[] = {0xA0, 0x00, 0x00, 0x05, 0x27, 0x20, 0x01};
    static const scard_applet_t applet = {
        "otp", kAid, sizeof(kAid), process_apdu, nullptr, refused_while_locked, FEEDBACK_SVC_OTP, 0,
    };
    g_confirm = confirm;
    return &applet;
}

}  // namespace cdc::mod_2fa
