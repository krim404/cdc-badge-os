---
title: PIV smart card
description: The PIV applet on the CCID interface, its Yubico extensions and how ykman, yubico-piv-tool and age-plugin-yubikey use it.
sidebar:
  order: 13
---

The `mod_piv` module serves a PIV card application (NIST SP 800-73-4) with the
Yubico extensions that `ykman`, `yubico-piv-tool` and `age-plugin-yubikey` use.
It shares the CCID interface with OpenPGP and OATH; the applet code lives in
`components/mod_piv/src/`.

The badge does not pretend to be a YubiKey: the reader name stays the badge's
own. Name the reader explicitly:

```sh
ykman list --readers
ykman --reader "CDC BadgeV1" piv info
yubico-piv-tool -r "<reader name>" -a status
```

`age-plugin-yubikey` finds the badge without a reader name: it accepts every
card that answers `SELECT`, `GET VERSION` and `GET SERIAL`. The user guide
[Encrypt files with age and SOPS](/guide/age-sops/) walks through the setup.

PIV works while the badge is locked: the PIV PIN and the management key guard
it, with their usual retry rules, and touch prompts appear on the lock screen.
The locked badge answers `6985` to `RESET`, to authentication with the factory
management key and to `GENERAL AUTHENTICATE` with a key whose PIN policy and
touch policy are both "never" (the default of slot `9E`)
(see [Lock and PIN](/guide/lock-and-pin/#smartcard-fido2-and-challenge-response-while-locked)).

## Identity

| Command | Answer |
| --- | --- |
| `SELECT` | the AID `A0 00 00 03 08 00 00 10 00 01 00` or any leading part from the 5-byte RID on |
| `GET VERSION` (`FD`) | `05 04 03`: version 5.4.3, so hosts expect a 3DES management key |
| `GET SERIAL` (`F8`) | 4 random bytes drawn when PIV is set up; a full wipe draws new ones |

## Key slots

| Slot | Key | Default PIN policy |
| --- | --- | --- |
| `9A` PIV authentication | P-256 in the secure element | once per session |
| `9C` digital signature | P-256 in the secure element | before every signature |
| `9D` key management | software P-256 (ECDH) | once per session |
| `9E` card authentication | P-256 in the secure element | never |
| `82`, `83`, ... retired | software P-256 (ECDH) | once per session |

The number of retired slots is `PIV_RETIRED_KEY_COUNT` in
`main/tropic_slot_map.h` (2 by default). Slots the build does not have answer
`6B00` to key commands and `6A88` to `GET METADATA`. Only P-256 keys exist
(algorithm `11`). ECDH works on the software keys only, because the secure
element has no ECDH. The software keys sit unencrypted in R-Memory; see
[secure element keys](/security/secure-element-keys/).

Keys are generated on the badge (`GENERATE`, `47`) or imported (`IMPORT KEY`,
`FE`, a 32-byte P-256 scalar in tag `06`). Both need the management key. Both
take a PIN policy (tag `AA`: 1 never, 2 once, 3 always) and a touch policy (tag
`AB`: 1 never, 2 always, 3 cached); `GET METADATA` reports the stored policies,
the origin (1 generated, 2 imported) and the public key.

## PIN

The PIV PIN is the badge PIN. `VERIFY` takes 4 to 8 digits padded with `FF`
and counts on the remote attempt counter of the badge PIN (see
[PIN lockout](/security/pin-lockout/#keypad-and-remote-attempts)).
`CHANGE REFERENCE DATA` on the PIN (`ykman --reader "CDC BadgeV1" piv access change-pin`) changes the
badge PIN. A new PIN the badge does not accept by its format (length, minimum
length) answers `6985` without using an attempt. The duress PIN is compared only
after the current PIN is verified; as new PIN it then answers `6982`. A wrong
badge PIN or a badge PIN change on any input path ends the verified PIN of the
PIV session.

`ykman` and `age-plugin-yubikey` only accept PINs of 6 to 8 characters on the
host side. Use a badge PIN of 6 to 8 digits for PIV.

There is no PUK. The card reports it as blocked: `GET METADATA` on `81` gives
0 remaining attempts, `CHANGE REFERENCE DATA` on the PUK and `RESET RETRY
COUNTER` (`2C`) answer `6983`. `SET PIN RETRIES` (`FA`) answers `6985`: the
badge PIN keeps its own attempt counters. There is no attestation key:
`ATTEST` (`F9`) answers `6A88`.

## Management key

The factory management key is the Yubico default for 5.4.3: 3DES
`010203040506070801020304050607080102030405060708`. `SET MANAGEMENT KEY`
accepts 3DES, AES-128 and AES-256 (no AES-192), with or without touch
(`P2 FE`). Change it, or let `age-plugin-yubikey` or
`ykman --reader "CDC BadgeV1" piv access change-management-key --protect` replace it with a random key
stored behind the PIN. `GET METADATA` on `9B` reports the key as default
while it equals the factory key, also after it was set to that value again.

## Touch

A touch is a confirmation on the badge: the badge shows the request and
<kbd>Y</kbd> confirms, <kbd>N</kbd> refuses. The prompt does not open over a PIN
entry and takes <kbd>Y</kbd> only after one second on the display. Without an answer within 15
seconds the command fails with `6982`. While the badge waits, the CCID layer
sends time extension requests, so the host keeps waiting. Policy "cached"
skips the prompt for 15 seconds after the last confirmed touch of the same
key, but not across a badge lock. A key operation asks only after its PIN check passed. The OpenPGP applet
uses the same prompt for its user interaction flag.

The touch policy is bound to the key when it is generated or imported (tag
`AB`), as on a YubiKey. **Settings ▸ PIV touch** on the unlocked badge lists
the keys with their policy and can only make it stricter (never, cached,
always); there is no way back short of a new key or RESET. Every change shows
a "policy changed" message on the badge, and GET METADATA reports the new
policy.

## Data objects

Stored: the certificates of every key slot (`5FC105`, `5FC10A`, `5FC10B`,
`5FC101`, `5FC10D` onward), the Yubico admin data `5FFF00`, the printed
information `5FC109` (readable after `VERIFY` only), CHUID `5FC102` and CCC
`5FC107`. Up to 3049 bytes each; certificates are stored as written, also
compressed ones (`ykman --reader "CDC BadgeV1" piv certificates import --compress`). Until a host
writes CHUID or CCC, the card builds them from random identifiers. The
Discovery object `7E` is built by the card and read-only.

## Reset

`RESET` (`FB`) erases every PIV key, certificate and data object, restores the
default management key and draws a new CHUID and CCC identifier; the serial
stays. The badge asks for a confirmation first (as for a touch); refused or
unanswered, and on the locked badge without a prompt, `RESET` answers `6985`.
Unlock the badge first. `ykman --reader "CDC BadgeV1" piv reset` first uses up the PIN
attempts with empty PINs, as on a YubiKey: afterwards the badge refuses PINs
from the computer until you enter the badge PIN on the keypad (lock and unlock
the badge). The badge PIN itself does not change.

The card state (management key, identifiers, key policies) is one record in the
secure element. If it is missing while a PIV key exists, the card refuses every
key operation, management authentication and the state objects until `RESET`.
`RESET` keeps the state while a key could not be erased.
