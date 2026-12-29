/**
 * \brief USB CCID (Chip Card Interface Device) message layer for the applet
 *        dispatcher (see cdc_scard/applet.h).
 *
 * Based on pico-openpgp (https://github.com/polhenarejos/pico-openpgp).
 * Original project copyright: Pol Henarejos, AGPLv3.
 *
 * The single slot holds the virtual card, except while ccid_remove_card()
 * takes it out. It is inactive after enumeration and USB bus reset, active from PC_to_RDR_IccPowerOn until
 * PC_to_RDR_IccPowerOff. ccid_process_message runs on the CCID worker task;
 * time extension requests and the abort procedure run on the USB device task
 * (see ccid_driver.cpp). The CCID functional descriptor actually enumerated
 * lives in components/usb_badge/usb_descriptors.h (TUD_CCID_DESCRIPTOR); the
 * values it shares with this layer come from usb_badge/ccid_descriptor.h.
 */

#include "cdc_scard/ccid.h"
#include "cdc_scard/applet.h"
#include "usb_badge/ccid_descriptor.h"
#include "cdc_log.h"
#include <string.h>
#include <stdio.h>
#include <atomic>
#include <esp_timer.h>

static const char *TAG = "CCID";

// Positions of the ATR bytes that GetParameters reports (ISO/IEC 7816-3 8.2).
#define ATR_T0_INDEX    1
#define ATR_TA1_INDEX   2
#define ATR_TC1_INDEX   3
#define ATR_TA3_INDEX   6
#define ATR_TB3_INDEX   7

// T0 low nibble: number of historical bytes.
#define ATR_T0_HISTORICAL_COUNT_MASK 0x0F

/**
 * \brief ATR (Answer To Reset) of the virtual card, ISO/IEC 7816-3 section 8.
 */
static constexpr uint8_t ATR[] = {
    0x3B,                   // TS: direct convention
    0xDA,                   // T0: TA1, TC1, TD1 present, 10 historical bytes
    0x18,                   // TA1: Fi=372, Di=12
    0xFF,                   // TC1: N=255 (minimum character guard time)
    0x81,                   // TD1: TD2 present, T=1
    0xB1,                   // TD2: TA3, TB3, TD3 present, T=1
    0xFE,                   // TA3: IFSC=254
    0x75,                   // TB3: BWI=7, CWI=5
    0x1F,                   // TD3: TA4 present, T=15
    0x03,                   // TA4: class A and B (5 V, 3 V), clock stop not supported
    CCID_HISTORICAL_BYTES,
    0xC9                    // TCK
};

static constexpr uint8_t HISTORICAL_BYTES[] = {CCID_HISTORICAL_BYTES};

/**
 * \brief XOR of T0 through TCK; zero for a valid TCK (ISO/IEC 7816-3 8.2.5).
 */
static constexpr uint8_t atr_check_xor(void) {
    uint8_t x = 0;
    for (size_t i = ATR_T0_INDEX; i < sizeof(ATR); i++) {
        x ^= ATR[i];
    }
    return x;
}

static_assert(atr_check_xor() == 0, "ATR TCK does not match");
static_assert((ATR[ATR_T0_INDEX] & ATR_T0_HISTORICAL_COUNT_MASK) == sizeof(HISTORICAL_BYTES),
              "T0 does not count the historical bytes");

// bmTCCKST1: LRC checksum, direct convention (CCID 1.1 section 6.1.7).
#define CCID_T1_TCCKS_LRC_DIRECT 0x10
// bProtocolNum of the T=1 protocol data structure.
#define CCID_PROTOCOL_T1 0x01

/**
 * \brief abProtocolDataStructure for T=1 (CCID 1.1 section 6.1.7), from the ATR.
 */
static const uint8_t T1_PARAMETERS[] = {
    ATR[ATR_TA1_INDEX],        // bmFindexDindex
    CCID_T1_TCCKS_LRC_DIRECT,  // bmTCCKST1
    ATR[ATR_TC1_INDEX],        // bGuardTimeT1
    ATR[ATR_TB3_INDEX],        // bmWaitingIntegersT1
    0x00,                      // bClockStop: stopping the clock is not allowed
    ATR[ATR_TA3_INDEX],        // bIFSC
    0x00                       // bNadValue
};

// bError values naming the rejected message field by its offset (CCID 1.1
// section 6.2.6).
#define CCID_ERROR_OFFSET_DWLENGTH          1
#define CCID_ERROR_OFFSET_BSLOT             5
#define CCID_ERROR_OFFSET_WLEVEL_PARAMETER  8

// bError of a time extension request: one more block waiting time.
#define CCID_TIME_EXTENSION_BWT_MULTIPLIER  1

static bool initialized = false;
// Written by the CCID worker task, read by the USB device task.
static std::atomic<bool> icc_active{false};

// Virtual card removal (ccid_remove_card), set by the main task: end of the
// removal in microseconds since boot, and whether the card reset is due.
static std::atomic<int64_t> card_out_until_us{0};
static std::atomic<bool> card_out_reset{false};

// Abort procedure state, owned by the USB device task: an ABORT request waits
// for its PC_to_RDR_Abort, or a PC_to_RDR_Abort was answered before its ABORT
// request.
static bool abort_pending = false;
static bool abort_answered = false;
static uint8_t abort_seq = 0;

/**
 * \brief Initializes the CCID transport.
 *
 * Applets are registered separately via scard_register_applet() before
 * this is called.
 * \return `true` if initialization succeeded.
 */
extern "C" bool ccid_driver_start(void);

bool ccid_init(void) {
    if (!ccid_driver_start()) {
        return false;
    }

    initialized = true;
    LOG_I(TAG, "CCID initialized");
    return true;
}

size_t ccid_max_apdu_length(void) {
    return CCID_MAX_MESSAGE_LENGTH - CCID_HEADER_SIZE;
}

size_t ccid_max_response_apdu_length(void) {
    return CCID_MAX_RESPONSE_LENGTH - CCID_HEADER_SIZE;
}

/**
 * \brief Returns pointer and length of ATR bytes.
 * \param len Optional output receiving ATR length.
 * \return Pointer to static ATR buffer.
 */
const uint8_t* ccid_get_atr(size_t *len) {
    if (len) {
        *len = sizeof(ATR);
    }
    return ATR;
}

/**
 * \brief Returns whether virtual CCID card is available.
 * \return `true` if CCID/OpenPGP stack is initialized.
 */
bool ccid_card_present(void) {
    return initialized;
}

/**
 * \brief Card reset on USB bus reset: deactivates the card, resets every
 *        applet and ends a pending abort procedure.
 */
void ccid_bus_reset(void) {
    scard_reset();
    icc_active = false;
    abort_pending = false;
    abort_answered = false;
}

void ccid_remove_card(uint32_t ms) {
    card_out_until_us = esp_timer_get_time() + static_cast<int64_t>(ms) * 1000;
    card_out_reset = true;
}

/**
 * \brief Returns bmICCStatus of the slot.
 */
static uint8_t ccid_icc_status(void) {
    if (esp_timer_get_time() < card_out_until_us) {
        return CCID_ICC_NOT_PRESENT;
    }
    return icc_active ? CCID_ICC_PRESENT_ACTIVE : CCID_ICC_PRESENT_INACTIVE;
}

/**
 * \brief Returns the RDR_to_PC message type that answers a PC_to_RDR message (CCID 1.1 section 6.2).
 */
static uint8_t ccid_response_type(uint8_t msg_type) {
    switch (msg_type) {
        case CCID_PC_TO_RDR_ICC_POWER_ON:
        case CCID_PC_TO_RDR_XFR_BLOCK:
        case CCID_PC_TO_RDR_SECURE:
            return CCID_RDR_TO_PC_DATA_BLOCK;
        case CCID_PC_TO_RDR_GET_PARAMETERS:
        case CCID_PC_TO_RDR_RESET_PARAMETERS:
        case CCID_PC_TO_RDR_SET_PARAMETERS:
            return CCID_RDR_TO_PC_PARAMETERS;
        case CCID_PC_TO_RDR_ESCAPE:
            return CCID_RDR_TO_PC_ESCAPE;
        case CCID_PC_TO_RDR_SET_DATA_RATE_AND_CLOCK_FREQUENCY:
            return CCID_RDR_TO_PC_DATA_RATE_AND_CLOCK_FREQUENCY;
        default:
            return CCID_RDR_TO_PC_SLOT_STATUS;
    }
}

/**
 * \brief Writes one response message.
 * \param resp Output response buffer.
 * \param resp_max Output buffer capacity.
 * \param cmd Header of the command being answered (bSlot and bSeq are echoed).
 * \param status bmICCStatus combined with bmCommandStatus.
 * \param error bError.
 * \param data Response data copied behind the header, or NULL when it is
 *        already in place.
 * \param data_len Response data length.
 * \return Response length, or -1 when it exceeds `resp_max`.
 */
static int ccid_reply(uint8_t *resp, size_t resp_max, const ccid_header_t *cmd,
                      uint8_t status, uint8_t error, const uint8_t *data, size_t data_len) {
    if (resp_max < CCID_HEADER_SIZE || data_len > resp_max - CCID_HEADER_SIZE) {
        LOG_E(TAG, "Response of %zu bytes exceeds %zu", data_len, resp_max);
        return -1;
    }
    const uint8_t type = ccid_response_type(cmd->bMessageType);
    resp[0] = type;
    resp[1] = data_len & 0xFF;
    resp[2] = (data_len >> 8) & 0xFF;
    resp[3] = (data_len >> 16) & 0xFF;
    resp[4] = (data_len >> 24) & 0xFF;
    resp[5] = cmd->bSlot;
    resp[6] = cmd->bSeq;
    resp[7] = status;
    resp[8] = error;
    // bProtocolNum for parameters; bChainParameter "complete", bClockStatus
    // "running" or RFU for the other types.
    resp[9] = (type == CCID_RDR_TO_PC_PARAMETERS) ? CCID_PROTOCOL_T1 : 0;
    if (data) {
        memcpy(resp + CCID_HEADER_SIZE, data, data_len);
    }
    return (int)(CCID_HEADER_SIZE + data_len);
}

/**
 * \brief Answers a command with "command failed".
 * \param icc_status bmICCStatus to report.
 * \param error bError.
 */
static int ccid_fail(uint8_t *resp, size_t resp_max, const ccid_header_t *cmd,
                     uint8_t icc_status, uint8_t error) {
    return ccid_reply(resp, resp_max, cmd, icc_status | CCID_CMD_STATUS_FAILED, error, NULL, 0);
}

/**
 * \brief Builds a time extension request for the command in `msg`.
 */
int ccid_time_extension(const uint8_t *msg, uint8_t *resp, size_t resp_max) {
    return ccid_reply(resp, resp_max, (const ccid_header_t *)msg,
                      ccid_icc_status() | CCID_CMD_STATUS_TIME_EXT,
                      CCID_TIME_EXTENSION_BWT_MULTIPLIER, NULL, 0);
}

/**
 * \brief Class request ABORT: starts the abort procedure, or completes it
 *        when PC_to_RDR_Abort with the same bSeq was answered before.
 */
bool ccid_abort_request(uint8_t slot, uint8_t seq) {
    if (slot > CCID_MAX_SLOT_INDEX) {
        return false;
    }
    abort_pending = !(abort_answered && seq == abort_seq);
    abort_answered = false;
    abort_seq = seq;
    return true;
}

/**
 * \brief Answers the messages the abort procedure owns (see ccid.h).
 */
int ccid_abort_check(const uint8_t *msg, uint8_t *resp, size_t resp_max) {
    const ccid_header_t *hdr = (const ccid_header_t *)msg;
    if (hdr->bSlot > CCID_MAX_SLOT_INDEX) {
        return 0;
    }
    if (hdr->bMessageType == CCID_PC_TO_RDR_ABORT) {
        abort_answered = !(abort_pending && hdr->bSeq == abort_seq);
        abort_pending = false;
        abort_seq = hdr->bSeq;
        return ccid_reply(resp, resp_max, hdr, ccid_icc_status(), 0, NULL, 0);
    }
    abort_answered = false;
    if (abort_pending) {
        return ccid_fail(resp, resp_max, hdr, ccid_icc_status(), CCID_ERROR_CMD_ABORTED);
    }
    return 0;
}

bool ccid_abort_pending(void) {
    return abort_pending;
}

/**
 * \brief Handles PC_to_RDR_XfrBlock: one complete APDU to the applet dispatcher.
 */
static int ccid_xfr_block(const ccid_header_t *hdr, const uint8_t *msg, size_t msg_len,
                          uint8_t *resp, size_t resp_max) {
    if (!icc_active) {
        return ccid_fail(resp, resp_max, hdr, CCID_ICC_PRESENT_INACTIVE, CCID_ERROR_ICC_MUTE);
    }

    // Every message carries a whole APDU (wLevelParameter 0000, CCID 1.1
    // section 6.1.4): dwMaxCCIDMessageLength covers the largest APDU accepted.
    if (hdr->bSpecific[1] != 0 || hdr->bSpecific[2] != 0) {
        LOG_E(TAG, "XFR seq=%u wLevelParameter %02X%02X not supported",
              hdr->bSeq, hdr->bSpecific[2], hdr->bSpecific[1]);
        return ccid_fail(resp, resp_max, hdr, CCID_ICC_PRESENT_ACTIVE,
                         CCID_ERROR_OFFSET_WLEVEL_PARAMETER);
    }

    // Subtractive comparison prevents integer overflow when dwLength is
    // attacker-controlled.
    const uint32_t apdu_len = hdr->dwLength;
    if (apdu_len > (uint32_t)(msg_len - CCID_HEADER_SIZE)) {
        LOG_E(TAG, "XFR length invalid (apdu=%u msg=%zu)", apdu_len, msg_len);
        return ccid_fail(resp, resp_max, hdr, CCID_ICC_PRESENT_ACTIVE, CCID_ERROR_OFFSET_DWLENGTH);
    }

    const uint8_t *apdu_data = msg + CCID_HEADER_SIZE;
    uint8_t *resp_data = resp + CCID_HEADER_SIZE;
    int resp_len = scard_dispatch_apdu(apdu_data, apdu_len,
                                       resp_data, resp_max - CCID_HEADER_SIZE);
    if (resp_len < 0) {
        return ccid_fail(resp, resp_max, hdr, CCID_ICC_PRESENT_ACTIVE, CCID_ERROR_HW_ERROR);
    }

    // One-line summary per APDU. INS = byte 1 of the APDU, SW = last two response bytes.
    const uint16_t sw = ((uint16_t)resp_data[resp_len - 2] << 8) | resp_data[resp_len - 1];
    LOG_I(TAG, "XFR seq=%u INS=0x%02X in=%uB out=%dB sw=%04X",
          hdr->bSeq, apdu_len >= 2 ? apdu_data[1] : 0, apdu_len, resp_len, sw);

    return ccid_reply(resp, resp_max, hdr, CCID_ICC_PRESENT_ACTIVE, 0, NULL, (size_t)resp_len);
}

/**
 * \brief Processes one incoming CCID message and writes corresponding response.
 * \param msg Incoming CCID message bytes.
 * \param msg_len Incoming message length.
 * \param resp Output response buffer.
 * \param resp_max Output buffer capacity.
 * \return Response length in bytes, or -1 on unusable arguments or a response
 *         that does not fit in `resp_max`.
 */
int ccid_process_message(const uint8_t *msg, size_t msg_len,
                         uint8_t *resp, size_t resp_max) {
    if (!msg || msg_len < CCID_HEADER_SIZE || !resp || resp_max < CCID_HEADER_SIZE) {
        LOG_E(TAG, "Invalid parameters: msg_len=%zu resp_max=%zu", msg_len, resp_max);
        return -1;
    }

    const ccid_header_t *hdr = (const ccid_header_t *)msg;

    if (hdr->bSlot > CCID_MAX_SLOT_INDEX) {
        return ccid_fail(resp, resp_max, hdr, CCID_ICC_NOT_PRESENT, CCID_ERROR_OFFSET_BSLOT);
    }

    if (card_out_reset.exchange(false)) {
        scard_reset();
        icc_active = false;
    }
    if (ccid_icc_status() == CCID_ICC_NOT_PRESENT) {
        const bool status = hdr->bMessageType == CCID_PC_TO_RDR_GET_SLOT_STATUS ||
                            hdr->bMessageType == CCID_PC_TO_RDR_ICC_POWER_OFF;
        return status ? ccid_reply(resp, resp_max, hdr, CCID_ICC_NOT_PRESENT, 0, NULL, 0)
                      : ccid_fail(resp, resp_max, hdr, CCID_ICC_NOT_PRESENT, CCID_ERROR_ICC_MUTE);
    }

    switch (hdr->bMessageType) {
        case CCID_PC_TO_RDR_ICC_POWER_ON:
            // Virtual card power cycle: selection and PIN state must not
            // survive it.
            scard_reset();
            icc_active = true;
            return ccid_reply(resp, resp_max, hdr, CCID_ICC_PRESENT_ACTIVE, 0, ATR, sizeof(ATR));

        case CCID_PC_TO_RDR_ICC_POWER_OFF:
            scard_reset();
            icc_active = false;
            return ccid_reply(resp, resp_max, hdr, CCID_ICC_PRESENT_INACTIVE, 0, NULL, 0);

        case CCID_PC_TO_RDR_GET_SLOT_STATUS:
            return ccid_reply(resp, resp_max, hdr, ccid_icc_status(), 0, NULL, 0);

        case CCID_PC_TO_RDR_XFR_BLOCK:
            return ccid_xfr_block(hdr, msg, msg_len, resp, resp_max);

        case CCID_PC_TO_RDR_GET_PARAMETERS:
        case CCID_PC_TO_RDR_RESET_PARAMETERS:
            return ccid_reply(resp, resp_max, hdr, ccid_icc_status(), 0,
                              T1_PARAMETERS, sizeof(T1_PARAMETERS));

        default:
            LOG_W(TAG, "Unsupported CCID type 0x%02X seq=%u", hdr->bMessageType, hdr->bSeq);
            return ccid_fail(resp, resp_max, hdr, ccid_icc_status(), CCID_ERROR_CMD_NOT_SUPPORTED);
    }
}
