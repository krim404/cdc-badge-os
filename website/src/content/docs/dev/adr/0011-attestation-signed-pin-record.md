---
title: "ADR-0011: Attestation-signed PIN record in R-Memory slot 0"
description: The PIN record is bound to the device by a slot-0 attestation signature.
sidebar:
  order: 11
---

**Status**: superseded by [ADR-0015](/dev/adr/0015-device-secret-pin-record-in-nvs/)
**Source**: spec 002 (PIN storage); FR-006; `components/cdc_core/src/PinManager.cpp`

## Context

The combined PIN record (badge hash, OpenPGP PW1/PW3 salts/hashes, KDF iteration count, retry
flags, and the optional duress PIN material) is stored in TROPIC01 R-Memory slot 0. ECC slot 0
holds the chip-bound P-256 attestation key. The badge-PIN retry counter lives in RAM; the record
persists the count of consecutive badge-PIN lockouts and the PW1/PW3 counters. A boot grants one
badge-PIN attempt, or none while a lockout is recorded, so a power cycle mid-verify cannot restore
the full badge window.

## Decision

The PIN record is bound to the device by an attestation signature. On save, `PinManager`
appends a P-256 ECDSA signature over the payload bytes `[0..PAYLOAD_SIZE)` produced by the
chip-bound key in ECC slot 0 (`se->ecdsaSign(ATTESTATION_ECC_SLOT, …)`). On load, only the
signed format is accepted. A record with wrong magic or wrong length is replaced with defaults,
which re-signs the slot. A read failure or an invalid signature (`verify_payload_signature`) marks
the record unreadable: every PIN stays blocked, the load is retried on the next verify, and a
persistent failure needs a wipe.

- Signature algorithm: ECDSA over P-256 (SECP256R1), 64-byte raw `r || s`, over `SHA-256` of the
  payload.
- A regenerated or tampered slot-0 key fails verification and blocks every PIN; there is no
  migration (per ADR-0005).
- Random-`k` ECDSA means re-saving the same payload yields a different signature; only
  verification matters.

## Consequences

- Enables: tamper detection of the PIN record and binding to the specific secure element; an
  attacker who rewrites slot 0 (e.g. via the pairing key) invalidates the record rather than
  silently substituting one.
- Must hold: the attestation key stays in ECC slot 0; the signed format is the only accepted
  format; an invalid signature blocks every PIN and never falls back to defaults.
- Cost: each PIN-record save performs an on-chip ECDSA sign; a slot-0 key change blocks every PIN
  until a wipe.
