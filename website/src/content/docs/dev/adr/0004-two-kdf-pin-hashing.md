---
title: "ADR-0004: Two-KDF PIN hashing is protocol-driven"
description: Badge/FIDO2 PIN and OpenPGP PINs use different KDFs by protocol necessity.
sidebar:
  order: 4
---

**Status**: accepted
**Source**: reverse-spec Discrepancy D2; FR-007, FR-017; `components/cdc_core/src/PinManager.cpp`; `components/mod_fido2/src/ctap2.cpp`

## Context

The badge stores three PIN secrets: the badge PIN (which also serves as the FIDO2 CTAP2
ClientPIN and, by default, the PIV application PIN), the OpenPGP user/admin PINs (PW1/PW3), and the optional
duress PIN. Their hash
representations are fixed by the external protocols that consume them, not by an internal
preference:

- **FIDO2 CTAP2 ClientPIN**: the platform transmits exactly `LEFT(SHA-256(PIN), 16)` (the first
  16 bytes of the SHA-256 of the PIN) at verification time. The authenticator never receives the
  plaintext PIN, so it cannot recompute any salted/iterated hash; it can only compare the
  16-byte value the platform sent. In `ctap2.cpp`, `client_pin_check_pin_hash_enc` decrypts
  pinHashEnc into a `PIN_HASH_SIZE` (16) byte buffer and compares it via
  `pin_storage_verify_fido2_hash`; changePIN passes the decrypted hash to
  `PinManager::changeBadgePin`.
- **OpenPGP PW1/PW3**: the card advertises a KDF-DO, so the host transmits an Iterated+Salted S2K
  (RFC 4880) hash over SHA-256. The card must store and compare the S2K form.

Because the badge PIN and the FIDO2 ClientPIN are the same secret (shared via
`pin_storage_verify_fido2_hash`), the badge PIN representation is bound to the CTAP2 form.

## Decision

PIN hashing is intentionally not uniform; it is determined by protocol:

- The badge PIN (and thus the FIDO2 ClientPIN) is stored as `LEFT(SHA-256(PIN), 16)` by
  `PinManager::computeBadgeHash`.
- OpenPGP PW1/PW3 are hashed with Iterated+Salted S2K over SHA-256 with a per-PIN random salt
  (`PinManager::computeKdfHash`). The record stores an HMAC of each hash with the device secret
  (ADR-0015).
- The duress PIN (internal only, free choice) also uses S2K via `computeKdfHash`, and so do the
  optional own PIV PIN and its PUK.

Unifying these KDFs is rejected: forcing the badge PIN to S2K would break FIDO2 ClientPIN
verification, and forcing OpenPGP PINs to truncated SHA-256 would break the OpenPGP card KDF-DO.

## Consequences

- Enables: one shared PIN secret usable as both the device unlock and the FIDO2 ClientPIN, plus
  spec-conformant OpenPGP card behaviour.
- Must hold: `computeBadgeHash` must remain `LEFT(SHA-256(PIN), 16)` (unsalted, 16 bytes) for as
  long as it doubles as the ClientPIN hash; the S2K path must keep its per-PIN salt and the
  fixed iteration count.
- Cost: the badge PIN hash is unsalted and truncated by protocol constraint; brute-force
  resistance for the badge PIN relies on the on-device retry lockout and on the stored verifier
  being an HMAC with the device secret (ADR-0015), not on KDF cost.
