#include "cdc_scard/ccid.h"
#include "cdc_scard/applet.h"
#include "usb_badge/ccid_descriptor.h"
#include "cdc_log.h"
#include "cdc_core/HostOperation.h"
#include "cdc_core/feature_flags.h"

extern "C" {
#include "tusb.h"
#include "device/usbd_pvt.h"
}

#include <esp_attr.h>
#include <esp_timer.h>

#if FEATURE_AGENT_DEBUG
#include "cdc_scard/ccid_debug.h"
#include "cdc_core/JsonWriter.h"
#include "soc/usb_dwc_struct.h"
extern "C" {
#include "portable/synopsys/dwc2/dwc2_type.h"
}
#endif
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/platform_util.h>
#include <string.h>
#include <stdio.h>

static const char* TAG = "CCID";

#define CCID_LOG(tag, fmt, ...) LOG_I(tag, fmt, ##__VA_ARGS__)
#define CCID_LOG_E(tag, fmt, ...) LOG_E(tag, fmt, ##__VA_ARGS__)
#define CCID_LOG_W(tag, fmt, ...) LOG_W(tag, fmt, ##__VA_ARGS__)

// Largest full-speed bulk wMaxPacketSize (USB 2.0 5.8.3). The valid sizes
// 8, 16, 32 and 64 all divide it, so CCID_RX_BUF_SIZE holds whole packets.
#define CCID_BULK_MAX_PACKET_SIZE 64
#define CCID_RX_BUF_SIZE \
    (TU_DIV_CEIL(CCID_MAX_MESSAGE_LENGTH, CCID_BULK_MAX_PACKET_SIZE) * CCID_BULK_MAX_PACKET_SIZE)
#define CCID_TX_BUF_SIZE CCID_MAX_RESPONSE_LENGTH
// Largest dwLength of a message the driver passes on whole.
#define CCID_MAX_DATA_LENGTH (CCID_MAX_MESSAGE_LENGTH - CCID_HEADER_SIZE)

// CCID 1.1 section 5.1: dwMaxCCIDMessageLength lies between 261 + 10 and 65544 + 10.
#define CCID_MIN_MAX_MESSAGE_LENGTH (261 + CCID_HEADER_SIZE)
#define CCID_MAX_MAX_MESSAGE_LENGTH (65544 + CCID_HEADER_SIZE)
static_assert(CCID_MAX_MESSAGE_LENGTH >= CCID_MIN_MAX_MESSAGE_LENGTH &&
              CCID_MAX_MESSAGE_LENGTH <= CCID_MAX_MAX_MESSAGE_LENGTH,
              "dwMaxCCIDMessageLength outside the CCID 1.1 range");

// The CCID worker task runs ccid_process_message, and with it the applets
// (RSA key generation in mbedTLS, secure element and NVS access). Its stack
// stays in internal RAM: NVS writes disable the cache that maps PSRAM.
#define CCID_WORKER_STACK_SIZE 8192
// Every other task, the idle tasks included, preempts or shares the CPU with it.
#define CCID_WORKER_PRIORITY tskIDLE_PRIORITY

// Period of time extension requests while the worker processes a message,
// below the 3 s default read timeout of libccid and the block waiting time of
// the ATR (BWI 7, about 11 s).
#define CCID_TIME_EXTENSION_INTERVAL_US (1000 * 1000)

// Must live in internal SRAM: ESP32-S3 USB OTG DMA cannot access PSRAM.
// The OUT controller stores whole packets, so every OUT transfer is armed
// with a whole number of packets that ends inside ccid_rx_buf.
// While ccid_state.busy is set, the worker owns ccid_rx_buf and ccid_tx_buf
// and the OUT endpoint stays unarmed. ccid_wtx_buf carries time extension
// requests meanwhile.
static uint8_t ccid_rx_buf[CCID_RX_BUF_SIZE];
static uint8_t ccid_tx_buf[CCID_TX_BUF_SIZE];
static uint8_t ccid_wtx_buf[CCID_HEADER_SIZE];

static TaskHandle_t s_worker;
static esp_timer_handle_t s_wtx_timer;
// Length of the message in ccid_rx_buf, set before the worker is notified.
static uint32_t s_job_len;
// Result of ccid_process_message, set before the worker hands back.
static int s_job_result;

static struct {
    bool initialized;
    uint8_t itf_num;
    uint8_t ep_in;
    uint8_t ep_out;
    uint8_t rhport;
    uint16_t ep_out_mps;
    uint16_t ep_in_mps;

    uint32_t rx_len;    // bytes of the current message received so far
    uint16_t rx_armed;  // length of the pending OUT transfer
    bool rx_pending;
    // A complete message in ccid_rx_buf waits for the IN endpoint to finish
    // the previous response; the OUT endpoint stays unarmed meanwhile.
    bool msg_waiting;
    // The worker processes the message in ccid_rx_buf.
    bool busy;
    // A bus reset happened while busy: the card reset follows when the
    // worker hands back, and its response is dropped.
    bool reset_pending;
    // The IN transfer in flight carries the response in ccid_tx_buf.
    bool tx_response;
    // Length of a response in ccid_tx_buf that waits for a time extension
    // request to leave the IN endpoint, 0 for none.
    uint16_t tx_waiting;

    uint32_t rx_count;
    uint32_t tx_count;
    uint32_t error_count;
} ccid_state;

static void ccid_driver_init(void) {
    CCID_LOG(TAG, "CCID driver init");
    memset(&ccid_state, 0, sizeof(ccid_state));
}

// Clears the bytes behind the message header in ccid_rx_buf.
static void ccid_wipe_rx_payload(void) {
    mbedtls_platform_zeroize(ccid_rx_buf + CCID_HEADER_SIZE, sizeof(ccid_rx_buf) - CCID_HEADER_SIZE);
}

static void ccid_wipe_tx(void) {
    mbedtls_platform_zeroize(ccid_tx_buf, sizeof(ccid_tx_buf));
}

// The endpoints are closed and transfers in flight are gone. A message the
// worker processes keeps its buffers until it hands back.
static void ccid_driver_reset(uint8_t rhport) {
    (void)rhport;
    if (ccid_state.busy) {
        ccid_state.reset_pending = true;
    } else {
        ccid_bus_reset();
        ccid_wipe_rx_payload();
        ccid_wipe_tx();
    }
    ccid_state.rx_len = 0;
    ccid_state.rx_pending = false;
    ccid_state.msg_waiting = false;
    ccid_state.tx_response = false;
    ccid_state.tx_waiting = 0;
    ccid_state.initialized = false;
    ccid_state.rx_count = 0;
    ccid_state.tx_count = 0;
    ccid_state.error_count = 0;
}

// dwLength of the message header in ccid_rx_buf.
static uint32_t ccid_rx_data_len(void) {
    return (uint32_t)ccid_rx_buf[1] |
           ((uint32_t)ccid_rx_buf[2] << 8) |
           ((uint32_t)ccid_rx_buf[3] << 16) |
           ((uint32_t)ccid_rx_buf[4] << 24);
}

// Arms the bulk OUT endpoint for the next part of the current message: one
// packet until the header is complete, then the rest of dwLength in whole
// packets. Payload of a message larger than ccid_rx_buf keeps the header and
// overwrites the payload area.
static void ccid_rx_arm(uint8_t rhport) {
    const uint32_t mps = ccid_state.ep_out_mps;
    uint32_t offset = ccid_state.rx_len;
    uint32_t len = mps;

    if (offset >= CCID_HEADER_SIZE) {
        const uint32_t remaining = ccid_rx_data_len() - (offset - CCID_HEADER_SIZE);
        if (offset >= sizeof(ccid_rx_buf)) {
            offset = tu_round_up(CCID_HEADER_SIZE, mps);
        }
        len = tu_round_up(tu_min32(remaining, sizeof(ccid_rx_buf) - offset), mps);
    }

    ccid_state.rx_armed = (uint16_t)len;
    ccid_state.rx_pending = usbd_edpt_xfer(rhport, ccid_state.ep_out, ccid_rx_buf + offset, (uint16_t)len, false);
    if (!ccid_state.rx_pending) {
        ccid_state.error_count++;
    }
}

static uint16_t ccid_driver_open(uint8_t rhport, tusb_desc_interface_t const* desc_itf, uint16_t max_len) {
    if (desc_itf->bInterfaceClass != TUSB_CLASS_SMART_CARD) {
        return 0;
    }

    ccid_state.itf_num = desc_itf->bInterfaceNumber;
    ccid_state.rhport = rhport;

    uint16_t drv_len = sizeof(tusb_desc_interface_t);
    uint8_t const* p_desc = (uint8_t const*)desc_itf + drv_len;

    while (drv_len < max_len) {
        uint8_t desc_len = p_desc[0];
        uint8_t desc_type = p_desc[1];
        if (desc_type == 0x21) {
            drv_len += desc_len;
            p_desc += desc_len;
        } else {
            break;
        }
    }

    uint8_t ep_count = 0;
    while (drv_len < max_len && ep_count < desc_itf->bNumEndpoints) {
        uint8_t desc_len = p_desc[0];
        uint8_t desc_type = p_desc[1];

        if (desc_type == TUSB_DESC_ENDPOINT) {
            tusb_desc_endpoint_t const* ep_desc = (tusb_desc_endpoint_t const*)p_desc;
            uint8_t ep_addr = ep_desc->bEndpointAddress;

            if (usbd_edpt_open(rhport, ep_desc)) {
                if (tu_edpt_dir(ep_addr) == TUSB_DIR_IN) {
                    ccid_state.ep_in = ep_addr;
                    ccid_state.ep_in_mps = tu_edpt_packet_size(ep_desc);
                } else {
                    ccid_state.ep_out = ep_addr;
                    ccid_state.ep_out_mps = tu_edpt_packet_size(ep_desc);
                }
                ep_count++;
            }
        }
        drv_len += desc_len;
        p_desc += desc_len;
    }

    if (ccid_state.ep_out && !ccid_state.busy) {
        ccid_rx_arm(rhport);
    }

    ccid_state.initialized = true;
    return drv_len;
}

static bool ccid_driver_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const* request) {
    if (stage != CONTROL_STAGE_SETUP) return true;

    if (request->bmRequestType_bit.type == TUSB_REQ_TYPE_CLASS &&
        request->bmRequestType_bit.recipient == TUSB_REQ_RCPT_INTERFACE &&
        request->wIndex == ccid_state.itf_num) {

        // A request whose direction or data stage differs from CCID 1.10 §5.3
        // is stalled. An IN request returns at most wLength bytes (USB 2.0 §9.3.5).
        const bool dir_in = request->bmRequestType_bit.direction == TUSB_DIR_IN;

        // CCID 1.10 §5.3.1: CCID_ABORT, host to device, no data stage,
        // wValue = bSeq << 8 | bSlot.
        if (request->bRequest == CCID_REQ_ABORT) {
            if (dir_in || request->wLength != 0 ||
                !ccid_abort_request(tu_u16_low(request->wValue), tu_u16_high(request->wValue))) {
                return false;
            }
            return tud_control_status(rhport, request);
        }

        // CCID 1.10 §5.3.2: GET_CLOCK_FREQUENCIES, device to host, wValue 0.
        // Returns dwDefaultClock of the functional descriptor as a
        // little-endian uint32 in kHz.
        if (request->bRequest == CCID_REQ_GET_CLOCK_FREQUENCIES) {
            if (!dir_in || request->wValue != 0) return false;
            static uint8_t clocks[] = {U32_TO_U8S_LE(CCID_CLOCK_KHZ)};
            return tud_control_xfer(rhport, request, clocks, sizeof(clocks));
        }

        // CCID 1.10 §5.3.3: GET_DATA_RATES, device to host, wValue 0.
        // Returns dwDataRate of the functional descriptor as a little-endian
        // uint32 in bps.
        if (request->bRequest == CCID_REQ_GET_DATA_RATES) {
            if (!dir_in || request->wValue != 0) return false;
            static uint8_t rates[] = {U32_TO_U8S_LE(CCID_DATA_RATE_BPS)};
            return tud_control_xfer(rhport, request, rates, sizeof(rates));
        }
        return false;
    }

    return false;
}

// Sends the response in ccid_tx_buf, or leaves it waiting while a time
// extension request occupies the IN endpoint.
static void ccid_send_response(uint8_t rhport, int resp_len) {
    if (usbd_edpt_busy(rhport, ccid_state.ep_in)) {
        ccid_state.tx_waiting = (uint16_t)resp_len;
        return;
    }
    ccid_state.tx_count++;
    ccid_state.tx_response = usbd_edpt_xfer(rhport, ccid_state.ep_in, ccid_tx_buf, (uint16_t)resp_len, false);
    if (!ccid_state.tx_response) {
        ccid_state.error_count++;
        ccid_wipe_tx();
    }
}

// Message length passed on for the message in ccid_rx_buf. Short and
// oversized messages are passed with at most CCID_MAX_DATA_LENGTH received
// payload bytes; ccid_process_message answers an XfrBlock whose dwLength
// exceeds them with an error.
static uint32_t ccid_rx_msg_len(void) {
    const uint32_t received = ccid_state.rx_len - CCID_HEADER_SIZE;
    return CCID_HEADER_SIZE + tu_min32(tu_min32(received, ccid_rx_data_len()), CCID_MAX_DATA_LENGTH);
}

// Answers the complete message in ccid_rx_buf through the abort procedure, or
// hands it to the worker with time extension requests running.
static void ccid_handle_message(uint8_t rhport) {
    const uint32_t msg_len = ccid_rx_msg_len();
    ccid_state.rx_len = 0;

    const int resp_len = ccid_abort_check(ccid_rx_buf, ccid_tx_buf, sizeof(ccid_tx_buf));
    if (resp_len > 0) {
        ccid_wipe_rx_payload();
        ccid_send_response(rhport, resp_len);
        ccid_rx_arm(rhport);
        return;
    }

    ccid_state.busy = true;
    s_job_len = msg_len;
    const esp_err_t err = esp_timer_start_periodic(s_wtx_timer, CCID_TIME_EXTENSION_INTERVAL_US);
    if (err != ESP_OK) {
        CCID_LOG_E(TAG, "Time extension timer start failed: %s", esp_err_to_name(err));
    }
    xTaskNotifyGive(s_worker);
}

// USB device task: the worker handed back the response to the message in
// ccid_rx_buf. Sends it, or the abort answer in its place, and arms the OUT
// endpoint for the next message.
static void ccid_job_done(void* param) {
    (void)param;
    const uint8_t rhport = ccid_state.rhport;
    const esp_err_t err = esp_timer_stop(s_wtx_timer);
    if (err != ESP_OK) {
        CCID_LOG_E(TAG, "Time extension timer stop failed: %s", esp_err_to_name(err));
    }
    ccid_state.busy = false;

    int resp_len = s_job_result;
    if (ccid_state.reset_pending) {
        ccid_state.reset_pending = false;
        ccid_bus_reset();
        resp_len = 0;
    } else if (ccid_abort_pending()) {
        // The aborted answer replaces the response header; the IN transfer
        // carries only the header and the whole buffer is wiped after it.
        const int aborted = ccid_abort_check(ccid_rx_buf, ccid_tx_buf, sizeof(ccid_tx_buf));
        if (aborted != 0) {
            resp_len = aborted;
        }
    }

    if (resp_len > 0) {
        ccid_send_response(rhport, resp_len);
    } else {
        if (resp_len < 0) {
            ccid_state.error_count++;
        }
        ccid_wipe_tx();
    }

    if (ccid_state.initialized) {
        ccid_rx_arm(rhport);
    }
}

// USB device task, every CCID_TIME_EXTENSION_INTERVAL_US while busy: sends a
// time extension request for the message the worker processes.
static void ccid_send_time_extension(void* param) {
    (void)param;
    const uint8_t rhport = ccid_state.rhport;
    if (!ccid_state.busy || ccid_state.reset_pending || !ccid_state.initialized ||
        usbd_edpt_busy(rhport, ccid_state.ep_in)) {
        return;
    }
    const int len = ccid_time_extension(ccid_rx_buf, ccid_wtx_buf, sizeof(ccid_wtx_buf));
    if (len < 0 || !usbd_edpt_xfer(rhport, ccid_state.ep_in, ccid_wtx_buf, (uint16_t)len, false)) {
        ccid_state.error_count++;
    }
}

static void ccid_wtx_timer_cb(void* arg) {
    (void)arg;
    usbd_defer_func(ccid_send_time_extension, nullptr, false);
}

// Processes one message at a time and wipes its APDU bytes afterwards. The
// inactivity auto-lock waits for the message being processed.
static void ccid_worker_task(void* arg) {
    (void)arg;
    using cdc::core::HostOperation;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        HostOperation::begin(HostOperation::Source::Ccid, (uint32_t)(esp_timer_get_time() / 1000));
        s_job_result = ccid_process_message(ccid_rx_buf, s_job_len, ccid_tx_buf, sizeof(ccid_tx_buf));
        HostOperation::end(HostOperation::Source::Ccid);
        ccid_wipe_rx_payload();
        usbd_defer_func(ccid_job_done, nullptr, false);
    }
}

static bool ccid_driver_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes) {
    if (ep_addr == ccid_state.ep_out) {
        ccid_state.rx_pending = false;
        // A failed transfer drops the message received so far.
        if (result != XFER_RESULT_SUCCESS) {
            ccid_state.error_count++;
            ccid_state.rx_len = 0;
            ccid_rx_arm(rhport);
            return true;
        }

        ccid_state.rx_count++;
        ccid_state.rx_len += xferred_bytes;

        // A message ends after dwLength payload bytes or at a short packet.
        const bool short_packet = xferred_bytes < ccid_state.rx_armed;
        const bool has_header = ccid_state.rx_len >= CCID_HEADER_SIZE;
        const uint32_t received = has_header ? ccid_state.rx_len - CCID_HEADER_SIZE : 0;
        const uint32_t data_len = has_header ? ccid_rx_data_len() : 0;
        if (!short_packet && (!has_header || received < data_len)) {
            ccid_rx_arm(rhport);
            return true;
        }

        // A transfer shorter than the header gets no answer.
        if (!has_header) {
            ccid_state.rx_len = 0;
            ccid_rx_arm(rhport);
            return true;
        }

        // bMaxCCIDBusySlots is 1: the response to the previous message is
        // still in ccid_tx_buf until the IN transfer completes.
        if (usbd_edpt_busy(rhport, ccid_state.ep_in)) {
            ccid_state.msg_waiting = true;
            return true;
        }
        ccid_handle_message(rhport);
        return true;
    }

    if (ep_addr == ccid_state.ep_in) {
        if (result != XFER_RESULT_SUCCESS) {
            ccid_state.error_count++;
        }
        if (ccid_state.tx_response) {
            ccid_state.tx_response = false;
            ccid_wipe_tx();
            // A response of whole packets ends with a zero-length packet
            // (USB 2.0 section 5.8.3).
            if (result == XFER_RESULT_SUCCESS && xferred_bytes % ccid_state.ep_in_mps == 0) {
                if (usbd_edpt_xfer(rhport, ccid_state.ep_in, NULL, 0, false)) {
                    return true;
                }
                ccid_state.error_count++;
            }
        }
        if (ccid_state.tx_waiting) {
            const uint16_t len = ccid_state.tx_waiting;
            ccid_state.tx_waiting = 0;
            ccid_send_response(rhport, len);
            return true;
        }
        if (ccid_state.msg_waiting) {
            ccid_state.msg_waiting = false;
            ccid_handle_message(rhport);
        }
    }

    return true;
}

static usbd_class_driver_t const ccid_driver = {
    .name             = "CCID",
    .init             = ccid_driver_init,
    .deinit           = NULL,
    .reset            = ccid_driver_reset,
    .open             = ccid_driver_open,
    .control_xfer_cb  = ccid_driver_control_xfer_cb,
    .xfer_cb          = ccid_driver_xfer_cb,
    .xfer_isr         = NULL,
    .sof              = NULL
};

// Creates the CCID worker task and the time extension timer once. ccid_init()
// calls it, and that reference keeps this translation unit, with the strong
// usbd_app_driver_get_cb that overrides the weak TinyUSB default, in the image.
extern "C" bool ccid_driver_start(void) {
    if (s_worker) {
        return true;
    }
    const esp_timer_create_args_t args = {
        .callback = ccid_wtx_timer_cb,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "ccid_wtx",
        .skip_unhandled_events = true,
    };
    esp_err_t err = esp_timer_create(&args, &s_wtx_timer);
    if (err != ESP_OK) {
        CCID_LOG_E(TAG, "Time extension timer creation failed: %s", esp_err_to_name(err));
        return false;
    }
    if (xTaskCreate(ccid_worker_task, "ccid", CCID_WORKER_STACK_SIZE, nullptr,
                    CCID_WORKER_PRIORITY, &s_worker) != pdPASS) {
        CCID_LOG_E(TAG, "CCID worker task creation failed");
        s_worker = nullptr;
        err = esp_timer_delete(s_wtx_timer);
        if (err != ESP_OK) {
            CCID_LOG_E(TAG, "Time extension timer deletion failed: %s", esp_err_to_name(err));
        }
        s_wtx_timer = nullptr;
        return false;
    }
    return true;
}

#if FEATURE_AGENT_DEBUG
// USB OTG controller registers of the CCID endpoints and the CCID bulk pipe
// state, read without locking for DBG USB.
void ccid_driver_debug_describe(cdc::core::JsonWriter& w) {
    const auto* dwc2 = reinterpret_cast<const dwc2_regs_t*>(&USB_DWC);
    const uint8_t in = tu_edpt_number(ccid_state.ep_in);
    const uint8_t out = tu_edpt_number(ccid_state.ep_out);
    const struct {
        const char* name;
        int64_t value;
    } fields[] = {
        {"initialized", ccid_state.initialized},
        {"busy", ccid_state.busy},
        {"reset_pending", ccid_state.reset_pending},
        {"rx_pending", ccid_state.rx_pending},
        {"msg_waiting", ccid_state.msg_waiting},
        {"tx_response", ccid_state.tx_response},
        {"tx_waiting", ccid_state.tx_waiting},
        {"rx_len", ccid_state.rx_len},
        {"rx_armed", ccid_state.rx_armed},
        {"rx_count", ccid_state.rx_count},
        {"tx_count", ccid_state.tx_count},
        {"error_count", ccid_state.error_count},
        {"ep_in", ccid_state.ep_in},
        {"ep_out", ccid_state.ep_out},
        {"in_busy", usbd_edpt_busy(ccid_state.rhport, ccid_state.ep_in)},
        {"out_busy", usbd_edpt_busy(ccid_state.rhport, ccid_state.ep_out)},
        {"diepempmsk", dwc2->diepempmsk},
        {"daintmsk", dwc2->daintmsk},
        {"in_ctl", dwc2->epin[in].diepctl},
        {"in_int", dwc2->epin[in].diepint},
        {"in_tsiz", dwc2->epin[in].dieptsiz},
        {"in_txfsts", dwc2->epin[in].dtxfsts},
        {"out_ctl", dwc2->epout[out].doepctl},
        {"out_tsiz", dwc2->epout[out].doeptsiz},
    };
    for (const auto& field : fields) {
        w.key(field.name);
        w.num(field.value);
    }
    const struct {
        const char* name;
        uint32_t value;
    } globals[] = {
        {"gintsts", dwc2->gintsts}, {"gintmsk", dwc2->gintmsk}, {"gahbcfg", dwc2->gahbcfg},
        {"grstctl", dwc2->grstctl}, {"dctl", dwc2->dctl},       {"dsts", dwc2->dsts},
        {"diepmsk", dwc2->diepmsk}, {"daint", dwc2->daint},     {"in_txf", dwc2->dieptxf[in - 1]},
    };
    for (const auto& g : globals) {
        w.key(g.name);
        w.num(g.value);
    }
    // Every IN endpoint: [DIEPCTL, DIEPTSIZ, DIEPINT, DTXFSTS].
    w.key("epin");
    w.beginArray();
    for (uint8_t n = 0; n < CFG_TUD_ENDPOINT_MAX; ++n) {
        w.beginArray();
        w.num(dwc2->epin[n].diepctl);
        w.num(dwc2->epin[n].dieptsiz);
        w.num(dwc2->epin[n].diepint);
        w.num(dwc2->epin[n].dtxfsts);
        w.endArray();
    }
    w.endArray();
}
#endif

extern "C" usbd_class_driver_t const* usbd_app_driver_get_cb(uint8_t* driver_count) {
    *driver_count = 1;
    return &ccid_driver;
}
