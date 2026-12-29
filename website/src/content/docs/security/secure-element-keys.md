---
title: Secure element & automatic key generation
description: The TROPIC01 secure element, its ECC slot and R-Memory model, the slot allocation, what operations it performs, and which keys are generated on-chip.
sidebar:
  order: 3
---

The badge stores its private keys in a **TROPIC01 secure element (SE)**, a
separate chip from the ESP32-S3 application processor. Private keys live inside
the SE and the application firmware talks to it over a defined operation set: it
can ask the SE to generate a key, read back a *public* key, or sign a message,
but the operation interface exposes no way to read a private key out.

This page describes the storage model, the slot allocation, the operations the
SE performs, and which keys are created automatically, all from the firmware
source.

## Two kinds of storage: ECC slots and R-Memory

The SE provides two distinct storage areas:

| Area | Count | Slot 0 | Per-slot size | Holds |
| --- | --- | --- | --- | --- |
| **ECC key slots** | 32 (0-31) | reserved | one key pair | private keys (signing) |
| **R-Memory slots** | 512 (0-511) | reserved | >= 444 bytes | metadata / small secrets |

The counts are fixed in both the slot map and the hardware interface
(`ECC_SLOT_MIN`/`ECC_SLOT_MAX` and `RMEM_SLOT_MIN`/`RMEM_SLOT_MAX` in
`main/tropic_slot_map.h`; `ECC_SLOT_COUNT = 32`, `RMEM_SLOT_COUNT = 512` in
`ISecureElement.h`). Slot 0 of each area is reserved.

R-Memory slot capacity depends on the SE's running application firmware: the
firmware treats **444 bytes** as the minimum guaranteed per-slot size and
queries the chip at runtime for the actual size (always between 444 and 475
bytes). Use 444 bytes as the safe planning figure.

## Slot allocation

The slot map is the authoritative, compile-time allocation of ECC and R-Memory
slots across modules (`main/tropic_slot_map.h`):

| Owner | Module ID | ECC slots | R-Memory slots |
| --- | --- | --- | --- |
| Reserved (attestation, PIN) | - | 0 (attestation key) | 0 (PIN device secret) |
| GPG | 2 | 1-4 | 1-3 |
| CA | 3 | 5 | 4 |
| PIV | 9 | 6-8 | 5-8 |
| FIDO2 | 4 | 9-30 | 9-30 |
| TOTP (2FA) | 5 | - | 31-130 |
| GPG RSA keys | 8 | - | 131-142 |
| Password vault | 6 | - | 143-499 |
| Record write journal | - | - | 500 (reserved) |
| Plugins | 7 | 31 | 501-511 |

The PIV R-Memory range ends at `5 + 1 + PIV_RETIRED_KEY_COUNT` (8 with the
default of 2) and the FIDO2 R-Memory range starts right behind it. The count is
the number of retired keys with an R-Memory slot. The PIV card has 20 retired
slots; their keys lie in the flash partition `keystore`.
TOTP, the GPG RSA keys and the password vault use only R-Memory (they store
secrets or software key blobs, not SE key pairs). FIDO2 ends at ECC slot 30 so the single plugin ECC slot (31) does not
overlap. The reserved attestation key in ECC slot 0 is covered on the dedicated
[attestation page](/security/attestation/).

## What the secure element does

The operation interface (`ISecureElement.h`) exposes:

- **Key generation** (`eccGenerate`): create a new key pair directly in an ECC
  slot, on either the **P-256 (secp256r1)** or **Ed25519** curve.
- **Public-key read-back** (`eccGetPublicKey`): retrieve the public key of a
  slot. There is no matching "read private key" call.
- **Key import** (`eccImport`) and **delete** (`eccDelete`).
- **Signing**: `ecdsaSign` (P-256 ECDSA; the SE hashes the message internally
  with SHA-256, so callers must not pre-hash), `ecdsaSignDigest` (P-256 ECDSA
  over a 32-byte digest the caller already computed, used by the OpenPGP card,
  GPG certifications and PIV) and `eddsaSign` (Ed25519).
- **R-Memory** read/write/erase, with a small header helper for module-tagged
  payloads.
- **Hardware TRNG**: `getRandom` (with an ESP32 RNG fallback when no SE session
  is available, logged as a warning) and `getRandomStrict` (returns bytes only
  when they came from the SE TRNG, for keys and seeds).

## How non-exportable the keys are

State this precisely, because it is the heart of the badge's security model:

- The SE **operation interface used by the firmware has no private-key read or
  export call**. The only way to retrieve key material is `eccGetPublicKey`,
  which returns the public key. Signing is performed by handing the message to
  the SE (`ecdsaSign` / `eddsaSign`); the private key of an ECC slot never
  enters application memory. The software keys described below (OpenPGP
  decryption and RSA keys, most PIV keys) are not ECC slot keys and
  are loaded into RAM for each operation.
- Keys can be **created on-chip** (`eccGenerate`), so for those keys no private
  value ever existed outside the SE.

:::caution[What this does and does not prove]
The firmware *cannot* extract a private key through the operation interface, and
on-chip generated keys never leave the SE. This is the protection the source
demonstrates.

It is **not** a claim about physical tamper resistance or laboratory key
extraction. The interface also exposes `eccImport`, so a key that was imported
(rather than generated on-chip) existed in firmware memory at import time. And
the SE reports an `ALARM_MODE` result, indicating it has a tamper/alarm state,
but the strength of that protection against a determined physical attacker is a
property of the TROPIC01 hardware, not something this firmware can guarantee.
:::

## Automatic, on-chip key generation

Several keys are generated **inside the SE**, automatically, rather than being
imported from outside:

- **Attestation / device identity key (ECC slot 0).** Generated on-chip on the
  P-256 curve by the wipe of the secure element, and only there. At boot the
  firmware reads back the public key; an empty slot or another curve is
  reported as unreadable, never replaced. The private key is never exported.
  Full lifecycle on the [attestation page](/security/attestation/).
- **FIDO2 credential keys.** Created on-chip via `eccGenerate` when a new
  credential is registered (`mod_fido2/src/fido2_storage.cpp`).
- **GPG / OpenPGP keys.** The signature and authentication ECC keys are
  generated on-chip via `eccGenerate` in the OpenPGP card path
  (`mod_gpg/src/openpgp/openpgp.cpp`); the SIG key alternates between ECC slots
  1 and 2 and the AUT key between 3 and 4, so a new key is stored before the old
  one is erased. The decryption key
  (P-256 ECDH) and any role configured for RSA are **software keys**: the secure
  element cannot perform ECDH or RSA, so those private keys are held as
  AES-256-GCM-encrypted blobs in R-Memory and decrypted into RAM only for the
  operation. The wrapping key is derived with HKDF from the chip serial number,
  which is not secret, so the encryption hides the key but does not protect it. Their randomness comes from the SE TRNG (`getRandomStrict`; RSA
  through a CTR_DRBG seeded from it). OpenPGP keys on P-384 and X25519 and the
  OpenPGP attestation key are software keys in the flash partition `keystore`, sealed with a
  key derived from the device secret in the secure element. Key generation fails when the TRNG cannot
  be reached. ECC is the default; RSA is an opt-in fallback.
- **PIV keys.** P-256 and Ed25519 keys in 9A, 9C and 9E are generated on-chip via
  `eccGenerate` or imported into the chip via `eccImport`
  (`mod_piv/src/piv_keys.cpp`). All other PIV keys are **software keys**: the
  algorithms the chip does not have (RSA, P-384, X25519), and every key in 9D,
  the retired slots and the attestation slot F9, because the chip has no ECDH and
  no free ECC slot. They come from the SE TRNG (RSA through a CTR_DRBG seeded
  from it) and are stored in the flash partition `keystore`, encrypted with
  AES-256-GCM under a key derived from the device secret in R-Memory. P-256 keys
  that firmware 0.9.4 wrote to 9D, 82 and 83 stay **unencrypted** in one
  R-Memory slot each until they are replaced. R-Memory is readable to
  anyone who can open a session to the chip, which a stock badge allows with the
  public production pairing key (see
  [production hardening](/dev/production-hardening/)). Software keys are
  therefore weaker than a key on a YubiKey or an on-chip key, and the badge says
  so when one is created or imported.
- **YubiHSM Auth credentials and SCP keys.** All of them are software keys in the partition
  `keystore`, encrypted like the PIV keys there. The badge generates P-256 keys from the SE TRNG.

Because these keys are generated locally, a freshly flashed or wiped badge
produces brand-new key material. There is no factory-installed key shared
across devices.

## Chip-bound PIN storage

R-Memory slot 0 holds a random 32-byte device secret from the chip TRNG. It is
written once, when the first badge PIN is set, and never rewritten. The PIN
record lives in NVS; its badge-PIN verifier is
`HMAC-SHA256(device secret, LEFT(SHA-256(PIN), 16))`, so it is bound to this
chip and useless without it. The device secret is as protected as the secure
session: a stock badge lets anyone with the public production pairing key open
a session and read R-Memory, until the pairing key is rotated (see
[production hardening](/dev/production-hardening/)). An empty slot 0 means the badge has no PIN yet; a
secret without a readable record keeps every PIN blocked until a full wipe
(`PinManager::init`). Details on the [PINs & lockout](/security/pin-lockout/)
page.

The record holds two different PIN-hash forms, which is **protocol-driven, not
an inconsistency**: the badge PIN (which doubles as the FIDO2 CTAP2 ClientPIN)
is checked as `LEFT(SHA-256(PIN), 16)`, while the OpenPGP PW1/PW3 PINs use
Iterated+Salted S2K because the OpenPGP card KDF-DO requires it. The duress PIN
and an own PIV PIN with its PUK also use S2K. Each hash is stored only as an HMAC with the device secret. See [ADR-0004](/dev/adr/0004-two-kdf-pin-hashing/) and the
[PINs & lockout](/security/pin-lockout/) page.

## What is verifiable here

| Property | Status |
| --- | --- |
| ECC slots | 32, slot 0 reserved |
| R-Memory slots | 512, slot 0 reserved, >= 444 bytes each |
| Curves | P-256 (secp256r1), Ed25519 |
| Signing | ECDSA-SHA256 (P-256), EdDSA (Ed25519) |
| Private-key export call | None in the operation interface |
| On-chip generation | FIDO2 attestation key, FIDO2 credentials, Ed25519 and P-256 keys of OpenPGP (SIG, AUT) and PIV (9A, 9C, 9E) |
| Key import path exists | Yes (`eccImport`) |
| Hardware TRNG | Yes (`getRandom`, `getRandomStrict`) |
| Tamper/alarm state | Reported by SE (`ALARM_MODE`) |
