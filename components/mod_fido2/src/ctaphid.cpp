/**
 * \file
 * \brief CTAPHID transport layer for USB HID framed CTAP2/U2F traffic.
 */

#include "mod_fido2/ctaphid.h"
#include "mod_fido2/ctap2.h"
#include "mod_fido2/fido2.h"
#include "mod_fido2/u2f.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_log.h"
#include "cdc_core/feature_flags.h"
#include "cdc_core/HostOperation.h"
#include <esp_attr.h>
#include <esp_timer.h>

namespace cdc::mod_fido2 {
    // USB transport callback implemented in Fido2Module.cpp.
    bool fido2_usb_write(const uint8_t* buffer);
}
using cdc::mod_fido2::fido2_usb_write;
#include <string.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

static const char* TAG = "CTAPHID";

/** \brief Enable verbose packet-level debug logging when feature flags allow it. */

#ifndef CTAPHID_DEBUG_PACKETS
#define CTAPHID_DEBUG_PACKETS       DEBUG_MODE  // Controlled by feature_flags.h
#endif
#define CTAPHID_MSG_TIMEOUT_MS      500     // Message assembly timeout
#define CTAPHID_MAX_CHANNELS        8       // Max concurrent channels
#define CTAPHID_INIT_NONCE_SIZE     8       // CTAPHID_INIT request payload
#define CTAPHID_INIT_RESPONSE_SIZE  17      // nonce, CID, version and capability bytes

/** \brief CID of the CTAPHID_CBOR request being processed, 0 while none is; read by the USB device task. */
static std::atomic<uint32_t> s_cbor_cid{0};

/** \brief Set by the USB device task when the host cancels the running request. */
static std::atomic<bool> s_cancelled{false};

/** \brief Message and response buffers located in PSRAM to save internal RAM. */
EXT_RAM_BSS_ATTR static uint8_t s_msg_buffers[CTAPHID_MAX_CHANNELS][CTAPHID_MAX_MSG_SIZE];
EXT_RAM_BSS_ATTR static uint8_t s_response_buffers[CTAPHID_MAX_CHANNELS][CTAPHID_MAX_MSG_SIZE];

static struct {
    bool initialized;
    uint32_t next_cid;                      // Next channel ID to allocate
    ctaphid_channel_t channels[CTAPHID_MAX_CHANNELS];
    SemaphoreHandle_t mutex;
    uint32_t current_cid;                   // CID of active transaction
    uint8_t response_rr_index;              // Round-robin cursor over channels
    ctaphid_channel_t *tx_channel;          // Response being sent, kept until complete
} g_ctaphid = {};

/** \brief ctap_transport_t of the HID transport: the running request is the one of current_cid. */
static void hid_keepalive(uint8_t status) { ctaphid_send_keepalive(g_ctaphid.current_cid, status); }
static bool hid_cancelled(void) { return s_cancelled.load(); }
static const ctap_transport_t s_hid_transport = {hid_keepalive, hid_cancelled, fido2_transport_valid};

/**
 * \brief Returns the channel record for a given channel identifier.
 * \param cid CTAPHID channel identifier.
 * \return Pointer to the channel entry, or `NULL` when not found.
 */
static ctaphid_channel_t *find_channel(uint32_t cid) {
    if (cid == 0) return NULL;
    for (int i = 0; i < CTAPHID_MAX_CHANNELS; i++) {
        if (g_ctaphid.channels[i].cid == cid) {
            return &g_ctaphid.channels[i];
        }
    }
    return NULL;
}

/**
 * \brief Returns the CTAPHID clock in milliseconds.
 */
static uint32_t now_ms(void) {
    return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

/**
 * \brief Wires per-channel scratch and response buffers for a freshly assigned slot.
 * \param index Channel-array index.
 * \param cid CTAPHID channel identifier to assign.
 */
static void init_channel_slot(int index, uint32_t cid) {
    ctaphid_channel_t *ch = &g_ctaphid.channels[index];
    ch->cid = cid;
    ch->active = false;
    ch->last_activity = now_ms();
    ch->buffer = s_msg_buffers[index];
    ch->buffer_size = CTAPHID_MAX_MSG_SIZE;
    ch->response_buffer = s_response_buffers[index];
    ch->response_buffer_size = CTAPHID_MAX_MSG_SIZE;
    ch->response_len = 0;
    ch->response_offset = 0;
    ch->response_cmd = 0;
    ch->response_pending = false;
}

/**
 * \brief Frees every slot; each keeps its message and response buffer.
 */
static void clear_channels(void) {
    for (int i = 0; i < CTAPHID_MAX_CHANNELS; i++) {
        init_channel_slot(i, 0);
    }
}

/**
 * \brief Assigns a channel slot to a new channel identifier.
 *
 * Takes a free slot, otherwise the least recently used channel without a
 * message in assembly or a pending response.
 *
 * \param cid CTAPHID channel identifier to allocate.
 * \return Pointer to the allocated channel entry, or `NULL` when no slot is available.
 */
static ctaphid_channel_t *alloc_channel(uint32_t cid) {
    // Find free slot
    for (int i = 0; i < CTAPHID_MAX_CHANNELS; i++) {
        if (g_ctaphid.channels[i].cid == 0) {
            init_channel_slot(i, cid);
            return &g_ctaphid.channels[i];
        }
    }

    // All channels full - evict oldest inactive channel
    int oldest_idx = -1;
    uint32_t oldest_time = UINT32_MAX;
    for (int i = 0; i < CTAPHID_MAX_CHANNELS; i++) {
        if (!g_ctaphid.channels[i].active &&
            !g_ctaphid.channels[i].response_pending &&
            g_ctaphid.channels[i].last_activity < oldest_time) {
            oldest_time = g_ctaphid.channels[i].last_activity;
            oldest_idx = i;
        }
    }

    if (oldest_idx >= 0) {
        LOG_W(TAG, "Evicting oldest channel 0x%08lX", g_ctaphid.channels[oldest_idx].cid);
        init_channel_slot(oldest_idx, cid);
        return &g_ctaphid.channels[oldest_idx];
    }

    return NULL;  // All channels actively in use
}

/**
 * \brief Allocates the next non-broadcast CTAPHID channel identifier.
 * \return Newly allocated channel identifier.
 */
static uint32_t allocate_cid(void) {
    // Skip 0 (sentinel for unused slot), the broadcast CID and CIDs in use.
    uint32_t cid;
    do {
        cid = g_ctaphid.next_cid++;
    } while (cid == 0 || cid == CTAPHID_BROADCAST_CID || find_channel(cid));
    return cid;
}

/**
 * \brief Builds a CTAPHID initialization packet.
 * \param packet Destination buffer for the 64-byte HID packet.
 * \param cid CTAPHID channel identifier.
 * \param cmd CTAPHID command byte without the init bit.
 * \param bcnt Total message byte count.
 * \param data Optional payload pointer.
 * \param data_len Number of payload bytes available in `data`.
 */
static void build_init_packet(uint8_t *packet, uint32_t cid, uint8_t cmd,
                               uint16_t bcnt, const uint8_t *data, uint16_t data_len) {
    memset(packet, 0, CTAPHID_PACKET_SIZE);

    // Header
    packet[0] = (cid >> 24) & 0xFF;
    packet[1] = (cid >> 16) & 0xFF;
    packet[2] = (cid >> 8) & 0xFF;
    packet[3] = cid & 0xFF;
    packet[4] = cmd | 0x80;  // Init packet has bit 7 set
    packet[5] = (bcnt >> 8) & 0xFF;
    packet[6] = bcnt & 0xFF;

    // Data
    if (data && data_len > 0) {
        uint16_t copy = (data_len > CTAPHID_INIT_DATA) ? CTAPHID_INIT_DATA : data_len;
        memcpy(packet + 7, data, copy);
    }
}

/**
 * \brief Builds a CTAPHID continuation packet.
 * \param packet Destination buffer for the 64-byte HID packet.
 * \param cid CTAPHID channel identifier.
 * \param seq Continuation sequence number.
 * \param data Optional payload pointer.
 * \param data_len Number of payload bytes available in `data`.
 */
static void build_cont_packet(uint8_t *packet, uint32_t cid, uint8_t seq,
                               const uint8_t *data, uint16_t data_len) {
    memset(packet, 0, CTAPHID_PACKET_SIZE);

    // Header
    packet[0] = (cid >> 24) & 0xFF;
    packet[1] = (cid >> 16) & 0xFF;
    packet[2] = (cid >> 8) & 0xFF;
    packet[3] = cid & 0xFF;
    packet[4] = seq & 0x7F;  // Continuation packet has bit 7 clear

    // Data
    if (data && data_len > 0) {
        uint16_t copy = (data_len > CTAPHID_CONT_DATA) ? CTAPHID_CONT_DATA : data_len;
        memcpy(packet + 5, data, copy);
    }
}

/**
 * \brief Stores a command response so it can be packetized and read out later.
 * \param cid Channel identifier for the response.
 * \param cmd CTAPHID response command.
 * \param data Optional response payload pointer.
 * \param len Number of payload bytes.
 */
static void prepare_response(uint32_t cid, uint8_t cmd, const uint8_t *data, uint16_t len) {
    ctaphid_channel_t *ch = find_channel(cid);
    if (!ch) {
        LOG_W(TAG, "prepare_response: no channel for CID 0x%08lX", cid);
        return;
    }
    ch->response_cid = cid;
    ch->response_cmd = cmd;
    if (data && len > 0) {
        if (len > ch->response_buffer_size) {
            LOG_E(TAG, "Response too large: %u > %u", len, ch->response_buffer_size);
            len = ch->response_buffer_size;
        }
        memcpy(ch->response_buffer, data, len);
    }
    ch->response_len = len;
    ch->response_offset = 0;
    ch->response_pending = true;
    if (cmd == CTAPHID_CBOR && len > 0) {
        LOG_I(TAG, "Prepared CBOR response len=%u status=0x%02X", len, data[0]);
    }
}

/**
 * \brief Stores a response on the given channel slot but addressed to a different CID.
 * \param ch Channel slot that holds the response buffer.
 * \param send_cid CTAPHID identifier that should appear on outgoing packets.
 * \param cmd CTAPHID response command.
 * \param data Optional response payload pointer.
 * \param len Number of payload bytes.
 */
static void prepare_response_on(ctaphid_channel_t *ch, uint32_t send_cid, uint8_t cmd,
                                const uint8_t *data, uint16_t len) {
    if (!ch) return;
    ch->response_cid = send_cid;
    ch->response_cmd = cmd;
    if (data && len > 0) {
        if (len > ch->response_buffer_size) {
            LOG_E(TAG, "Response too large: %u > %u", len, ch->response_buffer_size);
            len = ch->response_buffer_size;
        }
        memcpy(ch->response_buffer, data, len);
    }
    ch->response_len = len;
    ch->response_offset = 0;
    ch->response_pending = true;
}

/**
 * \brief Handles CTAPHID INIT (CTAP 2.1 11.2.9.1.3).
 *
 * On the broadcast CID it allocates a new channel and answers on the broadcast
 * CID. On an allocated CID it resynchronizes: the channel's transaction and
 * pending response are discarded and the same CID is answered. Any other CID
 * gets ERR_INVALID_CHANNEL.
 *
 * \param cid Source channel identifier from the request.
 * \param bcnt Declared payload length.
 * \param data Payload of the initialization packet.
 */
static void handle_init(uint32_t cid, uint16_t bcnt, const uint8_t *data) {
    if (bcnt != CTAPHID_INIT_NONCE_SIZE) {
        ctaphid_send_error(cid, CTAPHID_ERR_INVALID_LEN);
        return;
    }

    ctaphid_channel_t *ch;
    uint32_t new_cid;
    if (cid == CTAPHID_BROADCAST_CID) {
        new_cid = allocate_cid();
        ch = alloc_channel(new_cid);
        if (!ch) {
            ctaphid_send_error(cid, CTAPHID_ERR_OTHER);
            return;
        }
    } else {
        ch = find_channel(cid);
        if (!ch) {
            ctaphid_send_error(cid, CTAPHID_ERR_INVALID_CHANNEL);
            return;
        }
        new_cid = cid;
        ch->active = false;
        ch->offset = 0;
        ch->response_pending = false;
        if (g_ctaphid.tx_channel == ch) g_ctaphid.tx_channel = NULL;
        ch->last_activity = now_ms();
    }

    uint8_t response[CTAPHID_INIT_RESPONSE_SIZE];
    memcpy(response, data, CTAPHID_INIT_NONCE_SIZE);  // Echo nonce
    response[8] = (new_cid >> 24) & 0xFF;
    response[9] = (new_cid >> 16) & 0xFF;
    response[10] = (new_cid >> 8) & 0xFF;
    response[11] = new_cid & 0xFF;
    response[12] = 2;                   // Protocol version
    response[13] = 0;                   // Device version major
    response[14] = 1;                   // Device version minor
    response[15] = 0;                   // Device version build
    response[16] = CTAPHID_CAP_WINK | CTAPHID_CAP_CBOR;

    prepare_response_on(ch, cid, CTAPHID_INIT, response, sizeof(response));
    if (CTAPHID_DEBUG_PACKETS) LOG_D(TAG, "INIT: CID 0x%08lX", new_cid);
}

/**
 * \brief Handles CTAPHID PING by echoing the request payload.
 * \param cid Request channel identifier.
 * \param data PING payload bytes.
 * \param len Length of `data` in bytes.
 */
static void handle_ping(uint32_t cid, const uint8_t *data, uint16_t len) {
    // Echo back the data
    prepare_response(cid, CTAPHID_PING, data, len);
    if (CTAPHID_DEBUG_PACKETS) LOG_D(TAG, "PING: echoing %d bytes", len);
}

/**
 * \brief Handles CTAPHID WINK requests.
 * \param cid Request channel identifier.
 */
static void handle_wink(uint32_t cid) {
    prepare_response(cid, CTAPHID_WINK, NULL, 0);
    cdc::hal::winkBacklight();
    if (CTAPHID_DEBUG_PACKETS) LOG_D(TAG, "WINK");
}

/**
 * \brief Handles CTAPHID CBOR requests by dispatching to the CTAP2 command processor.
 * \param cid Request channel identifier.
 * \param data CBOR command payload.
 * \param len Length of `data` in bytes.
 */
static void handle_cbor(uint32_t cid, const uint8_t *data, uint16_t len) {
    if (len < 1) {
        ctaphid_send_error(cid, CTAPHID_ERR_INVALID_LEN);
        return;
    }

    ctaphid_channel_t *ch = find_channel(cid);
    if (!ch) {
        ctaphid_send_error(cid, CTAPHID_ERR_INVALID_CHANNEL);
        return;
    }

    // Write the CTAP2 response directly into the per-channel response buffer.
    s_cbor_cid.store(cid);
    uint16_t response_len = ch->response_buffer_size;
    uint8_t status = ctap2_process_command(data, len,
                                            ch->response_buffer,
                                            &response_len);
    s_cbor_cid.store(0);

    if (response_len == 0 || response_len > ch->response_buffer_size) {
        LOG_E(TAG, "CBOR response length %u outside 1..%u", response_len, ch->response_buffer_size);
        ch->response_buffer[0] = CTAP2_ERR_OTHER;
        response_len = 1;
    }

    ch->response_cid = cid;
    ch->response_cmd = CTAPHID_CBOR;
    ch->response_len = response_len;
    ch->response_offset = 0;
    ch->response_pending = true;
    if (response_len > 0) {
        LOG_I(TAG, "Prepared CBOR response len=%u status=0x%02X",
              response_len, ch->response_buffer[0]);
    }
    if (CTAPHID_DEBUG_PACKETS) LOG_D(TAG, "CBOR: cmd=0x%02X status=0x%02X len=%d", data[0], status, response_len);
}

/**
 * \brief Dispatches a fully assembled channel message to its command handler.
 *        The inactivity auto-lock waits for the message being processed.
 * \param ch Channel state containing command and assembled payload.
 */
static void process_complete_message(ctaphid_channel_t *ch) {
    using cdc::core::HostOperation;
    uint32_t cid = ch->cid;
    uint8_t cmd = ch->cmd;
    uint8_t *data = ch->buffer;
    uint16_t len = ch->bcnt;
    HostOperation::begin(HostOperation::Source::Fido2, (uint32_t)(esp_timer_get_time() / 1000));

    if (CTAPHID_DEBUG_PACKETS) LOG_D(TAG, "Processing cmd=0x%02X len=%d", cmd, len);

    // A cancel counts only for the message it arrives during.
    s_cancelled.store(false);
    g_ctaphid.current_cid = cid;
    ctap2_begin_request(&s_hid_transport, CTAP_SESSION_HID, cid);

    switch (cmd) {
        case CTAPHID_PING:
            handle_ping(cid, data, len);
            break;
        case CTAPHID_WINK:
            handle_wink(cid);
            break;
        case CTAPHID_CANCEL:
            // Taken on reception by ctaphid_take_cancel(); never answered.
            break;
        case CTAPHID_CBOR:
            handle_cbor(cid, data, len);
            break;
        case CTAPHID_MSG:
            // U2F/CTAP1 - process via U2F handler
            {
                // Use static PSRAM buffer for U2F response
                EXT_RAM_BSS_ATTR static uint8_t u2f_response[U2F_MAX_RESPONSE_SIZE];
                uint16_t u2f_response_len = u2f_process_apdu(data, len, u2f_response, sizeof(u2f_response));
                if (u2f_response_len < U2F_SW_SIZE || u2f_response_len > sizeof(u2f_response)) {
                    LOG_E(TAG, "U2F response length %u outside %u..%u", u2f_response_len,
                          (unsigned)U2F_SW_SIZE, (unsigned)sizeof(u2f_response));
                    u2f_response[0] = U2F_SW_WTF >> 8;
                    u2f_response[1] = U2F_SW_WTF & 0xFF;
                    u2f_response_len = U2F_SW_SIZE;
                }
                prepare_response(cid, CTAPHID_MSG, u2f_response, u2f_response_len);
                if (CTAPHID_DEBUG_PACKETS) LOG_D(TAG, "U2F: response len=%d", u2f_response_len);
            }
            break;
        default:
            if (cmd >= CTAPHID_VENDOR_FIRST && cmd <= CTAPHID_VENDOR_LAST) {
                // Vendor command not supported
                ctaphid_send_error(cid, CTAPHID_ERR_INVALID_CMD);
            } else {
                ctaphid_send_error(cid, CTAPHID_ERR_INVALID_CMD);
            }
            break;
    }

    HostOperation::end(HostOperation::Source::Fido2);

    // Clear channel state
    ch->active = false;
    ch->offset = 0;
}

/**
 * \brief Initializes CTAPHID transport state and synchronization primitives.
 * \return `true` on success, otherwise `false`.
 */
bool ctaphid_init(void) {
    LOG_I(TAG, "Initializing...");

    memset(&g_ctaphid, 0, sizeof(g_ctaphid));
    g_ctaphid.next_cid = 1;
    clear_channels();

    g_ctaphid.mutex = xSemaphoreCreateMutex();
    if (!g_ctaphid.mutex) {
        LOG_E(TAG, "Mutex creation failed");
        return false;
    }

    g_ctaphid.initialized = true;
    LOG_I(TAG, "Initialized");
    return true;
}

/**
 * \brief Drops every channel, partial message and pending response.
 */
void ctaphid_reset(void) {
    xSemaphoreTake(g_ctaphid.mutex, portMAX_DELAY);
    clear_channels();
    g_ctaphid.current_cid = 0;
    g_ctaphid.response_rr_index = 0;
    g_ctaphid.tx_channel = NULL;
    xSemaphoreGive(g_ctaphid.mutex);
}

/**
 * \brief Takes a CTAPHID_CANCEL packet on reception (CTAP 2.1 11.2.9.1.5).
 *
 * Runs on the USB device task while the processing task may be waiting for
 * the user. A cancel on the CID of the CTAPHID_CBOR request being processed
 * cancels that request; any other cancel is ignored. A cancel is never
 * answered.
 *
 * \param packet 64-byte HID packet.
 * \return `true` when the packet is a CTAPHID_CANCEL and must not be queued.
 */
bool ctaphid_take_cancel(const uint8_t *packet) {
    if (!packet || packet[4] != (CTAPHID_CANCEL | 0x80)) return false;
    const uint32_t cid = ((uint32_t)packet[0] << 24) | ((uint32_t)packet[1] << 16) |
                         ((uint32_t)packet[2] << 8) | packet[3];
    if (cid != 0 && cid == s_cbor_cid.load()) {
        s_cancelled.store(true);
    }
    return true;
}

/**
 * \brief Returns the channel other than `ch` that is assembling a message, if any.
 */
static ctaphid_channel_t *other_active_channel(const ctaphid_channel_t *ch) {
    for (int i = 0; i < CTAPHID_MAX_CHANNELS; i++) {
        if (&g_ctaphid.channels[i] != ch && g_ctaphid.channels[i].active) {
            return &g_ctaphid.channels[i];
        }
    }
    return NULL;
}

/**
 * \brief Processes one incoming 64-byte CTAPHID packet.
 *
 * Channels exist only after CTAPHID_INIT on the broadcast CID. One message is
 * assembled at a time: an initialization packet on another channel meanwhile
 * gets ERR_CHANNEL_BUSY (CTAP 2.1 11.2.5.1). Continuation packets without a
 * message in assembly are ignored (11.2.5.4).
 *
 * \param packet HID packet buffer.
 * \return `true` when the packet is consumed, `false` on invalid preconditions.
 */
bool ctaphid_process_packet(const uint8_t *packet) {
    if (!g_ctaphid.initialized || !packet) return false;

    xSemaphoreTake(g_ctaphid.mutex, portMAX_DELAY);

    // Parse header
    uint32_t cid = ((uint32_t)packet[0] << 24) | ((uint32_t)packet[1] << 16) |
                   ((uint32_t)packet[2] << 8) | packet[3];
    bool is_init = (packet[4] & 0x80) != 0;

    if (is_init) {
        // Initialization packet
        uint8_t cmd = packet[4] & 0x7F;
        uint16_t bcnt = ((uint16_t)packet[5] << 8) | packet[6];

        if (CTAPHID_DEBUG_PACKETS) LOG_D(TAG, "Init packet: CID=0x%08lX CMD=0x%02X BCNT=%d", cid, cmd, bcnt);

        if (cmd == CTAPHID_INIT) {
            handle_init(cid, bcnt, packet + 7);
            xSemaphoreGive(g_ctaphid.mutex);
            return true;
        }

        ctaphid_channel_t *ch = find_channel(cid);
        if (!ch) {
            LOG_W(TAG, "Unknown CID 0x%08lX", cid);
            ctaphid_send_error(cid, CTAPHID_ERR_INVALID_CHANNEL);
            xSemaphoreGive(g_ctaphid.mutex);
            return true;
        }

        // Validate bcnt to prevent buffer overflow
        if (bcnt > CTAPHID_MAX_MSG_SIZE) {
            LOG_W(TAG, "bcnt exceeds max: %u > %u", bcnt, CTAPHID_MAX_MSG_SIZE);
            ctaphid_send_error(cid, CTAPHID_ERR_INVALID_LEN);
            xSemaphoreGive(g_ctaphid.mutex);
            return true;
        }

        if (ch->active || other_active_channel(ch)) {
            LOG_W(TAG, "Channel busy");
            ctaphid_send_error(cid, CTAPHID_ERR_CHANNEL_BUSY);
            xSemaphoreGive(g_ctaphid.mutex);
            return true;
        }

        // Start new transaction
        ch->cmd = cmd;
        ch->bcnt = bcnt;
        ch->seq = 0;
        ch->offset = 0;
        ch->active = true;
        ch->last_activity = now_ms();

        // Copy data
        uint16_t copy = (bcnt > CTAPHID_INIT_DATA) ? CTAPHID_INIT_DATA : bcnt;
        memcpy(ch->buffer, packet + 7, copy);
        ch->offset = copy;

        // If message complete, process it
        if (ch->offset >= ch->bcnt) {
            process_complete_message(ch);
        }
    } else {
        // Continuation packet
        uint8_t seq = packet[4] & 0x7F;

        ctaphid_channel_t *ch = find_channel(cid);
        if (!ch || !ch->active) {
            if (CTAPHID_DEBUG_PACKETS) LOG_D(TAG, "Spurious continuation for CID 0x%08lX ignored", cid);
            xSemaphoreGive(g_ctaphid.mutex);
            return true;
        }

        // Check sequence
        if (seq != ch->seq) {
            LOG_W(TAG, "Invalid sequence: got %d, expected %d", seq, ch->seq);
            ch->active = false;
            ctaphid_send_error(cid, CTAPHID_ERR_INVALID_SEQ);
            xSemaphoreGive(g_ctaphid.mutex);
            return true;
        }

        // Copy data
        uint16_t remaining = ch->bcnt - ch->offset;
        uint16_t copy = (remaining > CTAPHID_CONT_DATA) ? CTAPHID_CONT_DATA : remaining;
        memcpy(ch->buffer + ch->offset, packet + 5, copy);
        ch->offset += copy;
        ch->seq++;
        ch->last_activity = now_ms();

        // If message complete, process it
        if (ch->offset >= ch->bcnt) {
            process_complete_message(ch);
        }
    }

    xSemaphoreGive(g_ctaphid.mutex);
    return true;
}

/**
 * \brief Returns the channel whose response is being sent; starts the next
 *        pending response in round-robin order when none is in progress.
 * \return Channel pointer, or `NULL` when no responses are pending.
 */
static ctaphid_channel_t *tx_channel(void) {
    if (g_ctaphid.tx_channel && g_ctaphid.tx_channel->response_pending) {
        return g_ctaphid.tx_channel;
    }
    g_ctaphid.tx_channel = NULL;
    for (int n = 0; n < CTAPHID_MAX_CHANNELS; n++) {
        int idx = (g_ctaphid.response_rr_index + n) % CTAPHID_MAX_CHANNELS;
        if (g_ctaphid.channels[idx].response_pending) {
            g_ctaphid.response_rr_index = (idx + 1) % CTAPHID_MAX_CHANNELS;
            g_ctaphid.tx_channel = &g_ctaphid.channels[idx];
            break;
        }
    }
    return g_ctaphid.tx_channel;
}

/**
 * \brief Builds the next packet of the response being sent without consuming it.
 *
 * Returns the same packet until ctaphid_response_packet_sent() confirms it, so
 * a failed USB write loses no fragment. One response is sent completely before
 * the next one starts.
 *
 * \param packet Destination buffer for the response packet.
 * \return `true` when a packet was written, otherwise `false`.
 */
bool ctaphid_get_response_packet(uint8_t *packet) {
    if (!packet) return false;

    xSemaphoreTake(g_ctaphid.mutex, portMAX_DELAY);

    ctaphid_channel_t *ch = tx_channel();
    if (!ch) {
        xSemaphoreGive(g_ctaphid.mutex);
        return false;
    }

    uint16_t remaining = ch->response_len - ch->response_offset;

    if (ch->response_offset == 0) {
        build_init_packet(packet, ch->response_cid, ch->response_cmd,
                          ch->response_len,
                          ch->response_buffer, remaining);
    } else {
        uint8_t seq = (ch->response_offset - CTAPHID_INIT_DATA) / CTAPHID_CONT_DATA;
        build_cont_packet(packet, ch->response_cid, seq,
                          ch->response_buffer + ch->response_offset,
                          remaining);
    }

    xSemaphoreGive(g_ctaphid.mutex);
    return true;
}

/**
 * \brief Confirms that the packet from ctaphid_get_response_packet() was sent.
 */
void ctaphid_response_packet_sent(void) {
    xSemaphoreTake(g_ctaphid.mutex, portMAX_DELAY);
    ctaphid_channel_t *ch = g_ctaphid.tx_channel;
    if (ch && ch->response_pending) {
        uint16_t remaining = ch->response_len - ch->response_offset;
        uint16_t chunk = (ch->response_offset == 0) ? CTAPHID_INIT_DATA : CTAPHID_CONT_DATA;
        ch->response_offset += (remaining > chunk) ? chunk : remaining;
        if (ch->response_offset >= ch->response_len) {
            ch->response_pending = false;
            g_ctaphid.tx_channel = NULL;
        }
    }
    xSemaphoreGive(g_ctaphid.mutex);
}

/**
 * \brief Drops the response being sent; the host sees a transaction timeout.
 */
void ctaphid_drop_response(void) {
    xSemaphoreTake(g_ctaphid.mutex, portMAX_DELAY);
    if (g_ctaphid.tx_channel) {
        g_ctaphid.tx_channel->response_pending = false;
        g_ctaphid.tx_channel = NULL;
    }
    xSemaphoreGive(g_ctaphid.mutex);
}

/**
 * \brief Sends a CTAPHID KEEPALIVE packet immediately over USB.
 * \param cid Channel identifier.
 * \param status CTAPHID keepalive status byte.
 */
void ctaphid_send_keepalive(uint32_t cid, uint8_t status) {
    uint8_t packet[CTAPHID_PACKET_SIZE];
    uint8_t data = status;
    build_init_packet(packet, cid, CTAPHID_KEEPALIVE, 1, &data, 1);

    // Send directly via USB
    fido2_usb_write(packet);
}

/**
 * \brief Queues a CTAPHID ERROR response for the given channel.
 * \param cid Channel identifier.
 * \param error CTAPHID error code.
 */
void ctaphid_send_error(uint32_t cid, uint8_t error) {
    uint8_t data = error;
    ctaphid_channel_t *ch = find_channel(cid);
    if (!ch) {
        // A CID without a channel borrows the response buffer of an idle slot
        // without becoming a channel.
        for (int i = 0; i < CTAPHID_MAX_CHANNELS; i++) {
            if (!g_ctaphid.channels[i].response_pending) {
                ch = &g_ctaphid.channels[i];
                break;
            }
        }
    }
    if (!ch) {
        LOG_W(TAG, "send_error: no channel slot available for CID 0x%08lX", cid);
        return;
    }
    prepare_response_on(ch, cid, CTAPHID_ERROR, &data, 1);
    LOG_W(TAG, "Sending error 0x%02X to CID 0x%08lX", error, cid);
}

/**
 * \brief Expires active channels whose message assembly timeout elapsed.
 */
void ctaphid_check_timeout(void) {
    if (!g_ctaphid.initialized) return;

    uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;

    xSemaphoreTake(g_ctaphid.mutex, portMAX_DELAY);

    for (int i = 0; i < CTAPHID_MAX_CHANNELS; i++) {
        ctaphid_channel_t *ch = &g_ctaphid.channels[i];
        if (ch->active && (now - ch->last_activity) > CTAPHID_MSG_TIMEOUT_MS) {
            LOG_W(TAG, "Channel 0x%08lX timed out", ch->cid);
            ctaphid_send_error(ch->cid, CTAPHID_ERR_MSG_TIMEOUT);
            ch->active = false;
        }
    }

    xSemaphoreGive(g_ctaphid.mutex);
}

