/*
 * ISO 7816 applet registry and APDU dispatcher for CDC Badge.
 *
 * Multiple card applications (OpenPGP, PIV, OATH, ...) share the single
 * USB CCID interface. The dispatcher intercepts SELECT-by-AID commands,
 * routes them to the matching registered applet (apdu_aid_match: the full
 * AID, or a leading part of it from the RID on), answers 6A82 for an AID no
 * applet matches, and forwards every other APDU to the currently selected
 * applet (or the default applet when no SELECT happened yet).
 *
 * An applet guarded by its own PIN or credential works while the badge is
 * locked: its PIN checks, retry counters and lockout apply as without the
 * lock. While usb_applets_locked() is true the dispatcher refuses only the
 * commands an applet declares as refused_while_locked (commands no
 * credential of the applet authorizes); it answers them with 6985
 * (conditions of use not satisfied) without calling the applet and reports
 * the refusal on the badge (feedback_report.h). The first APDU that sees the
 * lock resets the card before it is handled, so a PIN verified before the
 * lock has to be verified again.
 *
 * Every applet can be used inside a secure channel (SCP03, SCP11a, b, c;
 * website dev/proto/secure-channel). The dispatcher answers the handshake
 * (class 80 with INS 50, 82, 88 and 2A) for whichever applet is selected, and
 * checks and decrypts each secured command. The applet gets the plain command,
 * so its PIN, touch and lock rules apply unchanged, and its response is
 * collected with GET RESPONSE and protected. While a channel is open every
 * command without protection is refused with 6982. A channel ends with SELECT,
 * a card reset, a lock, a change of the applet or the first wrong MAC. The
 * applet is then as after its SELECT, and nothing verified in the channel
 * lasts. Opening a channel does the same when the applet had other commands
 * since its SELECT, so no unprotected command reaches into the channel.
 *
 * Every function here except scard_applet_registered is safe to call from any
 * task. The dispatcher calls the applet callbacks under its lock, one at a
 * time. A callback must not call back into this API (scard_applet_registered
 * excepted) and must not wait for the main task or a lock it holds
 * (the view stack lock, for example): the main task registers and unregisters
 * applets from module start and stop, often inside a UI handler, and waits
 * for a running callback. The one exception is a callback that waits for the
 * user (a touch confirmation shown by the main task): it polls
 * scard_lock_wanted() and gives up as soon as it returns true.
 *
 * Registration changes and scard_run_exclusive pause the main-task watchdog
 * (cdc_core/MainWatchdog.h) while they wait: an APDU in progress may run for
 * minutes (RSA-4096 key generation) and ends on its own.
 */

#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "cdc_scard/apdu.h"
#include "cdc_core/feedback_report.h"

#ifdef __cplusplus
extern "C" {
#endif

// Maximum number of applets that can be registered at once.
#define SCARD_MAX_APPLETS 8

typedef struct {
    const char *name;              // Unique applet identifier, e.g. "openpgp"
    const uint8_t *aid;            // Registered AID
    uint8_t aid_len;               // Length of aid
    // Returns the response length including SW1-SW2, at least 2 and at most
    // resp_max.
    int  (*process_apdu)(const uint8_t *cmd, size_t cmd_len,
                         uint8_t *resp, size_t resp_max);
    void (*deselect)(void);        // Wipe PIN/session/chaining state
    // True for commands the badge lock refuses: no PIN or credential of the
    // applet authorizes them, or only a public factory credential. Called for parsed APDUs only; while locked an
    // unparsable APDU is refused when the hook is set. NULL: the
    // dispatcher refuses nothing; the applet's own PIN or credential guards
    // every command.
    bool (*refused_while_locked)(const apdu_t *apdu);
    // Service named in the badge's feedback for a refused command.
    feedback_service_t feedback_service;
    // INS that fetches the rest of a chained response, 0 for GET RESPONSE (C0).
    uint8_t ins_get_response;
} scard_applet_t;

// Register an applet. The struct is copied; aid/name must stay valid for
// the applet's lifetime. make_default routes pre-SELECT traffic to it.
bool scard_register_applet(const scard_applet_t *applet, bool make_default);

// Remove a previously registered applet by name. Waits for an APDU in
// progress to finish; on return the applet is never called again.
void scard_unregister_applet(const char *name);

// Sets the filter that hides applets: one whose name it refuses is not
// selectable and gets no APDU, but stays registered. The filter runs under the
// dispatcher lock on every APDU; NULL hides nothing.
void scard_set_filter(bool (*allowed)(const char *name));

// Route one APDU to the appropriate applet (see file header for semantics).
// Returns the response length including SW1-SW2, or -1 when resp_max is below
// 2 or the applet returned a length outside 2..resp_max.
int scard_dispatch_apdu(const uint8_t *cmd, size_t cmd_len,
                        uint8_t *resp, size_t resp_max);

// Card-level reset: deselect every registered applet and clear the selection.
// Called on CCID ICC power-on/off, USB bus reset and by the first APDU after
// the applets were locked.
void scard_reset(void);

// True when an applet of this name is registered. For applet callbacks only:
// it reads the table under the dispatcher lock the callback runs under.
bool scard_applet_registered(const char *name);

// Run fn(ctx) under the dispatcher lock, so no applet callback runs at the
// same time: a main-task change of applet state (a setting in the badge menu).
// fn follows the callback rules above.
void scard_run_exclusive(void (*fn)(void *ctx), void *ctx);

// True while scard_register_applet, scard_unregister_applet,
// scard_run_exclusive or scard_reset waits for the dispatcher lock. Safe to
// call from an applet callback.
bool scard_lock_wanted(void);

#ifdef __cplusplus
}
#endif
