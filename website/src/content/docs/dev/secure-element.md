---
title: Secure element (TROPIC01)
description: Developer reference for the TROPIC01 secure element - the ECC and R-Memory slot allocation, the ISecureElement operation set, supported curves, and the session model.
sidebar:
  order: 5
---

This is the **developer reference** for the TROPIC01 secure element (SE): the
authoritative slot allocation, the per-slot R-Memory size, the `ISecureElement`
operation set, and the supported curves. For the user-facing security model
(key non-exportability, on-chip generation, tamper-evidence), see
[Secure element & automatic key generation](/security/secure-element-keys/).

The badge stores private keys inside the TROPIC01, a chip separate from the
ESP32-S3 application processor. Two distinct storage areas are exposed: **ECC
key slots** for key pairs and **R-Memory slots** for metadata and small
secrets.

## Storage areas

| Area | Count | Slot index range | Reserved slot |
| --- | --- | --- | --- |
| ECC key slots | 32 | 0-31 | 0 |
| R-Memory slots | 512 | 0-511 | 0 |

The counts and bounds are fixed in two sources that must agree:

- `main/tropic_slot_map.h`: `ECC_SLOT_MIN = 0` / `ECC_SLOT_MAX = 31`,
  `RMEM_SLOT_MIN = 0` / `RMEM_SLOT_MAX = 511`.
- `ISecureElement.h`: `ECC_SLOT_COUNT = 32`, `RMEM_SLOT_COUNT = 512`.

Slot 0 of each area is reserved: `ECC_SLOT_RESERVED = 0` and
`RMEM_SLOT_RESERVED = 0` (`tropic_slot_map.h`). The lowest allocatable
R-Memory slot is `RMEM_SLOT_MIN_ALLOC = 1`.

## R-Memory slot size

The per-slot R-Memory capacity depends on the TROPIC01 Application FW version,
so the firmware exposes both a stable minimum and a runtime query
(`ISecureElement.h`):

| Constant | Value | Meaning |
| --- | --- | --- |
| `RMEM_SLOT_SIZE` | 444 | Minimum guaranteed slot size across all supported FW versions |
| `RMEM_SLOT_SIZE_MAX` | 475 | Ceiling for the largest known FW, used to size stack buffers |
| `getRmemSlotSize()` | runtime | Actual size reported by the running chip; always `>= RMEM_SLOT_SIZE` and `<= RMEM_SLOT_SIZE_MAX` |

Use **444 bytes** for static layouts that must remain stable across reflashes;
query `getRmemSlotSize()` for the real runtime capability. `rmemWrite` accepts
at most `getRmemSlotSize()` bytes. `RMEM_NAME_LEN = 16` is the fixed length of
the R-Memory header name field.

## Slot allocation

The slot map is the compile-time, authoritative allocation across modules
(`main/tropic_slot_map.h`). Each module owns disjoint ECC and R-Memory ranges:

| Module | Module ID | ECC slots | R-Memory slots |
| --- | --- | --- | --- |
| Reserved (attestation, PIN) | - | 0 (attestation key) | 0 (PIN device secret) |
| GPG | 2 | 1-4 | 1-3 |
| CA | 3 | 5 | 4 |
| PIV | 9 | 6-8 | 5-8 |
| FIDO2 | 4 | 9-30 | 9-30 |
| 2FA (TOTP) | 5 | - | 31-130 |
| GPG RSA keys | 8 | - | 131-142 |
| Password vault | 6 | - | 143-499 |
| Record write journal | - | - | 500 (reserved) |
| Plugins | 7 | 31 | 501-511 |

Symbols in `main/tropic_slot_map.h`:

- Module IDs: `MODULE_ID_MOD_SYSTEM` (0), `MODULE_ID_MOD_GPG` (2),
  `MODULE_ID_MOD_CA` (3), `MODULE_ID_MOD_FIDO2` (4), `MODULE_ID_MOD_2FA` (5),
  `MODULE_ID_MOD_PASSWORD` (6), `MODULE_ID_PLUGIN_POOL` (7),
  `MODULE_ID_MOD_GPG_RSA` (8), `MODULE_ID_MOD_PIV` (9), `MODULE_ID_UNKNOWN`
  (255). ID 1 is unassigned.
- ECC ranges: `ECC_SLOT_<OWNER>_START` / `ECC_SLOT_<OWNER>_END` for
  `MOD_GPG`, `MOD_CA`, `MOD_PIV`, `MOD_FIDO2` and `MOD_PLUGINS`.
- R-Memory ranges: `RMEM_SLOT_<OWNER>_START` / `RMEM_SLOT_<OWNER>_END` for
  `MOD_GPG`, `MOD_CA`, `MOD_PIV`, `MOD_FIDO2`, `MOD_2FA`, `MOD_GPG_RSA`,
  `MOD_PASSWORD` and `MOD_PLUGINS`. `RMEM_SLOT_MOD_PIV_END` is derived from
  `PIV_RETIRED_KEY_COUNT`, and `RMEM_SLOT_MOD_FIDO2_START` follows it.
- Journal slot: `RMEM_SLOT_JOURNAL = 500`, outside every module range.
- Owner names in `TROPIC_ECC_SLOT_MAP` and `TROPIC_RMEM_SLOT_MAP` (`mod_gpg`,
  `mod_ca`, `mod_piv`, `mod_fido2`, `mod_2fa`, `mod_gpg_rsa`, `mod_password`,
  `mod_plugins`) match the runtime module names (`IModule::getName()`) where
  the owner is a module; `mod_ca`, `mod_gpg_rsa` and `mod_plugins` are owners
  that are not modules.

Notes from the source:

- 2FA (TOTP), the GPG RSA keys and the password vault hold no ECC key pairs;
  they appear only in the R-Memory map (`TROPIC_RMEM_SLOT_MAP`) and are absent
  from the ECC map (`TROPIC_ECC_SLOT_MAP`).
- GPG keeps every key role in two banks: ECC 1 and 2 hold the signature key,
  ECC 3 and 4 the authentication key, R-Memory 1 and 2 the decryption ECC key,
  and R-Memory 3 the AES key. The GPG RSA range holds two banks of two slots
  per role. A new key goes into the spare bank and replaces the old one only
  once it is complete.
- PIV uses ECC 6, 7 and 8 for P-256 and Ed25519 keys in 9A, 9C and 9E.
  R-Memory 5 holds the PIV state. R-Memory 6 (key 9D) and R-Memory 7 onward (one
  slot per retired key 82, 83, ...) hold P-256 keys of firmware 0.9.4 and of a
  badge without the partition `keystore`; all other PIV keys lie in that
  partition. `PIV_RETIRED_KEY_COUNT` (2, so PIV ends at 8) is the number of
  retired keys with an R-Memory slot, not the number of retired slots of the
  card (20). The FIDO2 R-Memory range starts right behind PIV.
- FIDO2 ECC ends at slot 30, so the single plugin ECC slot 31 (the last
  physical slot) does not overlap. FIDO2 needs one R-Memory slot per ECC
  slot; a `static_assert` in the slot map checks it.
- The plugin R-Memory range 501-511 is a pool whose named sub-slots are assigned
  dynamically at runtime, while the range bounds are validated centrally.
- Module IDs are permanent on-device identifiers and are never reassigned; new
  modules take new IDs.

The reserved attestation key in ECC slot 0 and the PIN device secret in R-Memory
slot 0 are detailed on the [secure-element security page](/security/secure-element-keys/)
and the [attestation page](/security/attestation/).

## Supported curves

`EccCurve` (`ISecureElement.h`) defines two curves:

| Curve | Enum | Module-level byte |
| --- | --- | --- |
| NIST P-256 (secp256r1) | `EccCurve::P256` | 1 |
| Ed25519 | `EccCurve::ED25519` | 0 |

The byte mapping is fixed by `CURVE_BYTE_ED25519` and `CURVE_BYTE_P256`.
`curveByte()` returns the byte of a curve. `curveFromByte()` maps `0` to
Ed25519 and `1` to P-256 and returns `false` for any other byte.

## Operation set

All operations are declared on `ISecureElement` (`cdc_hal`), a pure-virtual
interface. Results are reported via the `SeResult` enum: `OK`,
`ERROR`, `SESSION_REQUIRED`, `SLOT_EMPTY`, `SLOT_OCCUPIED`, `INVALID_PARAM`,
`ALARM_MODE` (tamper detected), `NOT_SUPPORTED`.

### Session management

A secure session is required before operations:

| Method | Signature | Purpose |
| --- | --- | --- |
| `sessionStart` | `bool sessionStart()` | Open a secure session |
| `sessionEnd` | `void sessionEnd()` | Close the session |
| `isSessionActive` | `bool isSessionActive() const` | Query session state |

`ISecureElement` also declares `void sleep()`, which aborts an active session
and sends the L2 `Sleep_Req` (TROPIC01 Sleep mode, about 0.95 mA instead of
1.95 mA idle). It sends nothing to the R-Config, the I-Config or the pairing
keys. The sleep controller calls it before every light sleep (after the
pre-sleep callbacks) and before deep sleep, and `SystemLock` before the
lockdown deep sleep. It does nothing while the chip sleeps, before `start()`,
after the chip refused the request as disabled (`LT_L2_RESP_DISABLED`, the
`CFG_SLEEP_MODE` bit below), after three failed requests in a row (until the
next boot), and in a lockdown the secure element caused (`TR01_*` reasons).

It also does nothing when the RISC-V (application) firmware is older than
`FEATURE_TR01_RISCV_FW_MIN_MAJOR.MINOR.PATCH` in `feature_flags.h` (2.2.0) or
its version is unknown. Application firmware before 2.2.0 can raise a false
Secure Clock frequency-monitor alarm while the oscillator stops for a stand-by
and ramps up again (ts-tr01-app CHANGELOG 2.2.0). Alarm mode lasts until the
chip loses power, and the badge cannot cut it, so such an alarm locks the badge
(`TR01_ALARM_MODE`) until USB and the battery are disconnected. Below 2.2.0 the
chip stays awake, which costs about 1 mA in light and deep sleep, and the wake
path below never runs. `init()` reads both firmware versions once with L2
`Get_Info` requests; `getFwVersion()` returns that copy. With an older RISC-V
firmware the badge logs a warning at boot, shows a notice after a power-on
reset (an info toast that stays until **Y** or **N**), marks the version
`update recommended` in the Expert menu hardware info, and `VERSION` prints
`update_recommended` after the versions. The chip firmware is updated with the
separate updater from the repository `krim404/cdc-badge-updater`; the main
firmware never updates it.

Every public operation takes the bus through `acquireBus()`. While the chip
sleeps, it first sends one L2 request (`Get_Info` RISC-V firmware version),
which returns the chip to Idle, tried three times with a 200 ms pause. A wake
that fails fails only that operation (`ERROR`) and latches no lockdown; the
chip stays marked asleep for the next operation. An alarm on the wake request
locks down (`TR01_ALARM_MODE`). The session is then set up as below. A chip
left asleep across a reset (a reset during light sleep, a deep-sleep wakeup)
is woken by `init()`: when `lt_init()` fails other than with an alarm, it sends
the same L2 request on a freshly initialized L1 and calls `lt_init()` once
more.

After every session setup the firmware reads two R-Config bits and logs their
state: the sleep command enable (`CFG_SLEEP_MODE`) and the maintenance mode
enable (`CFG_START_UP`, bit 3), whose provisioned states are enabled and
disabled. A bit in its provisioned state is logged at info level, a bit in the
other state as a warning (`R-Config 0x.. = 0x........: ... not provisioned`).
The firmware never writes or erases the R-Config; changing these bits is a
provisioning step, see [TROPIC01 R-Config](/dev/production-hardening/#tropic01-r-config).

The session state is the one libtropic keeps for its handle; the firmware has
no flag of its own. Every operation sets the session up when none is active.
When the chip refuses a command for lack of a matching session
(`LT_L2_NO_SESSION`, `LT_L2_TAG_ERR`), the session is set up again and the
command repeated once. A response that libtropic cannot decrypt or that has a
wrong length ends the session on the host; the operation fails and the next
one sets up a new session.

Session setup is tried three times with a 200 ms pause. When every attempt
fails, the system locks down (`TR01_UNREACHABLE` when the chip stayed busy,
otherwise `TR01_INIT_FAILED`); an alarm from the chip locks down at once
(`TR01_ALARM_MODE`). When no session can be set up, operations return
`SESSION_REQUIRED`.

### Pairing-key management

These operations act on the TROPIC01 pairing-key slots (0-3) that
authenticate the secure session. They are used only by the host-driven
provisioning flow in the [production hardening guide](/dev/production-hardening/);
normal firmware flows never call them.

| Method | Signature | Purpose |
| --- | --- | --- |
| `pairingKeyWrite` | `SeResult pairingKeyWrite(uint8_t slot, const uint8_t pub[32])` | Write a 32-byte X25519 host public key into an empty pairing slot. One write per slot; the active slot is rejected. |
| `pairingKeyInvalidate` | `SeResult pairingKeyInvalidate(uint8_t slot)` | Permanently invalidate a pairing slot; the active slot is rejected. Invalidating all four slots bricks the secure element. |
| `activePairingSlot` | `uint8_t activePairingSlot() const` | Pairing slot (0-3) the running firmware authenticates with, reported over serial (`VERSION`) |

### ECC key operations

| Method | Signature | Purpose |
| --- | --- | --- |
| `eccGenerate` | `SeResult eccGenerate(uint8_t slot, EccCurve curve)` | Generate a key pair on-chip in the given slot and curve |
| `eccImport` | `SeResult eccImport(uint8_t slot, const uint8_t* privKey, EccCurve curve)` | Import a 32-byte private key |
| `eccGetPublicKey` | `SeResult eccGetPublicKey(uint8_t slot, uint8_t* pubKey, EccCurve* curve = nullptr)` | Read the public key into a 64-byte buffer: P-256 writes raw X\|\|Y (64 bytes, no `0x04` prefix), Ed25519 writes 32 bytes |
| `eccDelete` | `SeResult eccDelete(uint8_t slot)` | Delete the key in a slot |
| `eccSlotUsed` | `bool eccSlotUsed(uint8_t slot) const` | Check whether a slot holds a key; `false` only when the chip reports the slot empty, a slot whose state cannot be read counts as used |

There is no private-key read or export call. The only key-material read-back is
`eccGetPublicKey`, which returns the public key.

### Signing

| Method | Signature | Notes |
| --- | --- | --- |
| `ecdsaSign` | `SeResult ecdsaSign(uint8_t slot, const uint8_t* msg, size_t msgLen, uint8_t* sig, size_t* sigLen)` | P-256 ECDSA; the message is hashed internally with SHA-256, so callers MUST NOT pre-hash. Output is raw R\|\|S (64 bytes). |
| `ecdsaSignDigest` | `SeResult ecdsaSignDigest(uint8_t slot, const uint8_t digest[32], uint8_t* sig, size_t* sigLen)` | P-256 ECDSA over a caller-supplied 32-byte digest, no internal hashing (for protocols that deliver a pre-hashed value, such as PIV GENERAL AUTHENTICATE). Output is raw R\|\|S (64 bytes). |
| `eddsaSign` | `SeResult eddsaSign(uint8_t slot, const uint8_t* msg, size_t msgLen, uint8_t* sig)` | Ed25519; message length 1-4096 bytes (`INVALID_PARAM` otherwise); output 64 bytes. |

### R-Memory

| Method | Signature | Purpose |
| --- | --- | --- |
| `rmemRead` | `SeResult rmemRead(uint16_t slot, uint8_t* data, uint16_t maxLen, uint16_t* actualLen)` | Read a slot; `SLOT_EMPTY` for an empty slot, `INVALID_PARAM` when the stored data is longer than `maxLen` |
| `rmemWrite` | `SeResult rmemWrite(uint16_t slot, const uint8_t* data, uint16_t len)` | Write a slot (at most `getRmemSlotSize()` bytes) |
| `rmemErase` | `SeResult rmemErase(uint16_t slot)` | Erase a slot |
| `rmemWriteWithHeader` | `SeResult rmemWriteWithHeader(uint16_t slot, uint8_t moduleId, const char* name, uint8_t flags, const uint8_t* payload, uint16_t payloadLen)` | Write a slot with the common header plus payload |
| `rmemReadWithHeader` | `SeResult rmemReadWithHeader(uint16_t slot, RMemHeader* headerOut, uint8_t* payloadOut, uint16_t payloadMax, uint16_t* payloadLenOut)` | Read header plus payload |

The packed `RMemHeader` (27 bytes) carries `magic`, `crc`, `moduleId`, `flags`,
a `char name[RMEM_NAME_LEN]` (16 bytes), `payloadLen` and `slot`. `crc` is the
CRC-32 over the header (with `crc` zero) and the payload; `slot` is the slot the
record belongs to. `rmemReadWithHeader` returns `ERROR` when either does not
match.

`rmemWriteWithHeader` never erases a record before its replacement is stored
in full. An empty target slot is written directly. A target that holds data is
replaced through the journal slot `RMEM_SLOT_JOURNAL` (500,
`main/tropic_slot_map.h`): the new record goes to the journal, then the target
is erased and written, then the journal is erased. Every R-Memory operation first completes
a record the journal still holds (a journal record that fails its CRC is
discarded, its target was not touched yet). A write interrupted by a reset or
power loss therefore leaves the old or the new record. An interrupted write
into an empty slot can leave a partial record that `rmemReadWithHeader`
reports as `ERROR`; the next write to that slot replaces it. A write that returns an
error leaves the old record, or the new one once the journal copy was
complete.

### Random number generation

| Method | Signature | Behaviour |
| --- | --- | --- |
| `getRandom` | `bool getRandom(uint8_t* buffer, uint16_t size)` | Hardware TRNG, with an ESP32 TRNG fallback when no SE session is available (a WARN is logged on fallback) |
| `getRandomStrict` | `bool getRandomStrict(uint8_t* buffer, uint16_t size)` | Hardware TRNG only; returns false and leaves the buffer untouched if the SE TRNG is unreachable. Use for keys and seeds. |

### Diagnostics

| Method | Signature | Purpose |
| --- | --- | --- |
| `getChipId` | `bool getChipId(uint8_t* serialNum, uint8_t size)` | Read the chip serial number |
| `getFwVersion` | `bool getFwVersion(uint8_t riscvVer[4], uint8_t spectVer[4])` | RISC-V and SPECT FW versions read at `init()` (index 3 major, 2 minor, 1 patch, 0 build); `false` when the read failed |
| `fwUpdateRecommended` | `bool fwUpdateRecommended() const` | RISC-V FW older than `FEATURE_TR01_RISCV_FW_MIN_*` (2.2.0); `false` when the version is unknown |
| `getRmemSlotSize` | `uint16_t getRmemSlotSize() const` | Runtime R-Memory slot size |

The instance is obtained via the factory `getSecureElementInstance()`
(`ISecureElement.h`).

## Source files

| Concern | File |
| --- | --- |
| Slot allocation (authoritative) | `main/tropic_slot_map.h` |
| Operation interface, curves, sizes | `components/cdc_hal/include/cdc_hal/ISecureElement.h` |
| User-facing security model | [/security/secure-element-keys/](/security/secure-element-keys/) |
