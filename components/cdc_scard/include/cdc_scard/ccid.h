/*
 * USB CCID (Chip Card Interface Device) for CDC Badge
 *
 * Based on pico-openpgp (https://github.com/polhenarejos/pico-openpgp)
 * Original: Copyright (c) 2022 Pol Henarejos, AGPLv3
 *
 * CCID Class: 0x0B (Smart Card)
 */

#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// CCID USB Class
#define USB_CLASS_CCID          0x0B

// CCID Class-Specific Requests (CCID 1.10 §5.3)
#define CCID_REQ_ABORT                  0x01
#define CCID_REQ_GET_CLOCK_FREQUENCIES  0x02
#define CCID_REQ_GET_DATA_RATES         0x03

// CCID Message Types (PC to Reader)
#define CCID_PC_TO_RDR_ICC_POWER_ON     0x62
#define CCID_PC_TO_RDR_ICC_POWER_OFF    0x63
#define CCID_PC_TO_RDR_GET_SLOT_STATUS  0x65
#define CCID_PC_TO_RDR_XFR_BLOCK        0x6F
#define CCID_PC_TO_RDR_GET_PARAMETERS   0x6C
#define CCID_PC_TO_RDR_RESET_PARAMETERS 0x6D
#define CCID_PC_TO_RDR_SET_PARAMETERS   0x61
#define CCID_PC_TO_RDR_SECURE           0x69
#define CCID_PC_TO_RDR_ESCAPE           0x6B
#define CCID_PC_TO_RDR_SET_DATA_RATE_AND_CLOCK_FREQUENCY 0x73
#define CCID_PC_TO_RDR_ABORT            0x72

// CCID Message Types (Reader to PC)
#define CCID_RDR_TO_PC_DATA_BLOCK       0x80
#define CCID_RDR_TO_PC_SLOT_STATUS      0x81
#define CCID_RDR_TO_PC_PARAMETERS       0x82
#define CCID_RDR_TO_PC_ESCAPE           0x83
#define CCID_RDR_TO_PC_DATA_RATE_AND_CLOCK_FREQUENCY 0x84

// CCID Slot Status
#define CCID_ICC_PRESENT_ACTIVE         0x00
#define CCID_ICC_PRESENT_INACTIVE       0x01
#define CCID_ICC_NOT_PRESENT            0x02

// CCID Command Status
#define CCID_CMD_STATUS_OK              0x00
#define CCID_CMD_STATUS_FAILED          0x40
#define CCID_CMD_STATUS_TIME_EXT        0x80

// CCID Error Codes
#define CCID_ERROR_CMD_ABORTED          0xFF
#define CCID_ERROR_ICC_MUTE             0xFE
#define CCID_ERROR_XFR_PARITY_ERROR     0xFD
#define CCID_ERROR_XFR_OVERRUN          0xFC
#define CCID_ERROR_HW_ERROR             0xFB
#define CCID_ERROR_CMD_NOT_SUPPORTED    0x00

#define CCID_HEADER_SIZE                10

// Historical bytes of the ATR (ISO/IEC 7816-4 section 8.1.1), also served as
// OpenPGP DO 5F52.
#define CCID_HISTORICAL_BYTES \
    0x00,                   /* Category indicator: status indicator in the last 3 bytes */ \
    0x31, 0xC5,             /* Card service data: selection by full and partial DF name, card without MF */ \
    0x73, 0xC0, 0x01, 0x80, /* Card capabilities: selection by full and partial DF name, command chaining */ \
    0x05, 0x90, 0x00        /* Status indicator: life cycle operational (activated), SW 9000 */

// CCID Message Header (10 bytes)
typedef struct __attribute__((packed)) {
    uint8_t  bMessageType;
    uint32_t dwLength;
    uint8_t  bSlot;
    uint8_t  bSeq;
    uint8_t  bSpecific[3];
} ccid_header_t;

// Initialize CCID interface
bool ccid_init(void);

// Process incoming CCID message
// Returns response length, or -1 when the arguments are unusable or the
// response does not fit in resp_max
int ccid_process_message(const uint8_t *msg, size_t msg_len,
                         uint8_t *resp, size_t resp_max);

// Takes the virtual card out of the slot for ms milliseconds: the next message
// resets the card, and until the time is over the slot reports "no card". Safe
// to call from any task.
void ccid_remove_card(uint32_t ms);

// USB bus reset: the card becomes inactive, every applet is reset and a
// pending abort procedure ends
void ccid_bus_reset(void);

// Time extension request for the command in msg (CCID 1.1 section 6.2.1):
// bmCommandStatus 2, bError the BWT multiplier. Returns the response length,
// or -1 when it does not fit in resp_max.
int ccid_time_extension(const uint8_t *msg, uint8_t *resp, size_t resp_max);

// The abort procedure of CCID 1.1 section 5.3.1 consists of the class request
// ABORT and the message PC_to_RDR_Abort with the same bSlot and bSeq. Both
// functions below and ccid_abort_pending run on the USB device task.

// Class request ABORT. Returns false when bSlot names no slot.
bool ccid_abort_request(uint8_t slot, uint8_t seq);

// Bulk side of the abort procedure for a message of at least the header
// size: answers PC_to_RDR_Abort with RDR_to_PC_SlotStatus, and every other
// message with "command failed", CMD_ABORTED while an ABORT request waits for
// its PC_to_RDR_Abort. Returns the response length, 0 when the message goes to
// ccid_process_message, or -1 when the response does not fit in resp_max.
int ccid_abort_check(const uint8_t *msg, uint8_t *resp, size_t resp_max);

// True while an ABORT request waits for its PC_to_RDR_Abort.
bool ccid_abort_pending(void);

// Get ATR (Answer To Reset)
const uint8_t* ccid_get_atr(size_t *len);

// Largest command APDU one CCID message carries, in bytes.
size_t ccid_max_apdu_length(void);

// Largest response APDU (data and SW) one CCID message carries, in bytes.
size_t ccid_max_response_apdu_length(void);

// Card present status
bool ccid_card_present(void);

#ifdef __cplusplus
}
#endif

