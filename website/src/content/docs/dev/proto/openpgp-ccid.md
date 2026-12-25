---
title: OpenPGP smartcard (CCID)
description: The verifiable OpenPGP card surface of the badge - the USB CCID interface, supported APDU operations, PW1/PW3 semantics, data objects, fingerprints, key storage in the secure element, and what is not implemented.
sidebar:
  order: 13
---

This page documents the OpenPGP smart-card application the badge implements, as
found in `components/mod_gpg/`. It is descriptive of the firmware, not of the
OpenPGP specification: where a data object or command is absent or stubbed, it is
called out as a **GAP**.

The implementation targets the OpenPGP Smart Card Application **3.4.1** and is
adapted from pico-openpgp for the ESP32-S3 and the TROPIC01 secure element.

For the generated code reference, see the [Code reference](/api/).

## USB / CCID transport

The card is exposed as a USB CCID (Chip Card Interface Device) interface,
registered by the GPG module under the name `OpenPGP SmartCard`.

| Property | Value |
| --- | --- |
| USB class | CCID, `0x0B` |
| VID / PID | `0x08E6` / `0x4433` (Gemalto GemPC433), see below |
| Endpoint size | 64 bytes (in and out) |
| CCID version (bcdCCID) | 1.10 |
| Protocol | T=1 only |
| dwMaxCCIDMessageLength | 2058 (10-byte header plus an APDU of up to 2048 bytes) |
| Slots | 1 (index 0) |

While the CCID interface is active, the badge presents the Gemalto GemPC433
VID/PID instead of its own ID `0x303A` / `0xBADE`. libccid, the CCID driver of
pcscd on Linux, binds readers by the VID/PID in its supported-reader list, and
this ID is on that list, so GPG, PIV and OATH tools find the card without a
local driver entry. The build option `CONFIG_USB_CCID_GEMALTO_ID` (menu "CDC
Badge USB", default on) controls this; with it off, the badge keeps its own ID
and pcscd on Linux needs that VID/PID added to the libccid `Info.plist`. The
OTP HID module's OnlyKey ID takes precedence over both while it runs.

The CCID layer handles `ICC_POWER_ON` (returns the ATR), `ICC_POWER_OFF`,
`GET_SLOT_STATUS`, `XFR_BLOCK` (carries an APDU to the OpenPGP applet),
`GET_PARAMETERS`, `RESET_PARAMETERS` and `ABORT`. Every other message is answered
with "command not supported" in the response type CCID 1.1 section 6.2 assigns to it.
The card is inactive after enumeration and after a USB bus reset; `XFR_BLOCK`
needs a preceding `ICC_POWER_ON`. Each `XFR_BLOCK` carries one whole APDU
(`wLevelParameter` 0); CCID-level APDU chaining is rejected, ISO 7816-4 command
chaining (CLA bit `0x10`) is the way to send longer data. A message to a slot
other than 0 is rejected with `bError` 5. The answers to `GET_CLOCK_FREQUENCIES`
(4000 kHz), `GET_DATA_RATES` (10752 bps) and `GET_PARAMETERS` match the
functional descriptor and the ATR.

The CCID messages are processed one at a time on a dedicated task (`ccid`, idle
priority, 8 KB stack in internal RAM), not on the TinyUSB device task, so FIDO2,
the serial console and mass storage keep working while an APDU runs. The OUT
endpoint stays unarmed (NAK) until the running message is answered. While it
runs, the device task sends a time extension request every second
(`RDR_to_PC_DataBlock` with `bStatus` `0x80` and `bError` 1, the BWT multiplier,
CCID 1.1 section 6.2.1) carrying the `bSeq` of the running command. A response
whose length is a multiple of the 64-byte packet size ends with a zero-length
packet. After each message the APDU bytes of the command and, once sent, of the
response are cleared from the transfer buffers.

Abort (CCID 1.1 sections 5.3.1 and 6.1.13) takes the class request `ABORT` and
`PC_to_RDR_Abort` with the same `bSeq`, in either order. After the request and
before its `PC_to_RDR_Abort`, every other message fails with `bError` `0xFF`
(CMD_ABORTED). `PC_to_RDR_Abort` is
answered with `RDR_to_PC_SlotStatus`. An APDU that is running when the request
arrives runs to completion inside the applet, since the applets cannot be
interrupted; its response is replaced by "command failed", CMD_ABORTED. A USB
bus reset during a running APDU drops its response and resets the card once the
APDU returns.

The ATR is a T=1 layout (`3B DA 18 FF 81 B1 FE 75 1F 03`, historical bytes,
TCK `C9`). Its 10 historical bytes `00 31 C5 73 C0 01 80 05 90 00` are the
same bytes DO `5F52` returns: selection by full and partial DF name, command
chaining, no extended Lc/Le, life cycle "operational".

## APDU dispatch

Each `XFR_BLOCK` payload is parsed as an ISO 7816 APDU and dispatched by INS. The
class byte allows only the base class and the chaining bit; secure messaging and
logical channels > 0 are rejected with `0x6E00`.

| INS | Command | Notes |
| --- | --- | --- |
| `0xA4` | SELECT | `P1=04`, `P2=00`/`0C`, the 6-byte RID up to the full 16-byte AID; always allowed, `0x6285` when terminated |
| `0xCA` | GET DATA | Data objects (see below) |
| `0xDA` | PUT DATA | Requires PW3 |
| `0xDB` | PUT DATA (odd) | Key import (SIG / DEC / AUT, ECC or RSA) |
| `0x20` | VERIFY | PW1 / PW3 |
| `0x24` | CHANGE REFERENCE DATA | PIN change |
| `0x2C` | RESET RETRY COUNTER | Unblock PW1 |
| `0x2A` | PSO | Sign (`9E 9A`) / Decipher (`80 86`) / Encipher (`86 80`, AES) |
| `0x88` | INTERNAL AUTHENTICATE | AUT key (SSH) |
| `0x22` | MANAGE SECURITY ENVIRONMENT | Role check, no-op |
| `0x47` | GENERATE ASYMMETRIC KEY PAIR | Generate / read public key |
| `0x84` | GET CHALLENGE | `Le` random bytes, 1 to 255 |
| `0xC0` | GET RESPONSE | Drain a chained response |
| `0xE6` | TERMINATE DF | Enter terminated state |
| `0x44` | ACTIVATE FILE | Factory reset when terminated |

The badge lock does not gate the OpenPGP applet: PW1 and PW3 guard it, with
their retry counters, also while the badge is locked. The public factory PINs
authorize nothing then: `VERIFY` and `CHANGE REFERENCE DATA` with one, or with
the initial hash of the KDF-DO, answer `6985`. The first command after
the applets lock (`usb_applets_locked()`: the badge is locked and
[Keep USB unlocked](/guide/lock-and-pin/#keep-usb-unlocked) is not active)
resets the card first, so a verified PW1 or PW3 does not carry over into the
locked state and the host verifies again (see
[Lock screen & PIN](/guide/lock-and-pin/#smartcard-fido2-and-challenge-response-while-locked)).
| `0xF1` | GET VERSION | Yubico vendor command: `05 04 03` (BCD, version 5.4.3) |

Command chaining (CLA bit `0x10`) is accumulated into a single synthetic APDU;
long responses are returned via response chaining (`61xx` + GET RESPONSE).
Chaining starts only after SELECT (`0x6985` before), a SELECT drops an open
chain, and the collected data is wiped after the command. A response remainder
that the host does not fetch is wiped by the next command.

The card state is shared with the badge (menu, `GPG` shell commands). While the
badge itself works on it, for example during on-device key generation, an APDU
is answered with `0x6F00`; the host can retry.

## Keys and the secure element

The three OpenPGP key roles map to fixed storage. GPG uses TROPIC01 ECC slots
**1-4** and R-Memory slots **1-3** (see `main/tropic_slot_map.h`), each key role
in two banks: the SIG key lives in ECC slot 1 or 2, the AUT key in ECC slot 3
or 4, the DEC record in R-Memory slot 1 or 2, and the AES key (DO `0xD5`) in
R-Memory slot 3. A new key goes into the free bank of its role, is read back,
and becomes active when the card state that switches the bank is stored; the
old key is erased after that. A failed generation or import therefore leaves
the old key in use. No replacement starts while the battery cannot carry it
(`0x6F00`). R-Memory records are written through the secure element's write
journal (a replaced record keeps its old content until the new one is
complete).

| Role | Key ref | Algorithm | Storage |
| --- | --- | --- | --- |
| Signature | `0xB6` | Ed25519 (default) / P-256 ECDSA / RSA | ECC: TROPIC01 ECC slot; RSA: encrypted R-Memory |
| Decryption | `0xB8` | P-256 ECDH (default) / RSA | Software key, encrypted in R-Memory |
| Authentication | `0xA4` | Ed25519 (default) / P-256 ECDSA / RSA | ECC: TROPIC01 ECC slot; RSA: encrypted R-Memory |

ECC is the default and preferred path. Algorithm attributes advertise EdDSA
(`0x16`, OID 1.3.6.1.4.1.11591.15.1), ECDSA (`0x13`, OID 1.2.840.10045.3.1.7) and
ECDH (`0x12`, P-256 OID). The signature and authentication curves default to
Ed25519 and can be changed to P-256 via `PUT DATA C1` / `C3`; doing so wipes the
existing key in that role.

The decryption role's ECC option is **P-256 ECDH**. The TROPIC01 has no ECDH
primitive, so the DEC private key is generated in software, stored encrypted in
R-Memory (AES-256-GCM, wrapping key derived via HKDF over the chip serial number,
which is read once and kept; AAD binds the record to its slot and to its public
point), and decrypted into RAM only for the duration of one ECDH computation,
then zeroized. The public point is stored in clear next to it, so reading the
DEC public key never decrypts the private key.

### RSA (software fallback)

Each role can be switched to RSA (2048 / 3072 / 4096) with `PUT DATA C1` / `C2` /
`C3`. RSA is a software fallback: it is slower and weaker than the secure-element
ECC path because the TROPIC01 cannot perform RSA, so the private key lives as an
AES-256-GCM-encrypted blob in the dedicated `mod_gpg_rsa` R-Memory pool (two banks
of two slots per role, since an RSA-3072 or RSA-4096 blob spans two) and is
loaded into RAM for each operation. Only the two primes and the public exponent
are stored; mbedTLS reconstructs the remaining CRT parameters on load. Switching
a role to RSA, or to another modulus size, wipes its previous key. A new RSA key
goes into the free bank like an ECC key, so an interruption while it is written
leaves the old key in use.

### Key generation

`GENERATE ASYMMETRIC KEY PAIR` (INS `0x47`):

The data is exactly one CRT, `B6 00` / `B8 00` / `A4 00` or the extended form
`B6 03 84 01 01` (and `02`, `03`); anything else is `0x6A80`. `P1` other than
`0x80` / `0x81` or `P2` other than `00` is `0x6A86`.

- `P1 = 0x80` generates a new key for the role in the CRT and requires PW3. SIG / AUT use the configured curve; DEC is generated in
  software as P-256. For an RSA role the key is generated in software via mbedTLS;
  on-card RSA generation is slow (seconds for 2048, up to minutes for 4096), so
  importing a host-generated key is the faster path. The host receives time
  extension requests while the key is generated.
- `P1 = 0x81` reads the existing public key. An empty slot returns `0x6A88`
  (referenced data not found), which `gpg --card-status` treats as "no key yet".

For ECC the public key is returned as `7F49 { 86 <pubkey> }`: P-256 as
`0x04 || X || Y` (65 bytes), Ed25519 as 32 raw bytes. For RSA it is returned as
`7F49 { 81 <modulus> 82 <exponent> }`.

A new key clears the role's fingerprint (the host writes it, OpenPGP 3.4
§7.2.14), sets its generation time to now and marks it "generated" in DO `0xDE`;
a new signature key resets the signature counter.

The on-device wizard and `GPG GENERATE` use a separate path (`gpg_generate_key`)
that creates all three keys and stores their fingerprints, generation time,
curve and user id in one card state. Until that state is stored the previous
keys stay in use; a failure leaves all three of them.

### Key import

`PUT DATA (odd, 0xDB)` accepts an OpenPGP Extended Header List (`4D` → CRT →
`7F48` template → `5F48` values) for key import into any role; the values must
end with the last template entry. ECC keys: the private scalar (template tag
`92`, leading zero bytes beyond 32 dropped, a shorter value zero-padded) goes
into the TROPIC01 ECC slot (SIG / AUT) or the sealed DEC record; a DEC scalar
outside `[1, n-1]` is `0x6A80`. RSA keys: `e` / `p` / `q` (located via the `7F48`
template) must form a key of the configured size with prime factors
(Miller-Rabin), otherwise `0x6A80`. An import replaces the role's key like a
generation (marked "imported" in DO `0xDE`).

## Cryptographic operations

### PSO: COMPUTE DIGITAL SIGNATURE (`2A 9E 9A`)

Requires PW1 in mode `0x81` and, with UIF `0xD6` set, a key press on the badge
(`0x6600` without it, see [User interaction flag](#user-interaction-flag-uif)).
For P-256 the input is a hash of 20 to 64 bytes
(SHA-1 to SHA-512); the card signs its leftmost 256 bits as ECDSA (FIPS 186-4
§6.4). For Ed25519 the data is signed as EdDSA. The output is 64 bytes
(`R || S`). For an RSA signature role the input is the host-supplied DigestInfo,
padded with EMSA-PKCS1-v1.5 and signed; the output is the modulus-sized block.
`Lc = 0` is `0x6700`. The digital-signature counter is incremented and stored
before the signature is computed; if it cannot be stored the card answers
`0x6F00` without a signature. At `FFFFFF` it stays.

### PSO: DECIPHER (`2A 80 86`)

Requires PW1 in mode `0x82` and, with UIF `0xD7` set, a key press on the badge.
The first data byte is the padding indicator:

- `0x02` selects symmetric **AES** decryption with the key of DO `0xD5`:
  AES-CBC with an initial chaining value of zero over a multiple of 16 bytes
  (OpenPGP 3.4 §7.2.11), loaded for this one operation.
- `0x00` (RSA decryption role) is followed by the cryptogram; the card performs
  RSAES-PKCS1-v1.5 decryption and returns the recovered plaintext. Any other
  indicator byte for an RSA role is `0x6A80`.
- For an ECC role the data is a Cipher DO (`A6 { 7F49 { 86 } }`, every length
  matching its content) carrying the peer's 65-byte P-256 point, and the card
  returns the 32-byte ECDH shared secret.

### PSO: ENCIPHER (`2A 86 80`)

Requires PW1 in mode `0x82` and a key in DO `0xD5`. Encrypts a multiple of 16
bytes with AES-CBC (initial chaining value zero) and answers `0x02 || cryptogram`
(OpenPGP 3.4 §7.2.12).

### INTERNAL AUTHENTICATE (`0x88`)

Requires PW1 in mode `0x82`, `P1=P2=0x00` and, with UIF `0xD8` set, a key press
on the badge. Signs the supplied challenge (for
P-256 a hash, as for PSO:CDS) with the authentication key (ECDSA / EdDSA depending on the AUT curve, or RSA
PKCS#1-v1.5 for an RSA AUT key). This is the operation `gpg-agent` uses for SSH
client authentication.

### MANAGE SECURITY ENVIRONMENT (`0x22`)

Accepted defensively: it validates `P1=0x41`, a `83 01 <ref>` template and that
the reference agrees with the role in P2, then returns success. Key selection is
fixed by role, so MSE is effectively a no-op.

## PW1 / PW3 semantics

| PIN | Reference(s) | Guards | Min length | Default |
| --- | --- | --- | --- | --- |
| PW1 (User) | `0x81` PSO:CDS, `0x82` PSO:DECIPHER and INTERNAL AUTHENTICATE | PSO, INTERNAL AUTHENTICATE | 6 | `123456` |
| PW3 (Admin) | `0x83` | PUT DATA, key generation, PIN reset | 8 | `12345678` |

A cleartext PW1, PW3 or Resetting Code has at most 16 bytes, the same limit the
PIN store enforces and `0xC4` announces. `VERIFY` with a PIN of the wrong length
is answered `0x6700` without consuming a retry.

PIN behaviour follows smartcard semantics:

- Each PIN has **3 retries**. A failed attempt is pre-decremented and persisted
  before the comparison, so a power cycle cannot reset the counter.
- The access status is kept per reference: `VERIFY 0x81` opens PSO:CDS only,
  `VERIFY 0x82` opens PSO:DECIPHER and INTERNAL AUTHENTICATE only.
- `VERIFY` with `Lc = 0` reports the access status: `0x9000` when verified,
  otherwise the remaining retries (`0x63Cx`); a blocked PIN returns `0x6983`.
  `VERIFY` with `P1 = 0xFF` and no data sets the reference to "not verified".
- A wrong PIN returns `0x63Cx` with the remaining count and ends the verified
  state of that PIN (both PW1 modes for PW1). Any change of PW1 or PW3, through
  the card, the badge menu or the KDF DO, ends every verified state.
- The PW1 status byte (first byte of `0xC4`, written with `PUT DATA 0xC4` under
  PW3, `gpg --card-edit` `forcesig`): `0x01` (default) keeps PW1 `0x81` verified
  for several signatures, `0x00` for one PSO:CDS.
- PINs are stored as iterated-salted SHA-256 (OpenPGP S2K) in the
  secure-element-backed PIN store. The iteration count is read from that store at
  verification time; the firmware default is 100000.

#### KDF Data Object (`0xF9`)

The KDF DO lets the host pre-hash PINs with PBKDF2 (SHA-256 or SHA-512) so the
cleartext PIN never crosses the USB / PC-SC link. `GET DATA 0xF9` returns the
stored configuration (or the disabled body `81 01 00`); `PUT DATA 0xF9` (PW3)
enables or disables it. The DO is checked: `81 01 00` alone disables KDF; enabling
needs the algorithm (`81`), hash (`82`), iteration count (`83`), PW1 salt (`84`) and
both initial hashes (`87`, `88`) with the length of the hash, each tag at most once;
anything else is answered `0x6A80` and changes nothing. When enabled, `VERIFY`,
`CHANGE REFERENCE DATA` and the admin `RESET RETRY COUNTER` accept only the
pre-hash length (32 or 64 bytes), and the PW1 / PW3 references are taken from the
initial hashes. Enabling or disabling KDF resets PW1 / PW3 (disabling restores the
cleartext defaults); a PIN that cannot be stored answers `0x6F00` and leaves the
KDF state as it was.

Enabling is compatible with GnuPG's `kdf-setup`: while KDF is off, a 32- or
64-byte PIN field is accepted as a pre-hash on `VERIFY`, `CHANGE REFERENCE DATA`
and `RESET RETRY COUNTER`, so the host can change PW1 / PW3 to their pre-hash form
(cleartext old PIN, pre-hash new value) before `PUT DATA 0xF9` turns the mode on.

### Unblocking and reset

| Command | Effect |
| --- | --- |
| `CHANGE REFERENCE DATA` (`0x24`) | Change PW1 / PW3 given old PIN \|\| new PIN. The old PIN has the length of the stored one, so one command checks exactly one old PIN. Data shorter than twice the minimum length answers `6700` without consuming a retry; the new PIN is checked (`6700`, `6A80`) only once the old one is verified, so no answer tells the length of the stored PIN; each failed attempt consumes one retry of that PIN (persisted before the check); a blocked PIN answers `6983` |
| `RESET RETRY COUNTER` (`0x2C`), `P1=0x02` | Reset PW1, requires PW3 |
| `RESET RETRY COUNTER` (`0x2C`), `P1=0x00` | Reset PW1 using the Resetting Code; the new PW1 is checked only once the code matched, the retry is stored before the code is compared (`0x6F00` without a comparison if it cannot be stored) |
| `TERMINATE DF` (`0xE6`) | Terminate; needs PW3, or both PINs blocked, and a key press on the badge ("Reset all GPG keys?"); without it the answer is `0x6600` |
| `ACTIVATE FILE` (`0x44`) | When terminated, factory-resets the card: every key (SIG, DEC, AUT, RSA, AES), the certificate, the PINs and the state. If an erase or the PIN reset fails it answers `0x6F00` and the card stays terminated, so a second ACTIVATE FILE completes it. A reset started on the badge that fails this way terminates the card too |

The **Resetting Code** (DO `0xD3`) is optional. It is set or cleared with
`PUT DATA` (length 0 clears it) and stored as a salted SHA-256 hash computed with
OpenPGP S2K over 100000 total bytes (a hashed byte count, not an iteration count),
with its own 3-attempt counter; it lets the host reset PW1 without PW3.

While the card is in the terminated lifecycle state, every command except SELECT
and ACTIVATE FILE returns `0x6285`.

## Data objects

GET DATA returns the standard OpenPGP DOs. Selected highlights:

| Tag | Object | Notes |
| --- | --- | --- |
| `0x4F` | AID | `D2 76 00 01 24 01`, version 3.4, manufacturer `CD`, serial from MAC |
| `0x6E` | Application Related Data | Nested: AID, historical bytes, extended length information, general feature management, ext caps, algo attrs, PW status, fingerprints, CA fingerprints, gen dates, key information, user interaction flags |
| `0x65` | Cardholder Related Data | Name, language, sex |
| `0xC0` | Extended Capabilities | `77`: GET CHALLENGE (max 255), key import, PW status changeable, algorithm attributes changeable, PSO:DEC/ENC with AES, KDF; no SM, no private use DOs; cardholder cert max 2048; special DO max 255; no MSE key switch |
| `0xC1`-`0xC3` | Algorithm Attributes | SIG / DEC / AUT |
| `0xC4` | PW Status Bytes | PW1 status byte, max lengths (16), live retry counters |
| `0xC7`-`0xC9` | Fingerprints | SIG / DEC / AUT, v4 (SHA-1, 20 bytes) |
| `0xCA`-`0xCC` | CA Fingerprints | 3 slots |
| `0xCE`-`0xD0` | Generation times | 4-byte big-endian, per role |
| `0x93` | Digital signature counter | 3 bytes |
| `0x7A` | Security support template | `7A 05 93 03 <counter>` |
| `0xDE` | Key information | Key reference and status per role: `00` none, `01` generated, `02` imported |
| `0xFA` | Algorithm information | Every attribute PUT DATA `C1`-`C3` accepts: Ed25519, P-256 ECDSA / ECDH, RSA 2048 / 3072 / 4096 |
| `0x5F50` | URL | Public-key retrieval URL |
| `0xF9` | KDF | PBKDF2 PIN pre-hash configuration (disabled by default) |
| `0x7F21` | Cardholder Certificate | Up to 2048 bytes, stored in NVS |
| `0x7F66` | Extended length information | `7F66 08 02 02 08 00 02 02 08 00`: at most 2048 bytes per command APDU and per response APDU (the CCID message limit); longer commands by command chaining (up to 4096 data bytes), longer responses by `61xx` and GET RESPONSE |
| `0x7F74` | General feature management | `7F74 03 81 01 A0`: display and button |
| `0xD6`-`0xD8` | User interaction flags | SIG / DEC / AUT, two bytes: mode, then `20` (button); see below |

### User interaction flag (UIF)

DOs `0xD6` (PSO:CDS), `0xD7` (PSO:DECIPHER, also with AES) and `0xD8` (INTERNAL
AUTHENTICATE) follow OpenPGP 3.4.1 §4.4.3.6. The first byte is the mode:

| Mode | Meaning |
| --- | --- |
| `00` | Off (default) |
| `01` | On: every operation waits for a key press on the badge |
| `02` | On, permanent |
| `03` | Cached (Yubico): one key press covers the key's operations for 15 s |
| `04` | Cached, permanent (Yubico) |

With the flag set, the card checks PW1 as usual and then shows a prompt on the
badge ("Sign with the OpenPGP key?" and so on), also on the lock screen but not
over a PIN entry. Y, taken only after one second on the display, runs
the operation, N or 15 s without an answer refuse it with `0x6600`. While the
prompt waits, the CCID driver keeps the host waiting with time extension
requests. The prompt is the one the PIV touch policy uses; the cache counts per
key and ends when the badge locks. Each operation reports one result on the badge (signed, or sign failed).

PUT DATA `0xD6`-`0xD8` (requires PW3) takes exactly `<mode> 20`: another length
is `0x6700`, another mode or feature byte `0x6A80`. A permanent flag (`02`,
`04`) is never changed by PUT DATA (`0x6985`); only a factory reset
(TERMINATE DF and ACTIVATE FILE, `GPG RESET` or GPG > Reset on the badge)
clears it. A mode that asks less often than the current one (on > cached >
off) needs a confirmation on the badge first; without it the card answers
`0x6600`. Every UIF change reports a policy change on the badge. The flags
are stored with the card state. GPG > Settings > Touch policy on the badge
changes them with the same rules; there a lower or permanent mode asks for a
confirmation.

`0xD9` (UIF of an attestation key) does not exist: the card has no attestation
key, GET DATA and PUT DATA answer `0x6A88`.

PUT DATA (requires PW3) covers cardholder name / language (up to four codes) /
URL and login data (up to 255 bytes) / sex (`30`, `31`, `32`, `39`); text values
must not contain a NUL byte (`0x6A80`),
the PW1 status byte (`0xC4`, one byte `00` or `01`), the fingerprint and generation-time DOs, CA fingerprints, the algorithm
attributes (curve or RSA switch), the Resetting Code, the AES key, the KDF DO,
the user interaction flags and the cardholder certificate; any other tag
returns `0x6A88`. `GET DATA 0x7F21` returns the stored certificate using
response chaining; an absent certificate returns `0x6A88`.

Persistent card state (fingerprints, generation times, cardholder data, selected
curves, signature counter, PINs' Resetting-Code material, key origins, active
key banks, user interaction flags) lives in a single NVS blob that is signed with the slot-0 P-256 ECDSA
attestation key. A change takes effect only once the blob is stored; if storing
fails the command answers `0x6F00` and the card keeps its previous state. Without a blob
the card starts with defaults if it holds no key; it stores a blob before its
first key. A blob that cannot be read, whose signature does not verify or that is
missing next to a key is not trusted: the card runs on defaults for that boot
with the user interaction flag of every key on, and refuses to save state, so a
stored blob stays intact; a card reset (TERMINATE DF, then
ACTIVATE FILE) writes fresh state.

## Caveats

- **Software keys live in RAM during use.** The decryption key is decrypted into
  RAM for each ECDH operation (the secure element cannot perform ECDH), re-encrypted
  at rest and zeroized after use. The same applies to any role configured for RSA,
  whose private key is a software blob. ECDSA / EdDSA SIG and AUT keys never leave
  the secure element.
- **RSA is a software fallback.** It is slower and weaker than the secure-element
  ECC path and is offered only when a host explicitly selects it; ECC (Ed25519 /
  P-256) is the default and preferred choice.
- **Resetting Code is cleartext-only.** The optional Resetting Code unblock path
  uses the cleartext S2K hash and is not KDF-aware; under an active KDF DO, use the
  admin `RESET RETRY COUNTER` (`P1=0x02`) to unblock PW1.
- **The AES key of DO `0xD5`** is sealed like the other software keys (bound to
  the chip, not to PW1) and used only after PW1 in mode `0x82`.
