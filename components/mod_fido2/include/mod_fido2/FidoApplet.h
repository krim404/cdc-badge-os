/*
 * FIDO applet on the smart card interface (AID A0 00 00 06 47 2F 00 01),
 * framed as ISO 7816 describes in CTAP 2.1 section 11.3.
 *
 *   00 A4 04 00  SELECT: starts a new session, answers "U2F_V2", or
 *                "FIDO_2_0" while alwaysUv disables U2F
 *   80 10 P1 00  NFCCTAP_MSG: CTAP command byte and CBOR; 90 10 for every
 *                block of a chain but the last. With P1 80 a request that
 *                takes longer answers 9100 and one CTAP_STATUS_* byte,
 *                otherwise it blocks while the CCID driver sends time
 *                extensions
 *   80 11 P1 00  NFCCTAP_GETRESPONSE: 9100 and the status, or the response;
 *                P1 11 cancels the request first
 *   80 12 01 00  NFCCTAP_CONTROL END: ends the session until the next SELECT
 *   00 01, 02, 03  U2F raw messages, blocking
 *   00/80 C0     GET RESPONSE of a response sent in parts
 *
 * Requests run on the fido2 task, in the CTAP core the HID transport uses. A
 * session ends with SELECT, END, the selection of another applet, a card
 * reset, a USB reset and the badge lock; it cancels its running request and
 * loses its response and its CTAP state (ctap2_end_session).
 */

#pragma once

#include "cdc_scard/applet.h"

/// Applet descriptor for scard_register_applet().
const scard_applet_t* fido_applet();

/// Runs the queued request, if any, and drops the CTAP state of ended
/// sessions. Called by the fido2 task only.
void fido_applet_run();
