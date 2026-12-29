---
title: "ADR-0005: No-migration policy and build-profile factory wipe"
description: Pre-1.0 data is disposable; a lower data level or a build-profile byte mismatch triggers a full wipe.
sidebar:
  order: 5
---

**Status**: accepted
**Source**: Constitution V (Pre-1.0 Data Freedom); NFR-002; `components/cdc_core/include/cdc_core/feature_flags.h` (`BUILD_PROFILE_BYTE`); `components/cdc_core/include/cdc_core/FactoryReset.h` (`kMinDataLevel`)

## Context

The project is pre-1.0. Every firmware flash may break on-device data formats. Holders are
expected to keep off-badge backups of critical material. A compile-time `BUILD_PROFILE_BYTE`
encodes the security-relevant build flags: `(FEATURE_SECURE_SERIAL ? 0x02 : 0x00) | (DEBUG_MODE
? 0x01 : 0x00)`. The byte compiled into the running firmware is compared to the byte stored in
NVS at boot. An integer data level in NVS, independent of `APP_VERSION`, records the stored
formats; the firmware carries the minimum data level it reads (`kMinDataLevel`).

## Decision

There is no migration code. New on-device formats replace old ones in the same change; old
formats are deleted, not branched on.

- No version-detection or fallback paths that read an older on-device format.
- No `MAGIC_V1` + `MAGIC_V2` style branches and no fields kept only to read a previous schema.
- Validation MAY reject a mismatching magic / schema and reinit to defaults; that is not
  migration.
- A stored data level that is absent or below `kMinDataLevel`, or a mismatch between the stored
  and compiled `BUILD_PROFILE_BYTE`, triggers the full wipe at boot: NVS partition,
  key store partition, FAT partition, core-dump partition, then every TROPIC01 ECC slot (with a
  new attestation key in ECC slot 0) and every R-Memory slot. Both markers are stored only after every erase
  succeeded, so an interrupted wipe runs again.
- A marker that NVS cannot read (an error other than a missing entry), or a failed flash wipe,
  latches the lockdown (`NVS_UNREADABLE`) and wipes nothing.
- A stored data level above `kMinDataLevel` (a downgrade) triggers nothing and stays as it is.
  Records the older firmware does not know stay unread (see
  [Moving back to firmware 0.9.4](/guide/ykman/#moving-back-to-firmware-094)).

## Consequences

- Enables: a codebase free of dead compatibility paths; security-relevant flag changes
  (toggling `DEBUG_MODE` or `FEATURE_SECURE_SERIAL`) cannot silently run on stale data.
- Must hold: a breaking format change raises `kMinDataLevel` by one and is documented in the
  release notes; if a fix appears to need a migration step, prefer wipe + reinit instead.
  Releases without a format change keep `kMinDataLevel` and do not wipe.
- Cost: the build-profile byte is a beta-phase software guard; bypass-resistant enforcement
  against an active attacker requires Secure Boot v2 with anti-rollback (on the 1.0 roadmap).
