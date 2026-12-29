/*
 * On-badge feedback for critical operations.
 *
 * The function that performs a critical operation reports its outcome once,
 * at the point where the outcome is known, from whatever task it runs on:
 * signing, decryption or authentication with a private key, an OATH or HMAC
 * code, a FIDO2 registration, key creation, import and deletion, PIN or
 * credential verification and change, resets, backup export and import, a
 * received key, a security policy change, a change of the data stored with a
 * credential, a request the badge lock refuses, and a USB data connection.
 * Pure reads report nothing. Every entry point (GUI, shell, USB applet,
 * plugin) reaches the same reporting function, so one operation yields one
 * report.
 *
 * feedback_report() never waits for the UI: it queues the report and the main
 * task shows it as a toast. Critical reports are never dropped or hidden and
 * survive a software reset until shown; a PIN verification followed by the
 * signature it authorizes shows one message (ordering and merging rules in
 * FeedbackQueue.h, display rules in cdc_os_ui/FeedbackPresenter.h).
 */

#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Service named in the toast. */
typedef enum {
    FEEDBACK_SVC_BADGE,     // Badge PIN, lock and system settings
    FEEDBACK_SVC_GPG,       // OpenPGP card
    FEEDBACK_SVC_PIV,
    FEEDBACK_SVC_FIDO2,
    FEEDBACK_SVC_OATH,      // OATH accounts (TOTP/HOTP)
    FEEDBACK_SVC_HMAC,      // HMAC-SHA1 challenge-response (OTP HID, BLE)
    FEEDBACK_SVC_PASSWORD,  // Password manager
    FEEDBACK_SVC_SHELL,     // Serial shell (USB or BLE)
    FEEDBACK_SVC_BACKUP,
    FEEDBACK_SVC_TRANSFER,  // Badge-to-badge transfer
    FEEDBACK_SVC_PLUGIN,    // Plugin; the detail names the plugin
    FEEDBACK_SVC_USB,
    FEEDBACK_SVC_HSMAUTH,   // YubiHSM Auth
    FEEDBACK_SVC_OTP,       // Slots of the Yubico OTP application
    FEEDBACK_SVC_COUNT
} feedback_service_t;

/** Operation whose outcome is reported. */
typedef enum {
    FEEDBACK_OP_SIGN,
    FEEDBACK_OP_DECRYPT,          // Decryption or key agreement
    FEEDBACK_OP_AUTHENTICATE,     // Authentication with a private key
    FEEDBACK_OP_CODE,             // One-time code or challenge-response
    FEEDBACK_OP_REGISTER,         // FIDO2 credential registration
    FEEDBACK_OP_VERIFY,           // PIN, password or access key check
    FEEDBACK_OP_CHANGE_PIN,       // PIN, password or access key change
    FEEDBACK_OP_KEY_CREATE,
    FEEDBACK_OP_KEY_IMPORT,
    FEEDBACK_OP_KEY_DELETE,
    FEEDBACK_OP_RESET,
    FEEDBACK_OP_SETTINGS,         // Security-relevant setting or data change
    FEEDBACK_OP_BACKUP_EXPORT,
    FEEDBACK_OP_BACKUP_IMPORT,
    FEEDBACK_OP_RECEIVE,          // Key received from another badge
    FEEDBACK_OP_LOCK_REFUSED,     // Request refused while the badge is locked
    FEEDBACK_OP_CONNECT,          // A USB host enumerated the badge
    FEEDBACK_OP_POLICY,           // Security policy change (FIDO2 alwaysUv, minimum PIN length, OpenPGP UIF, PIV touch)
    FEEDBACK_OP_KEY_UPDATE,       // Change of the data stored with a credential
    FEEDBACK_OP_KEY_SOFTWARE,     // Key created or imported: software on the ESP32, not the secure element
    FEEDBACK_OP_RUN,              // Failed: a plugin that trapped or exceeded its call time was stopped
    FEEDBACK_OP_COUNT
} feedback_op_t;

/** Outcome of the operation. */
typedef enum {
    FEEDBACK_OK,
    FEEDBACK_FAILED,
    FEEDBACK_WRONG,    // Wrong PIN or credential; see remaining
    FEEDBACK_BLOCKED,  // PIN or credential blocked
    FEEDBACK_DECLINED, // The user answered N on the badge
    FEEDBACK_CANCELLED, // Cancelled on the badge or by the system before it ran
    FEEDBACK_NO_ANSWER, // The user did not answer on the badge in time
} feedback_result_t;

/** Remaining attempts not known or not applicable. */
#define FEEDBACK_REMAINING_UNKNOWN (-1)

/**
 * Reports the outcome of a critical operation. Safe from any task, never
 * blocks on the UI.
 */
void feedback_report(feedback_service_t service, feedback_op_t op, feedback_result_t result);

/**
 * Reports a PIN or credential check: FEEDBACK_OK when accepted, otherwise
 * FEEDBACK_BLOCKED when remaining is 0 and FEEDBACK_WRONG with the attempts
 * left (FEEDBACK_REMAINING_UNKNOWN when the service has no counter).
 */
void feedback_report_verify(feedback_service_t service, bool accepted, int remaining);

/** Same as feedback_report_verify() with a detail (see feedback_report_detail()). */
void feedback_report_verify_detail(feedback_service_t service, bool accepted, int remaining,
                                   const char *detail);

/**
 * Reports with a detail shown next to the service: the plugin name, a FIDO2
 * relying party or the shell transport. Truncated to fit; NULL for none.
 */
void feedback_report_detail(feedback_service_t service, feedback_op_t op,
                            feedback_result_t result, const char *detail);

/**
 * Reports an operation a host repeats during one connection (OATH codes an
 * authenticator app polls). A success is shown only when it starts a host
 * session of the service: the first since a USB host enumerated the badge, or
 * the first after FeedbackSession::kIdleMs without one (FeedbackQueue.h).
 * Other successes reach only the agent trace. A failure is always shown and
 * does not count as an operation of the session.
 */
void feedback_report_session(feedback_service_t service, feedback_op_t op,
                             feedback_result_t result);

/**
 * Drops the critical reports kept over a restart that were not shown yet. Used
 * by the full wipe. Safe from any task.
 */
void feedback_discard_stored(void);

/**
 * Marks a USB MSC write by the host. The main task shows a persistent
 * indicator from the first write until no write arrived for
 * MscWriteIndicator::kIdleMs (FeedbackQueue.h). Safe from any task, never blocks.
 */
void feedback_msc_write(void);

/**
 * Sets whether a USB host has the badge enumerated (configured). The change
 * to enumerated reports FEEDBACK_SVC_USB / FEEDBACK_OP_CONNECT; the main task
 * shows a status bar marker while it lasts. Safe from any task.
 */
void feedback_usb_data(bool enumerated);

#ifdef __cplusplus
}
#endif
