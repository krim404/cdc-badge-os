---
title: "ADR-0015: Device secret in R-Memory slot 0, PIN record in NVS"
description: Slot 0 holds a write-once device secret; the PIN record with its HMAC verifier and all counters is one NVS blob.
sidebar:
  order: 15
---

**Status**: accepted
**Source**: PIN storage; `components/cdc_core/src/PinManager.cpp`; supersedes ADR-0011

## Context

TROPIC01 R-Memory cannot overwrite a slot: a rewrite is an erase followed by a write, and a reset
between the two leaves the slot empty. A PIN record that is rewritten on every attempt therefore
cannot live in R-Memory without a window in which the record is gone. An empty or unreadable
store must never fall back to a known PIN, and a failed attempt must survive a reset.

## Decision

- R-Memory slot 0 holds a random 32-byte device secret from the chip TRNG. It is written once,
  when the first badge PIN is set, and never rewritten.
- The PIN record is one NVS blob (namespace `pin`, key `record`): badge-PIN verifier
  `HMAC-SHA256(device secret, LEFT(SHA-256(PIN), 16))`, badge retries and consecutive lockouts,
  OpenPGP PW1/PW3 salts, verifiers and retries, duress flag, salt and verifier, remote badge-PIN
  retries, the PW1, PW3 and badge-PIN lengths, the forced badge-PIN change flag and the minimum
  badge-PIN length. Three more bytes hold the attempts of PW1, the Resetting Code and PW3 while one
  of them differs from 3. PW1, PW3 and
  duress verifiers are `HMAC-SHA256(device secret, S2K(PIN, salt))`. Nothing in the record allows
  checking a PIN guess without the chip; OpenPGP compares through `PinManager` only. An NVS blob write leaves
  either the old or the new record.
- The state follows from both stores: slot 0 empty is "not provisioned" (no PIN, the first one is
  set on the badge); secret and record readable is "ready"; anything else, including an
  unreachable chip, is "locked": every PIN is blocked and nothing is written. A locked state caused
  by the record only clears with a full wipe. There is no default badge PIN.
- Setting the first PIN writes the record first and the secret second, so an interruption leaves
  either "not provisioned" or "ready" with the new PIN.
- Every attempt (badge PIN, PW1, PW3) is stored before the comparison. While the supply cannot
  carry a write (`IPowerManager::isWriteSafe()`), every attempt and change fails without a
  comparison.
- An own PIV PIN and its PUK are a record of their own (namespace `mod_piv_pin`) with the same kind
  of verifier and the same rule for attempts.
- `PinManager::changeBadgePin` is the only way to replace an existing badge PIN.

## Consequences

- Enables: no state without a valid record, no default-PIN fallback, a failed-attempt counter that
  survives resets, and verifiers that are useless without the chip.
- Must hold: slot 0 is never erased outside a full wipe; the full wipe clears both NVS and
  R-Memory.
- Cost: the counters sit in plain flash; whoever can write the flash can restore them and keep
  guessing on the badge. On this board that is equivalent to the public pairing key. Each attempt costs one or two NVS writes.
