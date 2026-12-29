---
title: "ADR-0003: TROPIC01 slot allocation"
description: tropic_slot_map.h is the single authoritative slot map.
sidebar:
  order: 3
---

**Status**: accepted
**Source**: `main/tropic_slot_map.h`; Constitution III; FR-012/FR-020/FR-030

## Context

The TROPIC01 secure element provides 32 ECC slots (0 to 31) and 512 R-Memory slots (0 to 511).
An R-Memory slot holds 444 B on application firmware older than 2.0.0 and 475 B from 2.0.0 on;
static layouts use the 444 B minimum (`ISecureElement::RMEM_SLOT_SIZE`). Private keys live in ECC
slots; metadata, the PIN device secret and some software keys live in R-Memory. The other software
keys live in the flash partition `keystore`. Slot 0 of each space is
reserved. Module IDs are permanent on-device identifiers and must never be reassigned.

## Decision

`main/tropic_slot_map.h` is the single authoritative slot map. All consumers fetch ranges via
the central map (`TropicSlotMap`); no module hardcodes its own ranges elsewhere.

| Module | ECC slots | R-Memory slots |
|--------|-----------|----------------|
| SYSTEM (attestation key, PIN device secret) | 0 | 0 |
| GPG (two banks each of SIG and AUT; two banks of DEC, AES key of DO D5) | 1 to 4 | 1 to 3 |
| CA | 5 | 4 |
| PIV (9A, 9C, 9E in ECC; state, P-256 keys 9D, 82, 83 in R-Memory; other keys in the partition `keystore`) | 6 to 8 | 5 to 8 |
| FIDO2 | 9 to 30 | 9 to 30 |
| 2FA (TOTP/HOTP/CR) | - | 31 to 130 |
| GPG RSA keys (two banks per role, two slots per bank) | - | 131 to 142 |
| Password vault | - | 143 to 499 |
| Record write journal (ADR-0016) | - | 500 |
| Plugin pool | 31 | 501 to 511 |

The PIV R-Memory range follows `PIV_RETIRED_KEY_COUNT` (default 2, at most 20), the number of retired
keys with an R-Memory slot; the card has 20 retired slots. The FIDO2
R-Memory range starts behind it. The plugin ECC slot 31 is the last physical ECC slot. Plugin
R-Memory sub-slots inside 501 to 511 are assigned dynamically at runtime, but the range itself is
part of the central map.

The map is validated once at first use (`TropicSlotMap::validateOnce`): bounds, reserved slot 0,
the journal slot and overlaps. A module whose map is invalid does not start, and the UI shows a
sticky alert. The build checks only the `static_assert`s in `tropic_slot_map.h` (one FIDO2
R-Memory slot per ECC slot, the retired key count).

## Consequences

- Enables: each module reads/writes only its own slots; an overlapping or out-of-range map stops
  the affected modules instead of letting them write into another module's slots.
- Must hold: this table stays in sync with `tropic_slot_map.h`; new modules get new IDs and
  unused ranges, never a reused freed slot/ID; no module range includes the journal slot.
- Cost: slot exhaustion (e.g. > 22 FIDO2 credentials, > 100 OATH accounts, > 357 vault entries)
  is a hard limit set by the map, not a soft one. Two-bank key roles spend twice the slots for a
  key replacement that never leaves the role without a key.
