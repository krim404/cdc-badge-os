#pragma once

/**
 * Values of the CCID functional descriptor (CCID 1.1 section 5.1) that the
 * CCID class driver and message layer (components/cdc_scard) report again at
 * runtime. TUD_CCID_DESCRIPTOR in usb_descriptors.h announces them.
 */

/** bMaxSlotIndex: a single slot with index 0. */
#define CCID_MAX_SLOT_INDEX 0

/** dwDefaultClock and dwMaximumClock in kHz, answered by GET_CLOCK_FREQUENCIES. */
#define CCID_CLOCK_KHZ 4000

/** ISO/IEC 7816-3 default clock rate conversion factor Fi (with Di = 1). */
#define CCID_DEFAULT_FI 372

/** dwDataRate and dwMaxDataRate in bps, answered by GET_DATA_RATES: 10752. */
#define CCID_DATA_RATE_BPS (CCID_CLOCK_KHZ * 1000 / CCID_DEFAULT_FI)

/**
 * dwMaxCCIDMessageLength: the 10-byte message header plus 2048 bytes of APDU.
 * The CCID driver buffers exactly this much in each direction.
 */
#define CCID_MAX_MESSAGE_LENGTH 2058
