---
title: FIDO2 / CTAP details
description: The verifiable CTAP protocol surface of the badge - commands, ClientPIN, COSE algorithms, credProtect, sign counters and attestation format.
sidebar:
  order: 11
---

This page documents the FIDO2 / CTAP protocol surface the badge actually
implements, as found in `components/mod_fido2/`. It is descriptive of the
firmware, not of the FIDO specification: where a feature is advertised but not
implemented, it is called out.

For the generated code reference, see the
[Code reference](/api/).

Two transports lead to one authenticator: CTAPHID on the FIDO HID interface and
the FIDO applet on the smart card interface. Both run on the `fido2` task in the
same CTAP core, one request at a time, with the same prompts, lock rules, PIN
counters and reset window; [Sessions](#sessions) describes what they share.

## Transport (CTAPHID)

| Property | Value |
| --- | --- |
| Transport | USB HID, FIDO Alliance usage page (CTAPHID) |
| Report / packet size | 64 bytes |
| CTAPHID commands handled | `INIT`, `PING`, `WINK`, `CANCEL`, `CBOR`, `MSG` |
| Capability flags (INIT) | `WINK \| CBOR` |
| CTAPHID message buffer | 2048 bytes per channel, for requests and responses; getInfo reports it as `maxMsgSize` |

Channels follow CTAP 2.1 section 11.2: a channel exists only after `INIT` on
the broadcast CID; `INIT` on an allocated CID resynchronises it and discards its
transaction; an initialization packet on an unallocated CID gets
`ERR_INVALID_CHANNEL`, a continuation packet without a message in assembly is
ignored. One message is assembled at a time: an initialization packet on
another channel meanwhile gets `ERR_CHANNEL_BUSY`. With all 8 channels in use a
new one replaces the least recently active idle channel. A response is sent
completely before the next packet is read; a packet counts as sent only after
the USB write succeeded.

`CANCEL` is taken when the packet arrives, also while a prompt waits for the
user: on the CID of the `CBOR` request in progress it ends that request with
`CTAP2_ERR_KEEPALIVE_CANCEL`, otherwise it is ignored. `CANCEL` itself is never
answered (CTAP 2.1 section 11.2.9.1.5).

All CTAPHID and CTAP2 session state (channels, partial messages, pending
responses, the pinUvAuthToken, `getNextAssertion` and enumeration state)
belongs to one USB configuration. Stopping the module, a re-enumeration and
another host discard it; an open prompt is denied, and no response or
keepalive of an earlier configuration is sent.

`MSG` carries CTAP1 / U2F APDUs (`VERSION`, `REGISTER`, `AUTHENTICATE`, U2F Raw
Message Formats v1.2); `CBOR` carries CTAP2 commands.

- APDUs are accepted in short and extended length encoding, each with or
  without `Le`, and in the older 9-byte `VERSION` form. `Lc` must match the
  APDU length and the data must have the exact length of the instruction
  (`VERSION` none, `REGISTER` 64 bytes, `AUTHENTICATE` 65 bytes plus the key
  handle); anything else answers `6700`.
- `REGISTER` answers `05 || public key || key handle (64) || attestation
  certificate || DER signature`. The certificate is checked before the prompt:
  no touch is asked for a registration that cannot be answered. A U2F
  credential is non-discoverable and never replaces another one. A dummy
  application parameter (32 equal bytes, used by clients to let the user pick
  the device) shows the device-selection prompt and gets an attested response
  for a throwaway key; nothing is stored.
- `AUTHENTICATE` always asks for a touch: only `P1=0x03` (enforce user
  presence) signs, `P1=0x07` (check-only) answers `6985` without signing, and
  any other mode, including `P1=0x08` (dont-enforce), is rejected with `6A80`.
  An Ed25519 credential and one with credProtect `userVerificationRequired` are
  no U2F key handles (`6A80`): U2F signs with P-256 only and cannot verify the
  user.
- REGISTER and AUTHENTICATE block while the prompt waits (up to 30 seconds,
  `KEEPALIVE` with `UPNEEDED` meanwhile) and answer `6985` when it is denied or
  times out.
- While `alwaysUv` is on, U2F is disabled (CTAP 2.1 section 7.2.4): `REGISTER`
  and `AUTHENTICATE` answer `6986` (SW_COMMAND_NOT_ALLOWED) at once and getInfo
  drops `U2F_V2`.
- Internal failures (attestation unavailable, key creation, signing, a counter
  that cannot be stored) answer `6F00`.

## Transport (smart card)

`components/mod_fido2/src/FidoApplet.cpp` serves the FIDO applet, AID
`A0 00 00 06 47 2F 00 01`, on the CCID interface next to OpenPGP, PIV and OATH.
The framing is the one of CTAP 2.1 section 11.3; `ykman` uses it. The applet is
registered while the FIDO2 module runs. It does not bring up the CCID interface
itself: with the OpenPGP, PIV and 2FA modules all off there is no smart card.

| APDU | Meaning |
| --- | --- |
| `00 A4 04 00` | SELECT: starts a new session; answers `U2F_V2`, or `FIDO_2_0` while `alwaysUv` disables U2F |
| `80 10 P1 00` | NFCCTAP_MSG: CTAP command byte and CBOR, in short or extended encoding |
| `90 10 P1 00` | one block of a chain that goes on; answers `9000`. The last block has CLA `80` |
| `80 11 00 00` | NFCCTAP_GETRESPONSE: the status or the response of the running request |
| `80 11 11 00` | the same after cancelling the request, which then ends with `CTAP2_ERR_KEEPALIVE_CANCEL` |
| `80 12 01 00` | NFCCTAP_CONTROL END: ends the session; every command answers `6985` until the next SELECT |
| `00 01`, `00 02`, `00 03` | U2F REGISTER, AUTHENTICATE, VERSION, as over CTAPHID `MSG` |
| `00 C0 00 00` or `80 C0 00 00` | GET RESPONSE: the next part of a response announced with `61xx` |

- With P1 `80` the host says that it polls. A request without a response after
  200 ms then answers `9100` with one status byte: `01` processing, `02` the
  badge waits for the user.
- With P1 `00`, and for U2F, the command blocks until the response is there; the
  CCID driver sends a time extension every second meanwhile. When the badge
  itself needs the card interface (a module stops), the command is cancelled and
  answers `6985`.
- A request holds at most 2048 bytes (`maxMsgSize`), collected from all blocks;
  more answers `6700` and drops the chain. Any other command drops it as well.
- A response goes out in parts of at most 256 bytes for short APDUs and whole
  for extended ones.
- Other status words: `6A86` for a wrong P1 or P2, `6700` for a malformed APDU
  or an empty request, `6985` without a request or response to answer with,
  `6D00` and `6E00` for an unknown INS or CLA.

## Sessions

There is one authenticator state. Each part of it belongs to the session that
created it. All CTAPHID channels of one USB configuration form one session;
every SELECT of the applet starts another one.

| State | Serves | Ends with |
| --- | --- | --- |
| pinUvAuthToken | its session | a new token in any session, its timers, a wrong PIN, a PIN change, the badge lock, authenticatorReset, the end of its session |
| `getNextAssertion`, credential management `getNext` | its session and CTAPHID channel | any other CTAP2 command in any session, 30 seconds, the last element, an error, the end of its token or session |
| largeBlobs write | its session | a new write, the last fragment, authenticatorReset, the end of its session |
| Running request and its response | the session that sent it | the end of its session: the prompt closes and nobody gets the response |
| Key agreement key pair | every session: hosts see only the public key | a wrong PIN on any path, authenticatorReset, a new USB configuration |
| ClientPIN mismatch run | every session | a correct ClientPIN PIN or a restart, never the end of a session |

A smart card session ends with SELECT, NFCCTAP_CONTROL END, the selection of
another applet, a card reset or power-off, a USB reset and the badge lock (the
first APDU after a lock resets the card, so the host has to SELECT again). The
HID session ends with a new USB configuration or when the module stops. The end
of one session leaves the state of the other one alone.

A FIDO2 reset ends every state in the table except the mismatch run, on both
transports, whichever way it was started: authenticatorReset, DEVICE RESET of
the management applet or the badge menu (`fido2_factory_reset`). A request that
waits for the user meanwhile ends with `CTAP2_ERR_KEEPALIVE_CANCEL` and creates
no credential.

## authenticatorGetInfo

The `getInfo` response is a 16-entry map:

| Key | Field | Value |
| --- | --- | --- |
| 0x01 | versions | `FIDO_2_0`, `FIDO_2_1`, `U2F_V2` (not while `alwaysUv` is on) |
| 0x02 | extensions | `credProtect`, `hmac-secret`, `hmac-secret-mc`, `largeBlobKey`, `minPinLength` |
| 0x03 | aaguid | `CDCBAD6E39C30001BAD6E00100000001` |
| 0x04 | options | see below |
| 0x05 | maxMsgSize | 2048 |
| 0x06 | pinUvAuthProtocols | `[2, 1]` |
| 0x07 | maxCredentialCountInList | 8 |
| 0x08 | maxCredentialIdLength | 64 |
| 0x09 | transports | `["usb"]` |
| 0x0A | algorithms | ES256, EdDSA |
| 0x0B | maxSerializedLargeBlobArray | 1024 |
| 0x0C | forcePINChange | true while the badge PIN must be changed before a token is issued |
| 0x0D | minPINLength | current floor (default 4) |
| 0x10 | maxRPIDsForSetMinPINLength | 8 |
| 0x14 | remainingDiscoverableCredentials | free credential slots |
| 0x1D | maxPINLength (CTAP 2.2) | 8 |

### Options

Keys are emitted in CTAP canonical order (by length, then bytewise).

| Option | Value | Meaning |
| --- | --- | --- |
| `ep` | absent without an enterprise RP ID list; otherwise whether enterprise attestation is on | see [Enterprise attestation](#enterprise-attestation) |
| `rk` | true | Resident / discoverable keys supported |
| `up` | true | User presence supported |
| `plat` | false | Removable authenticator |
| `alwaysUv` | current state | Whether every operation requires user verification |
| `credMgmt` | true | Credential management supported |
| `authnrCfg` | true | authenticatorConfig supported |
| `clientPin` | true once the badge PIN is set, false before | ClientPIN supported; `true` means a PIN is set |
| `largeBlobs` | true | authenticatorLargeBlobs supported |
| `pinUvAuthToken` | true | pinUvAuthToken supported |
| `setMinPINLength` | true | setMinPINLength supported |
| `makeCredUvNotRqd` | true, false while `alwaysUv` is on | Non-discoverable credentials without user verification |

There is no `uv` option: the badge has no built-in user verification (CTAP 2.1
6.4: a device that only does Client PIN does not return it).

## Supported CTAP2 commands

| Command | Code | Status |
| --- | --- | --- |
| makeCredential | 0x01 | Implemented |
| getAssertion | 0x02 | Implemented |
| getInfo | 0x04 | Implemented |
| clientPIN | 0x06 | Implemented |
| reset | 0x07 | Implemented (requires on-device user presence) |
| getNextAssertion | 0x08 | Implemented |
| credentialManagement | 0x0A | Implemented; every subcommand except the two `getNext` continuations requires `pinUvAuthParam` = HMAC(pinUvAuthToken, subCommand ‖ subCommandParams) from a token with the `cm` permission |
| selection | 0x0B | Implemented (user presence only) |
| largeBlobs | 0x0C | Implemented |
| authenticatorConfig | 0x0D | Implemented (toggleAlwaysUv, setMinPINLength, enableEnterpriseAttestation) |
| bioEnrollment | 0x09 | **Not dispatched** (`CTAP1_ERR_INVALID_COMMAND`) |

:::caution[bioEnrollment is not implemented]
The badge reports version `FIDO_2_1` but has no biometric sensor, so
BioEnrollment (0x09) is not handled. Do not rely on it.
:::

## COSE algorithms and curves

| Algorithm | COSE id | Curve | Used for |
| --- | --- | --- | --- |
| ES256 | -7 | P-256 (secp256r1) | Credential keys, attestation |
| EdDSA | -8 | Ed25519 | Credential keys |
| ECDH-ES + HKDF-256 | -25 | P-256 | ClientPIN key agreement |

makeCredential selects ES256 -> P-256 or EdDSA -> Ed25519 from the
`public-key` entries of `pubKeyCredParams`; a list without either yields
`CTAP2_ERR_UNSUPPORTED_ALGORITHM`, a missing list
`CTAP2_ERR_MISSING_PARAMETER`, both before any prompt.

## Request parsing

Requests are read as CTAP2 canonical CBOR (CTAP 2.1 section 8): a tag, a
length or integer not in its shortest form, a container nested deeper than 8
or with more than 256 entries, a value of the wrong type, or a string longer
than the badge accepts ends the request with `CTAP2_ERR_INVALID_CBOR` before
any prompt. Unknown map keys are skipped. Accepted lengths: `rp.id` up to 255
bytes (rpIdHash is taken over the full ID; the stored copy keeps at most 63
bytes, shortened as CTAP 2.1 6.8.7 describes: scheme prefix, U+2026, end of
the ID), `user.id` up to 64 bytes. makeCredential stores `user.name` and
`user.displayName` up to 64 bytes each (cut on a UTF-8 character boundary,
WebAuthn Level 2 section 6.4.1). A credential ID of another length than 64 bytes in
an `allowList` or `excludeList` names no credential of the badge and is
skipped.

## ClientPIN

| Aspect | Value |
| --- | --- |
| pinUvAuthProtocol | 2 and 1; every subcommand except getPINRetries needs one of them (`CTAP2_ERR_MISSING_PARAMETER` when absent, `CTAP1_ERR_INVALID_PARAMETER` for any other value). The same rule holds for every command that carries a `pinUvAuthParam` |
| Request map | every key an unsigned integer, otherwise `CTAP2_ERR_INVALID_CBOR`; read once for all subcommands |
| Platform key | COSE EC2 on P-256 with 32-byte x and y and alg ECDH-ES+HKDF-256 when present; any other key, or one that fails ECDH, yields `CTAP1_ERR_INVALID_PARAMETER` without using an attempt |
| Key agreement | COSE EC2, P-256, alg ECDH-ES+HKDF-256 |
| Key agreement key | Generated at first use; regenerated after every wrong badge PIN on any path (ClientPIN, keypad, serial, PIV), kept across successful token requests |
| Protocol-2 encryption | AES-256-CBC, 16-byte IV prefixed to ciphertext |
| pinUvAuthParam | HMAC-SHA-256(key, message): exactly 32 bytes for protocol 2, the first 16 bytes for protocol 1, compared in constant time |
| PIN retries (max) | 3: the remote badge PIN counter, shared with serial console and PIV; the keypad has its own |

Subcommands:

| Subcommand | Code | Status |
| --- | --- | --- |
| getPINRetries | 0x01 | Implemented; reports `pinRetries` and `powerCycleState` (no `uvRetries`: no built-in user verification) |
| getKeyAgreement | 0x02 | Implemented |
| setPIN | 0x03 | Implemented; only while the badge is not provisioned |
| changePIN | 0x04 | Implemented |
| getPinToken | 0x05 | Implemented; grants `mc` and `ga`, bound to the RP of the first use; `permissions` or `rpId` in the request yield `CTAP1_ERR_INVALID_PARAMETER` |
| getPinUvAuthTokenUsingPinWithPermissions | 0x09 | Implemented; `permissions` 0 yields `CTAP1_ERR_INVALID_PARAMETER`, `be` yields `CTAP2_ERR_UNAUTHORIZED_PERMISSION`, undefined bits are ignored |
| any other | | `CTAP2_ERR_INVALID_SUBCOMMAND` |

The FIDO PIN is the badge PIN. The badge compares the decrypted PIN hash with
the stored badge PIN through the remote retry counter, so every ClientPIN
attempt counts against the same three attempts as the serial console and PIV,
never against the keypad (see
[Keypad and remote attempts](/security/pin-lockout/#keypad-and-remote-attempts)).
`pinRetries` reports the remote counter.

- **setPIN** (CTAP 2.1 section 6.5.5.5) sets the first badge PIN of a badge that
  is not provisioned (`clientPin` false), the same step as the on-device
  first-PIN wizard. On a provisioned badge it returns `CTAP2_ERR_PIN_AUTH_INVALID`.
- **changePIN** (CTAP 2.1 section 6.5.5.6) replaces the badge PIN through the
  change path of the on-device wizard and the serial console, and invalidates
  the current pinUvAuthToken.
- The new PIN follows the badge PIN rules: 4 to 8 digits, at least the
  `minPINLength` floor, distinct from the duress PIN, and while
  `forcePINChange` is set distinct from the current PIN. Any other PIN yields
  `CTAP2_ERR_PIN_POLICY_VIOLATION`. A `pinUvAuthParam` that does not match yields
  `CTAP2_ERR_PIN_AUTH_INVALID` and uses no attempt.
- The setPIN and changePIN handlers implement both PIN/UV auth protocols.
  Protocol 1 authenticates with the first 16 bytes of HMAC-SHA-256 under
  SHA-256(Z) and encrypts with a zero IV; protocol 2 authenticates with the full
  HMAC under the "CTAP2 HMAC key" and encrypts under the "CTAP2 AES key" with a
  random IV.

PIN states for getPinToken, getPinUvAuthTokenUsingPinWithPermissions and
changePIN (CTAP 2.1 section 6.5.5):

| State | Result |
| --- | --- |
| No badge PIN | `CTAP2_ERR_PIN_NOT_SET` |
| Wrong PIN | `CTAP2_ERR_PIN_INVALID`; one attempt used, key agreement key regenerated |
| Keypad lockout running (no keypad attempt left until the timer expires) | `CTAP2_ERR_PIN_AUTH_BLOCKED`; no attempt used; `pinRetries` 3, the attempts the badge allows after the timer |
| Remote attempts used up (until the next correct keypad PIN) | `CTAP2_ERR_PIN_AUTH_BLOCKED`; no attempt used; `pinRetries` 3, the attempts the badge allows after the keypad unlock |
| PIN storage locked while the chip or the device secret is unreadable | `CTAP2_ERR_PIN_AUTH_BLOCKED`; `pinRetries` 3 |
| Three consecutive ClientPIN mismatches since power-up | `CTAP2_ERR_PIN_AUTH_BLOCKED` until the badge is replugged or rebooted; no attempt used; `powerCycleState` true |
| PIN record missing or unreadable (only a full wipe recovers the badge) | `CTAP2_ERR_PIN_BLOCKED`; `pinRetries` 0 |
| `forcePINChange` set, right PIN | no token: getPinToken `CTAP2_ERR_PIN_INVALID`, getPinUvAuthTokenUsingPinWithPermissions `CTAP2_ERR_PIN_POLICY_VIOLATION` (CTAP 2.1 6.5.5.7); no attempt used. changePIN works and clears it |

`CTAP2_ERR_PIN_BLOCKED` tells the platform that only a reset helps, so the badge
sends it only for the state that needs a wipe. The keypad lockout ends by itself
and used-up remote attempts end with the next keypad unlock; both answer
`CTAP2_ERR_PIN_AUTH_BLOCKED`.

A correct ClientPIN PIN ends a run of mismatches. The mismatch that uses the
last remote attempt also counts toward the run, so after three wrong ClientPIN
PINs the badge needs both a correct PIN on its keypad and a power cycle before
the next ClientPIN attempt.

### pinUvAuthToken permissions

The permission bits `mc`, `ga`, `cm`, `lbw` and `acfg` are granted on request;
`be` (bioEnrollment) is refused with `CTAP2_ERR_UNAUTHORIZED_PERMISSION`, the
badge has no biometric sensor. `mc`/`ga` serve makeCredential and
getAssertion, `cm` credentialManagement, `lbw` authenticatorLargeBlobs writes
and `acfg` authenticatorConfig. One check serves every command: the token must
be usable (see the lifetime below), carry the permission, and the
`pinUvAuthParam` must match. A command without `pinUvAuthParam` where one is
required gets `CTAP2_ERR_PUAT_REQUIRED`.

## makeCredential behaviour

User verification follows CTAP 2.1 section 6.1.2:

- A zero-length `pinUvAuthParam` asks for a touch ("Use this device?") and then
  answers `CTAP2_ERR_PIN_INVALID` when a badge PIN is set,
  `CTAP2_ERR_PIN_NOT_SET` otherwise, `CTAP2_ERR_OPERATION_DENIED` when denied.
- A `pinUvAuthParam` needs `pinUvAuthProtocol` 1 or 2: a missing protocol
  yields `CTAP2_ERR_MISSING_PARAMETER`, any other value
  `CTAP1_ERR_INVALID_PARAMETER`; a malformed parameter `CTAP2_ERR_INVALID_CBOR`.
- `up` must be true (false yields `CTAP2_ERR_INVALID_OPTION`). `uv=true` without
  a `pinUvAuthParam` yields `CTAP2_ERR_INVALID_OPTION` (no built-in UV); next to
  a `pinUvAuthParam` it is ignored.
- Without a `pinUvAuthParam` a discoverable credential (`rk=true`) needs no PIN
  only while no badge PIN is set; with a PIN set the request gets
  `CTAP2_ERR_PUAT_REQUIRED` and the platform asks for the PIN
  (`makeCredUvNotRqd`). A non-discoverable credential needs no PIN.
- When `alwaysUv` is enabled (see authenticatorConfig), every request without a
  `pinUvAuthParam` is rejected with `CTAP2_ERR_PUAT_REQUIRED`.
- An `excludeList` naming a stored credential of the request RP ends the
  request with `CTAP2_ERR_CREDENTIAL_EXCLUDED` after a touch; a credential with
  credProtect `userVerificationRequired` counts only for a request with a
  verified `pinUvAuthParam`.
- User presence is always requested on the device before a key is created.
- The browser probe RP IDs `.dummy` and `make.me.blink` pass the same checks
  up to the options (algorithm, `up`, `uv`), then show the device-selection
  prompt ("Use this device?"); after the touch they get a self-attested
  response of a throwaway key, no slot is used and nothing is stored.
- A discoverable credential replaces the discoverable credential of the same
  RP-ID + user handle. The new credential takes a free slot; the old one is
  deleted only once the new one and its response are complete. Without a free
  slot the request gets `CTAP2_ERR_KEY_STORE_FULL` and nothing is deleted; any
  other failure to create the key or its record gets `CTAP2_ERR_OTHER`. A
  non-discoverable credential never replaces another one.
- The attestation certificate is checked before the prompt, so the user is
  never asked to approve a registration that cannot be attested.
- authenticatorSelection and authenticatorReset answer
  `CTAP2_ERR_USER_ACTION_TIMEOUT` when the prompt times out (CTAP 2.1 6.9, 6.6); makeCredential and getAssertion answer
  `CTAP2_ERR_OPERATION_DENIED` for a timeout as for a denial (6.1.2 step 14,
  6.2.2 step 9).
- Attestation is always returned (see below).

### credProtect

The `credProtect` extension (levels 1-3) is parsed at registration, stored with
the credential, echoed in the authenticator-data extensions, and reported by
credential management (defaulting to level 1 when unset).

`credProtect` is enforced in `getAssertion`: a level-3 credential
(`userVerificationRequired`) is used only when the request carried a verified
pinUvAuthParam, and a level-2 credential
(`userVerificationOptionalWithCredentialIDList`) additionally needs an
`allowList` entry when no user verification was performed. Without an
`allowList` only discoverable (resident) credentials of the RP are considered.

## getAssertion and sign counters

- With no `allowList` (an empty one counts as absent), all resident
  credentials for the RP are returned (discoverable flow), with
  `getNextAssertion` iterating the rest. An `allowList` that names no stored
  credential of the RP ends with `CTAP2_ERR_NO_CREDENTIALS`.
- The `user` member carries the user handle for discoverable credentials; the
  user name and display name are added only when the request was user-verified (CTAP 2.1 6.2.2
  step 12.3).
- `getNextAssertion` and the credential management `getNext` subcommands
  continue only the stateful command directly before them, on the same CTAPHID
  channel, within 30 seconds of its previous call, and with the
  pinUvAuthToken that authenticated it. Any other command, another channel, an
  error, the last element or the timeout discards the state; a continuation
  without state gets `CTAP2_ERR_NOT_ALLOWED` (CTAP 2.1 section 6, 6.3).
- The assertion is always made for the request `rpId`, the RP shown in the
  prompt. The getAssertion extensions processed are `largeBlobKey` and
  `hmac-secret`.
- The WebAuthn `appid` and `appidExclude` extensions are client extensions
  (WebAuthn Level 2 sections 10.1 and 10.2: no authenticator input or
  processing); the badge serves both ways a client takes. Over U2F, the client
  sends `AUTHENTICATE` with SHA-256(AppID) as application parameter (check-only
  `0x07` for `appidExclude`). Over CTAP2, the client asks with the AppID as
  `rpId`: a credential registered over U2F under that AppID (application
  parameter = SHA-256(AppID)) is found through `allowList`, signed and counted
  like any other credential, and an `excludeList` naming it ends makeCredential
  with `CTAP2_ERR_CREDENTIAL_EXCLUDED` (CTAP 2.1 section 10.4: a credential
  created over CTAP1/U2F must be assertable over CTAP2). A silent probe
  (`up=false`) finds it as well.
- authData flags: `UP` (0x01) is set when user presence was requested; `UV`
  (0x04) is set when a pinUvAuth token was verified for that request. The
  verification never carries over to a later request.
- The badge lock does not gate FIDO2: every request with user presence needs
  the approval key press on the presence prompt, which appears on the lock
  screen as well, and nothing else. While the badge is locked, a silent
  getAssertion (`up=false`) without `allowList` and without a verified
  pinUvAuth token answers `CTAP2_ERR_NO_CREDENTIALS`. The badge PIN never sets `UV`; only a verified pinUvAuth token
  does.
  `getNextAssertion` responses carry the same `UP` and `UV` flags and the same
  user rules as the getAssertion that started the enumeration, without
  `numberOfCredentials`.
- The user-presence prompt is shown with `ViewStack::pushPrompt`: it is
  rendered synchronously, buffered keys are dropped and keys count only after
  all keys were released. While a PIN entry is the current view no prompt is
  shown and user presence is denied. An approval counts only after the prompt
  was on the panel for one second.
- The prompt waits 30 seconds for an answer, sending `KEEPALIVE` with status
  `UPNEEDED` meanwhile. The prompt owns the view stack exclusively.
  The prompt runs on the main task: the fido2 task posts the request and
  waits. A timeout, a host cancel, the N+Y rescue chord and the bootloader
  mode close it; the timeout ends the request as timed out, the others deny
  user presence. The inactivity auto-lock waits until the request has ended
  (`HostOperation`). Holding <kbd>N</kbd> on the prompt denies it
  like a short <kbd>N</kbd>. The result of the operation (registered,
  authenticated, failed) is reported once it ended and shown after the prompt
  closed (`feedback_report.h`).
- `authenticatorReset` is accepted only within 10 seconds after boot or after
  the first host configuration that follows a cable change (USB input power
  lost and back); a re-enumeration by the host or the badge does not open it
  (`CTAP2_ERR_NOT_ALLOWED` otherwise). The same rule holds over the smart card.
  **Allow reset by PC** in the WebAuthn menu of the badge opens the window as
  well: the slot reports "no card" for 5 seconds (`ccid_remove_card`), and the
  window starts when the card is back. Hosts that wait for the user to take the
  key off the reader (`ykman fido reset` without `-f`) continue then. It shows a dedicated "RESET FIDO2"
  prompt naming the consequence, also on the lock screen. It
  deletes the key and the record of every FIDO2 slot, also slots without a
  readable record, the large-blob array, `alwaysUv`, the minimum PIN length with
  its RP ID list and `forcePINChange`, switches enterprise attestation off, and discards the session state (pinUvAuthToken, key agreement key,
  `getNextAssertion`, enumerations, a running largeBlobs write). A slot or
  setting that cannot be deleted yields `CTAP2_ERR_OTHER`. The badge PIN stays.
- A pinUvAuthToken is accepted for `makeCredential` / `getAssertion` only with
  the matching `mc` / `ga` permission and, when the token was issued for an
  `rpId`, only for that RP. A token issued without `rpId` is bound to the RP of
  its first verified `makeCredential` / `getAssertion`.
- A pinUvAuthToken ends when it is not used within 30 seconds of its issue,
  10 minutes after its issue, after any wrong badge PIN and any badge PIN
  change (ClientPIN, keypad, serial console, PIV), when the badge locks, and when the USB configuration
  changes or the module stops. A request with an ended token gets
  `CTAP2_ERR_PIN_AUTH_INVALID`; the platform asks for the PIN again. `getPinUvAuthTokenUsingPinWithPermissions` ignores
  undefined `permissions` bits and rejects a value without a defined bit.
- When `alwaysUv` is enabled, an assertion with user presence and without a
  verified pinUvAuth token is rejected with `CTAP2_ERR_PUAT_REQUIRED` (CTAP 2.1
  6.2.2 step 5); a silent assertion (`up=false`) is not.
- ECDSA assertions are DER-encoded; EdDSA assertions are raw 64-byte
  signatures, both produced by the secure element.

### Signature counter

Each credential has its **own** monotonic signature counter in its TROPIC01
R-Memory record. An assertion with user presence (getAssertion, its
`getNextAssertion` continuations, U2F AUTHENTICATE) increments and persists it
before signing; when the record cannot be written the assertion fails
(`CTAP2_ERR_OTHER`, U2F `6F00`) and the counter stays. A silent assertion
(`up=false`) reports the stored counter and writes nothing.

Records are written with `rmemWriteWithHeader`: a replaced record goes through
the R-Memory journal slot, so a reset or power loss leaves the old or the new
record, and nothing is written while the battery cannot carry a write
(`IPowerManager::isWriteSafe`). A record with a foreign header, a wrong size or
out-of-range fields is reported as corrupt and not loaded; its slot is blocked
and never reused until the credential store is reset. Only a slot the chip
reports empty counts as free: when a record slot cannot be read at start the
module does not start (module error), and before a new credential takes a slot
the chip is asked again that its record slot is empty. The slot is picked at
random, since the first byte of the credential ID carries it. A key found there
without a record (left by an interrupted creation, unusable without the
credential ID nonce of the record) is deleted first. A record is 323 bytes:
metadata with a user name of up to 31 bytes, the credential ID nonce, the sign counter, the `largeBlobKey` and the
two hmac-secret `CredRandom` values. A credential with a display name or a longer
user name has a record of 417 bytes, the same layout with the rest of both names
at its end; a record changes its form only when its names are changed. Firmware
up to 0.9.4 knows only the 323-byte form: it reports the longer one as corrupt
and leaves it in its slot.

## Credential management

- Every subcommand except the two `getNext` continuations needs a
  `pinUvAuthParam` with the `cm` permission. A token with a permissions RP ID
  may only run `enumerateCredentialsBegin` for that RP and `deleteCredential`
  for a credential of that RP (CTAP 2.1 section 6.8).
- Implemented subcommands: `getCredsMetadata`, `enumerateRPsBegin/GetNext`,
  `enumerateCredentialsBegin/GetNext`, `deleteCredential`,
  `updateUserInformation`. A token with a permissions RP ID may also run
  `updateUserInformation` for a credential of that RP.
- The enumerations list the discoverable credentials whose key the secure
  element holds. `getCredsMetadata` reports that count and, as
  `maxPossibleRemainingResidentCredentialsCount`, the free slots of the FIDO2
  range (a non-discoverable credential takes a slot as well; a blocked slot
  does not count as free).
- Responses include the user name and display name, `credProtect` and `largeBlobKey` for each credential.
- `updateUserInformation` (CTAP 2.1 6.8.6) needs `credentialId` and `user`;
  an unknown credential yields `CTAP2_ERR_NO_CREDENTIALS`, a `user.id` other
  than the stored one `CTAP1_ERR_INVALID_PARAMETER`. `name` and `displayName`
  are replaced, an absent or empty one is removed. A value longer than 64 bytes
  yields `CTAP2_ERR_KEY_STORE_FULL` and changes nothing. A request with both parameters shows its
  result on the badge (**FIDO2 example.com: updated** or **update failed**,
  `feedback_report.h`).
- `deleteCredential` reports a key or record that could not be deleted as
  `CTAP2_ERR_OTHER`. The badge shows the result of every deletion of a
  stored credential.

## Large blobs (0x0C)

The badge implements `authenticatorLargeBlobs` as a single serialized large-blob
array.

- The array is stored in NVS, capped at **1024 bytes**
  (`maxSerializedLargeBlobArray`). An unset store reads back as the canonical
  empty array (`0x80` followed by the left 16 bytes of `SHA-256(0x80)`).
- Requests follow CTAP 2.1 section 6.10.2. `maxFragmentLength` is
  `maxMsgSize - 64` = 1984 bytes.
- `get` returns a fragment from `offset` (no PIN required). `get` with `length`,
  `pinUvAuthParam` or `pinUvAuthProtocol`, or an `offset` past the stored array,
  yields `CTAP1_ERR_INVALID_PARAMETER`; a `get` above `maxFragmentLength`
  `CTAP1_ERR_INVALID_LENGTH`. Reads use their own buffer and never touch a
  pending write.
- `set` writes fragments in order: the first fragment (offset 0) carries the
  total `length` (17 to 1024 bytes; above the cap
  `CTAP2_ERR_LARGE_BLOB_STORAGE_FULL`), later fragments must not
  (`CTAP1_ERR_INVALID_PARAMETER`). A fragment above `maxFragmentLength` yields
  `CTAP1_ERR_INVALID_LENGTH`, an offset other than the next expected one
  `CTAP1_ERR_INVALID_SEQ`, a fragment past the declared length
  `CTAP1_ERR_INVALID_PARAMETER`. When a PIN is set or `alwaysUv` is on, each
  write must carry a `pinUvAuthParam` with the `lbw` permission over
  `0xff x 32 || 0x0c || 0x00 || offset (LE32) || SHA-256(fragment)`.
- A request that fails any of these checks leaves the pending write as it
  was; an offset-0 fragment starts a new write only after its
  `pinUvAuthParam` is verified.
- On the final fragment the trailing 16-byte truncated SHA-256 checksum is
  verified; a mismatch yields `CTAP2_ERR_INTEGRITY_FAILURE` and the write is
  discarded.

### hmac-secret and hmac-secret-mc extensions

`hmac-secret` (CTAP 2.1 section 12.5) gives every credential two fixed secrets
from which the platform derives symmetric keys; WebAuthn `prf` is built on it,
and password managers use it to unlock a vault with the badge.

- Every credential, discoverable or not, gets two random 32-byte values,
  `CredRandomWithUV` and `CredRandomWithoutUV`, when it is created, also
  without the extension. They are stored in the credential's R-Memory record
  and never leave the badge; the credential ID does not carry them.
- makeCredential with `hmac-secret: true` answers `hmac-secret: true` in the
  authenticator-data extensions; `false` gives no output.
- makeCredential with `hmac-secret-mc` (CTAP 2.2 section 12.8) evaluates the
  salts at creation and returns the encrypted outputs as `hmac-secret-mc` in
  the authenticator-data extensions. It needs `hmac-secret: true` next to it
  (`CTAP2_ERR_MISSING_PARAMETER` otherwise).
- getAssertion with `hmac-secret` takes `keyAgreement` (0x01), `saltEnc`
  (0x02), `saltAuth` (0x03) and optionally `pinUvAuthProtocol` (0x04, default 1).
  The shared secret comes from the ClientPIN key agreement key that
  `getKeyAgreement` hands out (pinUvAuthProtocol 1 or 2). The badge returns
  `encrypt(shared secret, output1 [|| output2])` as `hmac-secret` in the
  authenticator-data extensions, where `outputN = HMAC-SHA-256(CredRandom, saltN)`.
  `getNextAssertion` answers carry the outputs of their own credential.
- The `UV` flag of the response selects the secret: `CredRandomWithUV` after a
  verified pinUvAuthToken, `CredRandomWithoutUV` otherwise. The same credential
  and salt therefore give one output with and another without the PIN.
- Order and errors (12.5): `up=false` yields `CTAP2_ERR_UNSUPPORTED_OPTION`, a
  missing `keyAgreement`, `saltEnc` or `saltAuth` `CTAP2_ERR_MISSING_PARAMETER`,
  a `pinUvAuthProtocol` other than 1 or 2 `CTAP1_ERR_INVALID_PARAMETER`. After
  the touch the badge derives the shared secret (a malformed key or no key
  agreement key since power-up: `CTAP1_ERR_INVALID_PARAMETER`), verifies
  `saltAuth` over `saltEnc` (`CTAP2_ERR_PIN_AUTH_INVALID`) and decrypts the
  salts; anything other than one or two 32-byte salts yields
  `CTAP1_ERR_INVALID_PARAMETER`.
- The decrypted salts and the shared secret stay in RAM only while
  `getNextAssertion` may follow and are zeroized when the request ends. The
  `CredRandom` values are read from the record for each response and zeroized
  after use.

### largeBlobKey extension

Every credential gets a random 32-byte `largeBlobKey` when it is created
(CTAP 2.1 section 12.3). makeCredential with `largeBlobKey: true` and `rk: true`
returns it as response member `0x05`; the extension with `rk` false or with a
value other than true yields `CTAP2_ERR_INVALID_OPTION`. getAssertion and
`getNextAssertion` with `largeBlobKey: true` return the key of the asserted
credential as member `0x07` when the assertion carries user presence or user
verification; a silent assertion (`up=false` without a pinUvAuth token) returns
no key. Credential management enumerations return it as `0x0B`. Without the
extension no key is returned. A platform uses the key to
encrypt the entries it keeps in the large-blob array (WebAuthn `largeBlob`
extension).

## authenticatorConfig (0x0D)

Supported subcommands:

| Subcommand | Code | Status |
| --- | --- | --- |
| toggleAlwaysUv | 0x02 | Implemented |
| setMinPINLength | 0x03 | Implemented |
| enableEnterpriseAttestation | 0x01 | Implemented; `CTAP2_ERR_UNSUPPORTED_OPTION` without an enterprise RP ID list |
| vendorPrototype | 0xFF | **`CTAP2_ERR_UNSUPPORTED_OPTION`** |

When a PIN is set, or while `alwaysUv` is on, the command requires a
`pinUvAuthParam` with the `acfg` permission over
`0xff x 32 || 0x0d || subCommand || subCommandParams` (CTAP 2.1 6.11 steps 3
and 4); without one it yields `CTAP2_ERR_PUAT_REQUIRED`. The one exception is
toggleAlwaysUv on a badge without a PIN: it switches `alwaysUv` off without a
`pinUvAuthParam`.

- **toggleAlwaysUv** flips a persistent flag. While set, every makeCredential and
  every getAssertion with user presence without a verified pinUvAuth token is
  rejected with `CTAP2_ERR_PUAT_REQUIRED`, and U2F is disabled (see Transport).
  The current value is reported as the `alwaysUv` getInfo option.
- **setMinPINLength** (CTAP 2.1 6.11.4) raises the minimum badge-PIN length
  floor (reported as the `minPINLength` getInfo value); without
  `newMinPINLength` the floor stays. A lower value yields
  `CTAP2_ERR_PIN_POLICY_VIOLATION`, a value above 8 (the badge PIN maximum)
  `CTAP1_ERR_INVALID_PARAMETER`. The floor is stored in the PIN record and
  applies to every new badge PIN (setPIN, changePIN, the on-device change, the
  serial console, PIV), also while the FIDO2 module is disabled. On a badge
  without a PIN the floor is held until the first PIN is set, which must meet it
  and stores it; a restart before that drops it. `forceChangePin: true`, or a
  badge PIN shorter than the new floor, sets `forcePINChange` in the same record
  write: no pinUvAuthToken is issued until the badge PIN is changed over
  ClientPIN changePIN or on the badge (the keypad change counts as well); the
  state survives reboots.
  `forceChangePin` without a badge PIN yields `CTAP2_ERR_PIN_NOT_SET`.
  `minPinLengthRPIDs` with at least one RP ID replaces the list of the
  `minPinLength` extension, an empty one leaves it as it is; more than 8 RP IDs
  yield `CTAP2_ERR_KEY_STORE_FULL` and change nothing. The badge keeps the
  SHA-256 of each RP ID. authenticatorReset reverts the floor, clears
  `forcePINChange` and drops the list.
- **enableEnterpriseAttestation** switches enterprise attestation on; when it is
  on already nothing changes. Only authenticatorReset and a new RP ID list
  switch it off.

The `minPinLength` extension (CTAP 2.1 section 12.4) returns the current floor in
the authenticator data of makeCredential, only to an RP on that list; for any
other RP it is ignored.

Once a supported subcommand passed the `pinUvAuthParam` check, the
badge shows the result once (**FIDO2: policy changed** or **policy change
failed**, `feedback_report.h`).

## Attestation format

makeCredential returns `packed` attestation with an `x5c` certificate array, a
single self-signed per-device certificate, and an ES256 (P-256) signature over
`authData || clientDataHash`. The attestation private key is a chip-bound key in
TROPIC01 ECC slot 0. An imported CA-signed certificate replaces the self-signed
one. Every site receives the same certificate, so it is no privacy-preserving
attestation in the sense of CTAP 2.1 section 7.1. See
[FIDO2 attestation key & AAGUID](/security/attestation/) for the
certificate fields and key lifecycle.

### Enterprise attestation

The badge supports vendor-facilitated enterprise attestation (CTAP 2.1 section
7.1). The owner takes the part of the vendor: `ATTEST RPID` on the serial console
stores the RP IDs that may get it. Without that list the badge is not enterprise
attestation capable: getInfo has no `ep`, the parameter `enterpriseAttestation`
yields `CTAP1_ERR_INVALID_PARAMETER`.

- With a list, `ep` is false until enableEnterpriseAttestation; the parameter
  still yields `CTAP1_ERR_INVALID_PARAMETER`.
- With `ep` true, the values 1 and 2 mean the same, any other yields
  `CTAP2_ERR_INVALID_OPTION`. Platform-managed enterprise attestation is not
  supported: a request with 2 for an RP ID that is not on the list gets the
  ordinary attestation.
- For an RP ID that equals an entry of the list, the response carries `epAtt`
  true, and the prompt says that the site can identify the badge. The attestation
  statement itself is the ordinary one, with the same certificate and key.

## Capacity

| Limit | Value | Source |
| --- | --- | --- |
| FIDO2 ECC key slots | 22 (slots 9-30) | `main/tropic_slot_map.h` |
| FIDO2 R-Memory slots | 22 (slots 9-30) | `main/tropic_slot_map.h` |
| Max credentials | 22 (one ECC slot and one record each) | bounded by the slot count |
| Credential ID length | 64 bytes | `FIDO2_CRED_ID_LEN` |

Every credential, resident or not, consumes one ECC slot because its private key
is generated and held in the secure element; there is no key-wrapping scheme for
unlimited server-side credentials.
