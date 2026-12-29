/**
 * \file
 * \brief FIDO applet: ISO 7816 framing of CTAP2 and U2F (see FidoApplet.h).
 *
 * The CCID worker collects a request, hands it to the fido2 task and fetches
 * the response. `s_state` says who owns the buffers: the worker in Idle and
 * Done, the fido2 task in Running; a Queued request can be taken back.
 */

#include "mod_fido2/FidoApplet.h"

#include "cdc_core/HostOperation.h"
#include "cdc_scard/apdu.h"
#include "cdc_scard/resp_chain.h"
#include "mod_fido2/ctap2.h"
#include "mod_fido2/fido2.h"
#include "mod_fido2/fido2_storage.h"
#include "mod_fido2/u2f.h"

#include <esp_attr.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <mbedtls/platform_util.h>

#include <atomic>
#include <cstring>
#include <initializer_list>

namespace {

constexpr uint8_t CLA_CTAP = 0x80;
constexpr uint8_t INS_CTAP_MSG = 0x10;
constexpr uint8_t INS_CTAP_GET_RESPONSE = 0x11;
constexpr uint8_t INS_CTAP_CONTROL = 0x12;
constexpr uint8_t P1_POLLING = 0x80;   // NFCCTAP_MSG: the host uses NFCCTAP_GETRESPONSE
constexpr uint8_t P1_CANCEL = 0x11;    // NFCCTAP_GETRESPONSE: cancel the request
constexpr uint8_t P1_END = 0x01;       // NFCCTAP_CONTROL: end CTAP_MSG

constexpr uint16_t SW_OK = 0x9000;
constexpr uint16_t SW_PENDING = 0x9100;
constexpr uint16_t SW_WRONG_LENGTH = 0x6700;
constexpr uint16_t SW_NOT_SATISFIED = 0x6985;
constexpr uint16_t SW_WRONG_P1P2 = 0x6A86;
constexpr uint16_t SW_INS_NOT_SUPPORTED = 0x6D00;
constexpr uint16_t SW_CLA_NOT_SUPPORTED = 0x6E00;

/// Wait for the response before a request answers 9100; CTAP 2.1 11.3.2 asks for an answer within 800 ms.
constexpr uint32_t FIRST_WAIT_MS = 200;
/// Wait of one NFCCTAP_GETRESPONSE; the host pauses between two of them.
constexpr uint32_t POLL_WAIT_MS = 20;
/// Interval in which a blocking wait looks for a waiting registry function.
constexpr uint32_t WAIT_SLICE_MS = 50;
constexpr uint32_t WAIT_FOREVER = UINT32_MAX;

enum class State : uint8_t { Idle, Queued, Running, Done };

EXT_RAM_BSS_ATTR uint8_t s_request[CTAP_MAX_MSG_SIZE];
EXT_RAM_BSS_ATTR uint8_t s_response[CTAP_MAX_MSG_SIZE];
static_assert(sizeof(s_response) >= U2F_MAX_RESPONSE_SIZE, "a U2F response fits the buffer");

std::atomic<State> s_state{State::Idle};
std::atomic<bool> s_cancel{false};              ///< the host cancelled the request, or its session ended
std::atomic<uint8_t> s_status{CTAP_STATUS_PROCESSING};
std::atomic<uint32_t> s_session{1};             ///< current session; no request of another one is answered
SemaphoreHandle_t s_done = nullptr;             ///< given when a request has run

// Set by the worker before a request is queued.
size_t s_request_len = 0;       ///< bytes collected, or of the queued request
bool s_u2f = false;
uint32_t s_request_session = 0;
// Set by the fido2 task before Done.
size_t s_response_len = 0;

bool s_open = false;            ///< between SELECT and the end of the session
bool s_in_chain = false;        ///< the previous APDU was a block of a chain that goes on
resp_chain_t s_out = {s_response, 0, 0};

void keepalive(uint8_t status) { s_status.store(status); }
bool cancelled() { return s_cancel.load(); }
bool valid() { return s_request_session == s_session.load(); }
const ctap_transport_t s_transport = {keepalive, cancelled, valid};

int sw(uint8_t* resp, uint16_t status) { return static_cast<int>(apdu_sw(resp, status)); }

/// Takes the buffers back unless the fido2 task works on them. Drops a request
/// that has not started, a response that was not fetched and a partial chain.
bool reclaim() {
    s_cancel.store(true);
    State queued = State::Queued;
    s_state.compare_exchange_strong(queued, State::Idle);
    if (s_state.load() == State::Running) return false;
    resp_chain_clear(&s_out);
    mbedtls_platform_zeroize(s_request, s_request_len);
    if (s_state.load() == State::Done) mbedtls_platform_zeroize(s_response, s_response_len);
    s_request_len = 0;
    s_state.store(State::Idle);
    return true;
}

/// reclaim() that waits for a cancelled request to end; false when a registry
/// function needs the dispatcher, which the prompt of the request may wait for.
bool reclaim_wait() {
    while (!reclaim()) {
        if (scard_lock_wanted()) return false;
        xSemaphoreTake(s_done, pdMS_TO_TICKS(WAIT_SLICE_MS));
    }
    return true;
}

/// Ends the session. Runs on any task under the dispatcher lock and never waits.
void end_session() {
    s_open = false;
    s_in_chain = false;
    s_session.fetch_add(1);
    reclaim();
    fido2_wake();
}

/// Hands the request to the fido2 task.
void submit(bool u2f) {
    s_u2f = u2f;
    s_request_session = s_session.load();
    s_cancel.store(false);
    s_status.store(CTAP_STATUS_PROCESSING);
    xSemaphoreTake(s_done, 0);
    s_state.store(State::Queued);
    fido2_wake();
}

/// Sends the response of the finished request.
int send_response(uint32_t le, uint8_t* resp, size_t resp_max) {
    size_t len = s_response_len;
    s_state.store(State::Idle);
    mbedtls_platform_zeroize(s_request, s_request_len);
    s_request_len = 0;
    if (s_u2f) {
        // The U2F response ends with its own status word.
        len -= U2F_SW_SIZE;
        const uint16_t status = static_cast<uint16_t>((s_response[len] << 8) | s_response[len + 1]);
        if (status != SW_OK) return sw(resp, status);
    }
    return resp_chain_emit(&s_out, len, le, resp, resp_max);
}

/// Waits for the response. After `wait_ms` answers 9100 with the status; a
/// WAIT_FOREVER wait ends early only for a waiting registry function.
int await_response(uint32_t wait_ms, uint32_t le, uint8_t* resp, size_t resp_max) {
    for (uint32_t waited = 0; s_state.load() != State::Done; waited += WAIT_SLICE_MS) {
        if (wait_ms == WAIT_FOREVER && scard_lock_wanted()) {
            s_cancel.store(true);
            return sw(resp, SW_NOT_SATISFIED);
        }
        if (waited >= wait_ms) {
            const uint8_t status = s_status.load();
            return static_cast<int>(apdu_build_response(resp, resp_max, &status, 1, SW_PENDING));
        }
        const uint32_t left = wait_ms - waited;
        xSemaphoreTake(s_done, pdMS_TO_TICKS(left < WAIT_SLICE_MS ? left : WAIT_SLICE_MS));
    }
    return send_response(le, resp, resp_max);
}

int cmd_select(uint8_t* resp, size_t resp_max) {
    end_session();
    if (!s_done) s_done = xSemaphoreCreateBinary();
    s_open = s_done != nullptr;
    if (!s_open) return sw(resp, SW_NOT_SATISFIED);
    // CTAP 2.1 11.3.3; U2F is off while alwaysUv is on (7.2.4).
    const char* version = fido2_storage_get_always_uv() ? "FIDO_2_0" : "U2F_V2";
    return static_cast<int>(apdu_build_response(resp, resp_max, reinterpret_cast<const uint8_t*>(version),
                                                strlen(version), SW_OK));
}

int cmd_msg(const apdu_t* a, bool in_chain, uint8_t* resp, size_t resp_max) {
    if (!in_chain && !reclaim_wait()) return sw(resp, SW_NOT_SATISFIED);
    if ((a->p1 & ~P1_POLLING) != 0 || a->p2 != 0) {
        reclaim();
        return sw(resp, SW_WRONG_P1P2);
    }
    if (a->lc == 0 || a->lc > sizeof(s_request) - s_request_len) {
        reclaim();
        return sw(resp, SW_WRONG_LENGTH);
    }
    memcpy(s_request + s_request_len, a->data, a->lc);
    s_request_len += a->lc;
    if (a->cla & CLA_CHAIN) {
        s_in_chain = true;
        return sw(resp, SW_OK);
    }
    submit(false);
    return await_response((a->p1 & P1_POLLING) ? FIRST_WAIT_MS : WAIT_FOREVER, a->le, resp, resp_max);
}

int cmd_get_response(const apdu_t* a, uint8_t* resp, size_t resp_max) {
    if ((a->p1 != 0 && a->p1 != P1_CANCEL) || a->p2 != 0) return sw(resp, SW_WRONG_P1P2);
    if (s_state.load() == State::Idle || !valid()) return sw(resp, SW_NOT_SATISFIED);
    if (a->p1 == P1_CANCEL) s_cancel.store(true);
    return await_response(POLL_WAIT_MS, a->le, resp, resp_max);
}

int cmd_u2f(const uint8_t* cmd, size_t cmd_len, uint32_t le, uint8_t* resp, size_t resp_max) {
    if (cmd_len > sizeof(s_request)) return sw(resp, SW_WRONG_LENGTH);
    if (!reclaim_wait()) return sw(resp, SW_NOT_SATISFIED);
    memcpy(s_request, cmd, cmd_len);
    s_request_len = cmd_len;
    submit(true);
    return await_response(WAIT_FOREVER, le, resp, resp_max);
}

int process_apdu(const uint8_t* cmd, size_t cmd_len, uint8_t* resp, size_t resp_max) {
    const bool in_chain = s_in_chain;
    s_in_chain = false;
    apdu_t a;
    if (!apdu_parse(cmd, cmd_len, &a)) return sw(resp, SW_WRONG_LENGTH);
    if (a.ins == INS_SELECT && a.cla == CLA_ISO7816) return cmd_select(resp, resp_max);
    if (!s_open) return sw(resp, SW_NOT_SATISFIED);

    if (a.ins == INS_GET_RESPONSE && (a.cla == CLA_ISO7816 || a.cla == CLA_CTAP)) {
        return resp_chain_get_response(&s_out, &a, resp, resp_max);
    }
    resp_chain_clear(&s_out);

    if (a.cla == CLA_ISO7816) {
        if (a.ins == U2F_INS_REGISTER || a.ins == U2F_INS_AUTHENTICATE || a.ins == U2F_INS_VERSION) {
            return cmd_u2f(cmd, cmd_len, a.le, resp, resp_max);
        }
        return sw(resp, SW_INS_NOT_SUPPORTED);
    }
    if ((a.cla & ~CLA_CHAIN) != CLA_CTAP) return sw(resp, SW_CLA_NOT_SUPPORTED);
    if (a.ins == INS_CTAP_MSG) return cmd_msg(&a, in_chain, resp, resp_max);
    if (a.cla != CLA_CTAP) return sw(resp, SW_CLA_NOT_SUPPORTED);
    if (a.ins == INS_CTAP_GET_RESPONSE) return cmd_get_response(&a, resp, resp_max);
    if (a.ins == INS_CTAP_CONTROL) {
        if (a.p1 != P1_END || a.p2 != 0) return sw(resp, SW_WRONG_P1P2);
        end_session();
        return sw(resp, SW_OK);
    }
    return sw(resp, SW_INS_NOT_SUPPORTED);
}

/// Runs the queued request on the fido2 task.
void run_request() {
    using cdc::core::HostOperation;
    HostOperation::begin(HostOperation::Source::Fido2, static_cast<uint32_t>(esp_timer_get_time() / 1000));
    ctap2_begin_request(&s_transport, s_request_session, 0);
    uint16_t len = sizeof(s_response);
    if (s_u2f) {
        len = u2f_process_apdu(s_request, static_cast<uint16_t>(s_request_len), s_response, len);
    } else {
        ctap2_process_command(s_request, static_cast<uint16_t>(s_request_len), s_response, &len);
    }
    s_response_len = len;
    HostOperation::end(HostOperation::Source::Fido2);
}

}  // namespace

void fido_applet_run() {
    static uint32_t seen_session = CTAP_SESSION_HID;
    State queued = State::Queued;
    uint32_t ran_session = CTAP_SESSION_HID;
    if (s_state.compare_exchange_strong(queued, State::Running)) {
        ran_session = s_request_session;
        run_request();
        if (!valid()) mbedtls_platform_zeroize(s_response, s_response_len);
        s_state.store(State::Done);
        xSemaphoreGive(s_done);
    }
    // Sessions that ended before or during the request. The state of the
    // current one stays.
    const uint32_t session = s_session.load();
    for (const uint32_t ended : {ran_session, seen_session}) {
        if (ended != CTAP_SESSION_HID && ended != session) ctap2_end_session(ended);
    }
    seen_session = session;
}

const scard_applet_t* fido_applet() {
    static const uint8_t kAid[] = {0xA0, 0x00, 0x00, 0x06, 0x47, 0x2F, 0x00, 0x01};
    static const scard_applet_t applet = {
        "fido", kAid, sizeof(kAid), process_apdu, end_session, nullptr, FEEDBACK_SVC_FIDO2, 0,
    };
    return &applet;
}
