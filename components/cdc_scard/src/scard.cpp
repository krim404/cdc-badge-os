/**
 * \brief ISO 7816 applet registry and APDU dispatcher.
 *
 * Routes SELECT-by-AID commands to the matching registered applet and
 * forwards all other traffic to the currently selected applet. A SELECT of an
 * AID no applet matches is answered with 6A82 and leaves the selection as it
 * is. Pre-SELECT commands go to the default applet so its own state gates
 * (e.g. OpenPGP's app_selected check) answer them. The status words the
 * dispatcher produces itself are 6A82 (no applet), 6985 (refused while the
 * applets are locked, see applet.h) and those of the secure channel (scp.h).
 *
 * One mutex covers the table, the selection and every applet callback, so
 * registration changes wait for a running APDU and an unregistered applet is
 * never called again.
 */

#include "cdc_scard/applet.h"
#include "cdc_scard/apdu.h"
#include "cdc_core/MainWatchdog.h"
#include "cdc_core/usb_applet_lock.h"
#include "cdc_log.h"
#include "scp.h"
#include "sd.h"
#include <atomic>
#include <mutex>
#include <string.h>

static const char *TAG = "SCARD";

// ISO 7816-4: file or application not found.
#define SCARD_SW_FILE_NOT_FOUND 0x6A82

// ISO 7816-4: security status not satisfied. A command without the protection
// the channel asks for, or one with protection outside of a channel.
#define SCARD_SW_SECURITY_STATUS 0x6982

// ISO 7816-4: more response data; the applet did not answer.
#define SCARD_SW1_MORE_DATA 0x61
#define SCARD_SW_NO_DIAGNOSIS 0x6F00
#define SCARD_SW_OK 0x9000

// ISO 7816-4: conditions of use not satisfied.
#define SCARD_SW_CONDITIONS_NOT_SATISFIED 0x6985

// SELECT P1 = 0x04: select by DF name (AID).
#define SCARD_SELECT_BY_DF_NAME 0x04

// CLA, INS, P1, P2, Lc.
#define SCARD_SELECT_HEADER_LEN 5

// Longest application identifier (ISO/IEC 7816-4).
#define SCARD_AID_MAX_LEN 16

// Room for one part of a chained response: 256 bytes and the status word.
#define SCARD_RESPONSE_PART_MAX 258

static scard_applet_t s_applets[SCARD_MAX_APPLETS];
static uint8_t s_count = 0;
static int s_current = -1;
static int s_default = -1;
// usb_applets_lock_count() seen by the previous APDU; the card is reset when
// the applets were locked since.
static uint32_t s_locks_seen = 0;
// The selected applet got a command other than its SELECT since it was selected.
static bool s_used = false;
// Refuses the applets the user or a host switched off (scard_set_filter).
static bool (*s_allowed)(const char *name) = nullptr;
// Guards everything above and is held across every applet callback.
static std::mutex s_mutex;
// Callers of the registry functions waiting for s_mutex (scard_lock_wanted).
static std::atomic<int> s_waiters{0};

/**
 * \brief Takes s_mutex for a registry function, counted in s_waiters while
 *        it waits.
 */
static std::unique_lock<std::mutex> lock_registry(void) {
    s_waiters++;
    std::unique_lock<std::mutex> lock(s_mutex);
    s_waiters--;
    return lock;
}

/**
 * \brief Deselects every registered applet and clears the selection.
 *        Caller holds s_mutex.
 */
static void reset_locked(void) {
    cdc::scard::scp::end();
    s_used = false;
    for (uint8_t i = 0; i < s_count; i++) {
        if (s_applets[i].deselect) {
            s_applets[i].deselect();
        }
    }
    s_current = -1;
}

/**
 * \brief Registers an applet in the dispatch table.
 * \param applet Applet descriptor (copied; aid/name storage must outlive it).
 * \param make_default Route pre-SELECT APDUs to this applet.
 * \return `true` if the applet was registered.
 */
bool scard_register_applet(const scard_applet_t *applet, bool make_default) {
    if (!applet || !applet->name || !applet->aid || applet->aid_len == 0 ||
        applet->aid_len > SCARD_AID_MAX_LEN ||
        !applet->process_apdu) {
        LOG_E(TAG, "Invalid applet descriptor");
        return false;
    }
    const cdc::core::MainWatchdogPause pause;
    const std::unique_lock<std::mutex> lock = lock_registry();
    for (uint8_t i = 0; i < s_count; i++) {
        if (strcmp(s_applets[i].name, applet->name) == 0) {
            LOG_E(TAG, "Applet '%s' already registered", applet->name);
            return false;
        }
    }
    if (s_count >= SCARD_MAX_APPLETS) {
        LOG_E(TAG, "Applet table full (%d)", SCARD_MAX_APPLETS);
        return false;
    }
    s_applets[s_count] = *applet;
    if (make_default) {
        s_default = s_count;
    }
    s_count++;
    LOG_I(TAG, "Applet '%s' registered (aid_len=%u%s)", applet->name,
          applet->aid_len, make_default ? ", default" : "");
    return true;
}

/**
 * \brief Removes an applet from the dispatch table.
 *
 * Waits for an APDU in progress to finish. On return the dispatcher never
 * calls the applet again.
 *
 * \param name Applet identifier used at registration.
 */
void scard_unregister_applet(const char *name) {
    if (!name) {
        return;
    }
    const cdc::core::MainWatchdogPause pause;
    const std::unique_lock<std::mutex> lock = lock_registry();
    for (uint8_t i = 0; i < s_count; i++) {
        if (strcmp(s_applets[i].name, name) != 0) {
            continue;
        }
        // The channel of another applet goes on: ending it here would leave
        // that applet with what was verified inside.
        if (i == (s_current >= 0 ? s_current : s_default)) {
            cdc::scard::scp::end();
        }
        if (s_current == i) {
            if (s_applets[i].deselect) {
                s_applets[i].deselect();
            }
            s_current = -1;
        }
        if (s_default == i) {
            s_default = -1;
        }
        // Compact the table and fix indices pointing past the removed slot.
        for (uint8_t j = i; j + 1 < s_count; j++) {
            s_applets[j] = s_applets[j + 1];
        }
        s_count--;
        if (s_current > i) s_current--;
        if (s_default > i) s_default--;
        LOG_I(TAG, "Applet '%s' unregistered", name);
        return;
    }
}

/**
 * \brief Whether the applet at `index` exists and is not hidden.
 *        Caller holds s_mutex.
 */
static bool reachable(int index) {
    return index >= 0 && (!s_allowed || s_allowed(s_applets[index].name));
}

/**
 * \brief Finds the registered applet the SELECT data names (apdu_aid_match).
 *        Caller holds s_mutex.
 * \return Table index of the longest match, the first registered on a tie,
 *         or -1 when nothing matches.
 */
static int find_applet_by_aid(const uint8_t *data, uint16_t len) {
    int best = -1;
    size_t best_len = 0;
    for (uint8_t i = 0; i < s_count; i++) {
        if (!reachable(i)) {
            continue;
        }
        const scard_applet_t *a = &s_applets[i];
        const size_t matched = apdu_aid_match(a->aid, a->aid_len, data, len);
        if (matched > best_len) {
            best = i;
            best_len = matched;
        }
    }
    return best;
}

/**
 * \brief Calls an applet and checks its response length (see applet.h).
 *        Caller holds s_mutex.
 * \param index Table index of the applet.
 * \return Response length, or -1 when the applet returned less than SW1-SW2
 *         or more than `resp_max` bytes.
 */
static int call_applet(int index, const uint8_t *cmd, size_t cmd_len,
                       uint8_t *resp, size_t resp_max) {
    const int n = s_applets[index].process_apdu(cmd, cmd_len, resp, resp_max);
    if (n < 2 || (size_t)n > resp_max) {
        LOG_E(TAG, "Applet '%s' returned response length %d (max %zu)",
              s_applets[index].name, n, resp_max);
        return -1;
    }
    return n;
}

/**
 * \brief Returns an applet to its state after SELECT: everything verified or
 *        collected so far is dropped. Caller holds s_mutex.
 * \param scratch Buffer for the response to the SELECT.
 */
static void restart_applet(int index, uint8_t *scratch, size_t scratch_max) {
    const scard_applet_t &applet = s_applets[index];
    if (applet.deselect) {
        applet.deselect();
    }
    if (index == s_current) {
        uint8_t select[SCARD_SELECT_HEADER_LEN + SCARD_AID_MAX_LEN] = {
            CLA_ISO7816, INS_SELECT, SCARD_SELECT_BY_DF_NAME, 0, applet.aid_len};
        memcpy(select + SCARD_SELECT_HEADER_LEN, applet.aid, applet.aid_len);
        (void)call_applet(index, select, SCARD_SELECT_HEADER_LEN + applet.aid_len, scratch, scratch_max);
    }
    s_used = false;
}

/** \brief Ends the channel, and with it what the applet granted in it. Caller holds s_mutex. */
static void end_channel(int target, uint8_t *scratch, size_t scratch_max) {
    cdc::scard::scp::end();
    restart_applet(target, scratch, scratch_max);
}

/** \brief Whether a command selects an application by name. */
static bool is_select(const apdu_t *apdu) {
    return apdu->cla == CLA_ISO7816 && apdu->ins == INS_SELECT && apdu->p1 == SCARD_SELECT_BY_DF_NAME;
}

/**
 * \brief Hands a command to an applet unless the badge lock refuses it.
 *        Caller holds s_mutex.
 * \param apdu The parsed command, null when it is malformed.
 */
static int run_command(int target, const apdu_t *apdu, const uint8_t *cmd, size_t cmd_len,
                       uint8_t *resp, size_t resp_max) {
    const scard_applet_t &applet = s_applets[target];
    if (usb_applets_locked() && applet.refused_while_locked &&
        (!apdu || applet.refused_while_locked(apdu))) {
        feedback_report(applet.feedback_service, FEEDBACK_OP_LOCK_REFUSED, FEEDBACK_FAILED);
        return (int)apdu_sw(resp, SCARD_SW_CONDITIONS_NOT_SATISFIED);
    }
    s_used = true;
    return call_applet(target, cmd, cmd_len, resp, resp_max);
}

/**
 * \brief Runs a plain command of the channel and collects its whole response.
 *        Caller holds s_mutex.
 * \return Length with the final status word, or -1.
 */
static int collect_response(int target, const cdc::scard::scp::Command &command, uint8_t *out, size_t out_max) {
    int n = run_command(target, &command.apdu, command.bytes, command.len, out, out_max);
    size_t len = n < 0 ? 0 : (size_t)n;
    while (n > 0 && out[len - 2] == SCARD_SW1_MORE_DATA) {
        const uint8_t ins = s_applets[target].ins_get_response;
        const uint8_t more[] = {CLA_ISO7816, ins ? ins : (uint8_t)INS_GET_RESPONSE, 0, 0, 0};
        len -= 2;
        if (out_max - len < SCARD_RESPONSE_PART_MAX) {
            return -1;
        }
        n = call_applet(target, more, sizeof(more), out + len, out_max - len);
        if (n == 2 && out[len] == SCARD_SW1_MORE_DATA) {
            return -1;
        }
        len += n < 0 ? 0 : (size_t)n;
    }
    return n < 0 ? -1 : (int)len;
}

/** \brief Handles a command with protection while a channel is open. Caller holds s_mutex. */
static int run_secured(int target, const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    namespace scp = cdc::scard::scp;
    scp::Command command;
    switch (scp::unwrap(*apdu, &command)) {
        case scp::Unwrapped::Partial:
            return (int)apdu_sw(resp, SCARD_SW_OK);
        case scp::Unwrapped::Failed:
            LOG_W(TAG, "Secured command refused, channel ended");
            end_channel(target, resp, resp_max);
            return (int)apdu_sw(resp, SCARD_SW_SECURITY_STATUS);
        case scp::Unwrapped::Ready:
            break;
    }
    uint8_t *out = scp::responseBuffer();
    // A SELECT ends the channel, so it comes without one.
    const int n = is_select(&command.apdu) ? (int)apdu_sw(out, SCARD_SW_CONDITIONS_NOT_SATISFIED)
                                           : collect_response(target, command, out, scp::RESPONSE_MAX);
    const uint32_t le = apdu->le;
    const int sent = n < 0 ? -1 : scp::wrap((size_t)n, le, resp, resp_max);
    if (n < 0 || !scp::open()) {
        end_channel(target, resp, resp_max);
        return (int)apdu_sw(resp, SCARD_SW_NO_DIAGNOSIS);
    }
    return sent;
}

/** \brief Handles a command that belongs to a handshake. Caller holds s_mutex. */
static int run_handshake(int target, const apdu_t *apdu, uint8_t *resp, size_t resp_max) {
    namespace scp = cdc::scard::scp;
    if (scp::open()) {
        end_channel(target, resp, resp_max);
    }
    // The Security Domain grants nothing outside of a channel and counts the
    // failed handshakes across its other commands.
    if (s_applets[target].process_apdu == scard_sd_applet()->process_apdu) {
        return cdc::scard::sd::handshake(*apdu, resp, resp_max);
    }
    // Commands from before the handshake must not reach into the channel.
    if (s_used) {
        restart_applet(target, resp, resp_max);
    }
    return scp::handshake(*apdu, resp, resp_max);
}

/**
 * \brief Routes one APDU to the appropriate applet.
 * \param cmd Raw APDU bytes.
 * \param cmd_len Length of `cmd`.
 * \param resp Output response buffer.
 * \param resp_max Capacity of `resp`.
 * \return Response length including SW1-SW2, or -1 when `resp` holds less
 *         than SW1-SW2 or the applet broke the length contract.
 */
int scard_dispatch_apdu(const uint8_t *cmd, size_t cmd_len,
                        uint8_t *resp, size_t resp_max) {
    namespace scp = cdc::scard::scp;
    if (!resp || resp_max < 2) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_count == 0) {
        return (int)apdu_sw(resp, SCARD_SW_FILE_NOT_FOUND);
    }

    const uint32_t locks = usb_applets_lock_count();
    if (locks != s_locks_seen) {
        reset_locked();
    }
    s_locks_seen = locks;
    if (s_current >= 0 && !reachable(s_current)) {
        scp::end();
        if (s_applets[s_current].deselect) {
            s_applets[s_current].deselect();
        }
        s_current = -1;
    }

    // Only plain SELECT-by-DF-name and the secure channel are dispatcher
    // business. Chain blocks (CLA bit 0x10) and every other command pass
    // through untouched so the applets keep full control over their protocol
    // state machines.
    apdu_t apdu;
    const bool parsed = apdu_parse(cmd, cmd_len, &apdu);
    int target = (s_current >= 0) ? s_current : s_default;
    if (parsed && is_select(&apdu)) {
        int match = find_applet_by_aid(apdu.data, apdu.lc);
        if (scp::open()) {
            end_channel(target, resp, resp_max);
        }
        scp::abandonHandshake();
        if (match >= 0) {
            if (s_current >= 0 && s_current != match &&
                s_applets[s_current].deselect) {
                s_applets[s_current].deselect();
            }
            if (s_current != match) {
                LOG_I(TAG, "Applet '%s' selected", s_applets[match].name);
            }
            s_current = match;
            s_used = false;
            // Forward the SELECT so the applet emits its own FCI/SW and
            // performs its select-time state reset.
            return call_applet(match, cmd, cmd_len, resp, resp_max);
        }
        return (int)apdu_sw(resp, SCARD_SW_FILE_NOT_FOUND);
    }

    if (!reachable(target)) {
        scp::end();
        return (int)apdu_sw(resp, SCARD_SW_FILE_NOT_FOUND);
    }
    if (parsed && scp::isHandshake(apdu)) {
        return run_handshake(target, &apdu, resp, resp_max);
    }
    if (scp::open()) {
        if (parsed && scp::isSecured(apdu.cla)) {
            return run_secured(target, &apdu, resp, resp_max);
        }
        // The host fetches the rest of a protected response without protection.
        const uint8_t ins = s_applets[target].ins_get_response;
        if (parsed && scp::responsePending() && apdu.cla == CLA_ISO7816 && apdu.lc == 0 &&
            apdu.ins == (ins ? ins : INS_GET_RESPONSE)) {
            return scp::nextResponse(apdu, resp, resp_max);
        }
        return (int)apdu_sw(resp, SCARD_SW_SECURITY_STATUS);
    }
    scp::abandonHandshake();
    if (parsed && scp::isSecured(apdu.cla)) {
        return (int)apdu_sw(resp, SCARD_SW_SECURITY_STATUS);
    }
    return run_command(target, parsed ? &apdu : nullptr, cmd, cmd_len, resp, resp_max);
}

/**
 * \brief Sets the filter that hides applets (see applet.h).
 */
void scard_set_filter(bool (*allowed)(const char *name)) {
    const std::unique_lock<std::mutex> lock = lock_registry();
    s_allowed = allowed;
}

/**
 * \brief Card-level reset: deselects every registered applet.
 *
 * Called on CCID ICC power-on/off, USB bus reset and by the first APDU after
 * the applets were locked, so PIN verification and session state never
 * survive a (virtual) card power cycle or a lock, whichever applet holds
 * them.
 */
void scard_reset(void) {
    const std::unique_lock<std::mutex> lock = lock_registry();
    reset_locked();
}

/**
 * \brief Returns whether an applet of this name is registered. Caller is an
 *        applet callback and so holds s_mutex.
 */
bool scard_applet_registered(const char *name) {
    for (uint8_t i = 0; i < s_count; i++) {
        if (strcmp(s_applets[i].name, name) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * \brief Runs `fn(ctx)` under the dispatcher lock.
 */
void scard_run_exclusive(void (*fn)(void *ctx), void *ctx) {
    if (!fn) {
        return;
    }
    const cdc::core::MainWatchdogPause pause;
    const std::unique_lock<std::mutex> lock = lock_registry();
    fn(ctx);
}

/**
 * \brief Returns whether a registry function waits for the dispatcher lock.
 */
bool scard_lock_wanted(void) {
    return s_waiters.load() > 0;
}
