---
title: "ADR-0016: Journaled R-Memory record writes"
description: A record that replaces an existing R-Memory record goes through the journal slot 500.
sidebar:
  order: 16
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_hal/include/cdc_hal/ISecureElement.h` (`rmemWriteWithHeader`); `components/cdc_hal/src/Tropic01Element.cpp` (`settleJournal_unlocked`, `rmemReplaceJournaled_unlocked`); `main/tropic_slot_map.h` (`RMEM_SLOT_JOURNAL`)

## Context

TROPIC01 R-Memory cannot overwrite a slot: replacing a record is an erase followed by a write,
and a reset between the two leaves the slot empty. Key material and credential records (OpenPGP,
PIV, FIDO2, OATH, password vault, plugin storage) live in R-Memory, so a reset during an update
would lose the record.

## Decision

Module records are written with `ISecureElement::rmemWriteWithHeader`, which prefixes a header
(magic, CRC-32, module ID, flags, name, payload length, owning slot).

- An empty slot is written directly.
- A slot that holds a record is replaced through the journal slot (`RMEM_SLOT_JOURNAL = 500`):
  the new record goes to the journal first, then to its own slot, and the journal is erased last.
- Every R-Memory operation first settles the journal: a complete journal record is written to
  the slot named in its header, an incomplete one is discarded.
- `rmemReadWithHeader` reports a record with a bad CRC or a foreign slot number as an error.
- No write starts while the supply cannot carry it (`IPowerManager::isWriteSafe()`).

## Consequences

- Enables: a replaced record is always either the old or the new one after a reset.
- Must hold: slot 500 belongs to no module range (`TropicSlotMap` rejects a map that includes
  it); modules use `rmemWriteWithHeader` for records they replace in place. An interrupted first
  write into an empty slot can still leave a partial record, which reads as an error.
- Cost: a replacement costs three R-Memory operations instead of two. The PIN device secret in
  slot 0 is written once with a plain `rmemWrite` and never replaced (ADR-0015).
