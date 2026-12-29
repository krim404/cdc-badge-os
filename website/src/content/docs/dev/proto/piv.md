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

`ykman` 6 has no `--reader` and finds the badge on its own, see
[Using ykman](/guide/ykman/). `age-plugin-yubikey` finds the badge without a reader name: it accepts every
card that answers `SELECT`, `GET VERSION` and `GET SERIAL`. The user guide
[Encrypt files with age and SOPS](/guide/age-sops/) walks through the setup.

PIV works while the badge is locked: the PIV PIN and the management key guard
it, with their usual retry rules, and touch prompts appear on the lock screen.
The locked badge answers `6985` to

- `RESET`, `MOVE KEY` (also as delete), `SET PIN RETRIES` and `ATTEST`;
- authentication with the factory management key, and every use of the factory
  value of an [own PIN or PUK](#own-pin-and-puk);
- `GENERAL AUTHENTICATE` with a key whose PIN policy and touch policy are both
  "never" (the default of slot `9E`)

(see [Lock and PIN](/guide/lock-and-pin/#smartcard-fido2-and-challenge-response-while-locked)).

## Identity

| Command | Answer |
| --- | --- |
| `SELECT` | the AID `A0 00 00 03 08 00 00 10 00 01 00` or any leading part from the 5-byte RID on |
| `GET VERSION` (`FD`) | `05 07 04`: version 5.7.4, so hosts expect an AES-192 factory management key |
| `GET SERIAL` (`F8`) | 4 random bytes drawn when PIV is set up; a full wipe draws new ones |

## Key slots

| Slot | Use | Default PIN policy |
| --- | --- | --- |
| `9A` | PIV authentication | once per session |
| `9C` | digital signature | before every signature |
| `9D` | key management | once per session |
| `9E` | card authentication | never |
| `82` to `95` | 20 retired key management slots | once per session |
| `F9` | attestation, signs only the certificates of `ATTEST` | never |

Every slot takes every algorithm (F9 all but X25519):

| Algorithm | Id | `GENERAL AUTHENTICATE` |
| --- | --- | --- |
| RSA-1024, 2048, 3072, 4096 | `06`, `07`, `05`, `16` | raw private operation on a block of the modulus length (tag `81`); the host pads and unpads |
| P-256, P-384 | `11`, `14` | DER signature over a digest (tag `81`; a longer one is cut, a shorter one padded with zeros on the left), or ECDH (tag `85`) |
| Ed25519 | `E0` | signature over the whole message (tag `81`) |
| X25519 | `E1` | key agreement (tag `85`); a peer that yields an all-zero secret answers `6A80` |

`ykman` offers RSA-3072, RSA-4096, Ed25519, X25519 and the move and delete
commands only to cards that report version 5.7 or later. The card itself takes
them at any reported version.

### Where a key lies

- **P-256 and Ed25519 in `9A`, `9C` and `9E`** lie in ECC slots of the secure
  element and never leave it. They cannot do key agreement: the chip has no ECDH.
- **Every other key** is a software key in the flash partition `keystore`,
  encrypted with AES-256-GCM under a key from the device secret in the secure
  element. Its algorithm, policies, origin and public key are part of the
  authenticated record. It is in RAM only during an operation. When a software
  key is generated or imported, the badge shows **Key stored in software on the
  ESP32, not in the secure element**.
- **P-256 keys in `9D`, `82` and `83` from firmware 0.9.4** stay in R-Memory as
  they are and work there until they are replaced, moved or deleted.

A new key is complete before the old one in another place is erased, and a slot
answers with one key at any time, also after a power cut. The one exception is a
key in the secure element that replaces another one there: a cut in between can
leave the slot empty.

Without the partition `keystore` (only the firmware file was flashed, see
[The partition table belongs to the update](/start/first-flash/#the-partition-table-belongs-to-the-update))
and before the first badge PIN is set, the card takes P-256 keys in `9A`, `9C`, `9D`, `9E`, `82`
and `83` and Ed25519 keys in `9A`, `9C` and `9E`, and keeps its objects in the main NVS. Every
other key and `ATTEST` answer `6985`. Without room in the partition: `6A84`; the old key stays.

RSA keys take time: generating RSA-4096 takes minutes, and an import tests both
primes. The host waits meanwhile.

### Generate and import

Keys are generated on the badge (`GENERATE`, `47`) or imported (`IMPORT KEY`,
`FE`: tags `01` to `05` with p, q, dp, dq and qinv for RSA with the exponent
65537, `06` EC scalar, `07` Ed25519 seed, `08` X25519 key). The card recomputes
the public key and the CRT values and refuses an import that does not fit with
`6A80`. Both commands need the management key. Both take a PIN policy (tag `AA`:
1 never, 2 once, 3 always) and a touch policy (tag `AB`: 1 never, 2 always,
3 cached); `GET METADATA` reports algorithm, policies, origin (1 generated,
2 imported) and public key.

A key with the PIN policy "always" needs one `VERIFY` per operation. Reads and
the management key authentication may lie in between; the next operation with any
key uses the verification up.

### Move and delete

`MOVE KEY` (`F6`, P1 destination, P2 source) and delete (P1 `FF`) need the
management key. Policies and origin move with the key; the certificate object of
the slot stays.

| Case | Answer |
| --- | --- |
| source empty | `6A88` |
| destination occupied | `6A80` |
| source is a key in the secure element | `6985`: the chip gives no key back. Such a key can be deleted |
| destination would put the key into the secure element (P-256 or Ed25519 to `9A`, `9C`, `9E`) | `6985`: it could not leave again and would lose key agreement |
| to or from `F9` | `6B00`; `F9` can be deleted |

A power cut during a move can leave the key in both slots, never in none.

## Attestation

`ATTEST` (`F9`, P1 slot) answers a DER certificate that says the key was
generated on this badge, signed with key `F9`:

```sh
ykman --reader "CDC BadgeV1" piv keys attest 9a attestation.pem
ykman --reader "CDC BadgeV1" piv certificates export f9 ca.pem
```

The badge makes `F9` (P-256, software) and its self-signed CA certificate
(object `5FFF01`) when they are needed for the first time, by `ATTEST` or by
reading the object. Issuer is **CDC Badge PIV Attestation**, subject the same
with the slot. **There is no chain to Yubico and none to a CDC Badge root**: the
certificate proves something only to someone who got the CA certificate of this
badge in a trusted way.

The extensions use the layout of Yubico, so existing verifiers can read them:

| OID | Content |
| --- | --- |
| `1.3.6.1.4.1.41482.3.3` | version, 3 bytes, as `GET VERSION` |
| `1.3.6.1.4.1.41482.3.7` | serial number, INTEGER, as `GET SERIAL` |
| `1.3.6.1.4.1.41482.3.8` | PIN policy and touch policy, 2 bytes |
| `1.3.6.1.4.1.41482.3.9` | form factor, 1 byte, `00` unknown |

To use an own CA, import key and certificate into slot `f9`. Until the object
`5FFF01` holds an uncompressed certificate of the key in `F9`, `ATTEST` answers
`6985`. For a key that was generated on the badge, the badge replaces a
certificate that does not fit. Deleting `F9` makes the badge create a new one at
the next need. An imported key answers `6A80`, an empty slot `6A88`. `RESET`
keeps `F9` and its certificate, as a YubiKey does; a full wipe erases them.

## PIN

**Settings ▸ PIV PIN** on the unlocked badge chooses between two modes. A host
cannot change the mode, and neither does `RESET`.

### Badge PIN (default)

The PIV PIN is the badge PIN. `VERIFY` takes 4 to 8 digits padded with `FF`
and counts on the remote attempt counter of the badge PIN (see
[PIN lockout](/security/pin-lockout/#keypad-and-remote-attempts)).
`CHANGE REFERENCE DATA` on the PIN (`ykman --reader "CDC BadgeV1" piv access change-pin`) changes the
badge PIN. A new PIN the badge does not accept by its format (length, minimum
length) answers `6985` without using an attempt. The duress PIN is compared only
after the current PIN is verified; as new PIN it then answers `6982`. A wrong
badge PIN or a badge PIN change on any input path ends the verified PIN of the
PIV session.

`ykman` changes only PINs of 6 to 8 characters, and `age-plugin-yubikey` refuses shorter ones. Use a badge PIN of 6 to 8 digits for PIV.

There is no PUK. The card reports it as blocked: `GET METADATA` on `81` gives
0 remaining attempts, `CHANGE REFERENCE DATA` on the PUK and `RESET RETRY
COUNTER` (`2C`) answer `6983`. `SET PIN RETRIES` (`FA`) answers `6985`: the
badge PIN keeps its own attempt counters. The empty PIN (only padding) answers
`6983` and uses no attempt.

### Own PIN and PUK

PIV has a PIN and a PUK of its own, with the rules of a YubiKey:

- The mode starts with the factory values: PIN `123456`, PUK `12345678`, three
  attempts each. Change both. The locked badge refuses the factory values.
- PIN and PUK have 6 to 8 bytes, not only digits. Any other new value answers
  `6985`.
- Every wrong value uses an attempt, whatever its form. A blocked PIN gets a new
  value with the PUK (`ykman piv access unblock-pin`). When both are blocked, only
  `RESET` helps. No timer gives attempts back.
- `SET PIN RETRIES` (`ykman piv access set-retries`) needs management key and
  PIN, takes 1 to 255 attempts for the PIN and 0 to 255 for the PUK, and sets
  both to their factory values. `63Cx` counts to 15 at most; `GET METADATA`
  tells the real number and whether a factory value is in use.
- Nothing here uses attempts of the badge PIN or changes it, and the badge PIN
  opens nothing in PIV.

PIN and PUK are stored like the other PINs, as verifiers bound to the device
secret, and every attempt is stored before the comparison. A record that cannot
be read blocks both; it never brings the badge PIN back in.

Going back to the badge PIN erases the own PIN and PUK. Keys, certificates and
the management key stay in both directions.

## Management key

The factory management key is the Yubico default for version 5.7.4: AES-192
`010203040506070801020304050607080102030405060708`. A card that still holds the
same bytes as a 3DES factory key answers with AES-192 too. `SET MANAGEMENT KEY` accepts 3DES, AES-128, AES-192 and
AES-256, with or without touch (`P2 FE`). Change it, or let `age-plugin-yubikey` or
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

Every tag from `5F0000` to `5FFFFF` is an object of up to 3049 bytes: the
certificates of the key slots (`5FC105`, `5FC10A`, `5FC10B`, `5FC101`, `5FC10D`
to `5FC120`), CHUID `5FC102`, CCC `5FC107`, the Yubico admin data `5FFF00` and
whatever a host stores. Printed information `5FC109`, fingerprints `5FC103`,
facial image `5FC108` and iris images `5FC121` are readable after `VERIFY` only
and stored encrypted; Yubico tools keep a PIN-protected management key in the
first one. Certificates are stored as written, also compressed ones
(`ykman --reader "CDC BadgeV1" piv certificates import --compress`). Objects lie in the partition
`keystore`; objects of firmware 0.9.4 stay in the NVS until they are written
again. Until a host
writes CHUID or CCC, the card builds them from random identifiers. The
Discovery object `7E` is built by the card and read-only.

## Reset

`RESET` (`FB`) erases every PIV key, certificate and data object except the
attestation key and its certificate, restores the default management key and
draws a new CHUID and CCC identifier; the serial stays. The badge asks for a
confirmation first (as for a touch); refused or unanswered, and on the locked
badge without a prompt, `RESET` answers `6985`. Unlock the badge first.

The PIN mode stays:

| Mode | After `RESET` | `ykman piv reset` |
| --- | --- | --- |
| Badge PIN | the badge PIN does not change; `ykman` prints a default PIN all the same | uses no attempt of the badge PIN |
| Own PIN | PIN `123456`, PUK `12345678`, three attempts each | blocks the own PIN and PUK first, then resets them |

`ykman` 6 additionally sends the PIN `00000000` up to 15 times before a reset.
With the badge PIN these are wrong attempts: afterwards the badge refuses PINs
from the computer until you enter the badge PIN on the keypad.

The card state (management key, identifiers, policies of the keys in the secure
element) is one record in the secure element. If it is damaged, or missing while
a PIV key exists, the card refuses every key operation, management
authentication and the state objects until `RESET`, which writes a new one with a
new serial. `RESET` keeps the state while a key could not be erased or the
partition `keystore` cannot be read.
