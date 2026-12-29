---
title: "ADR-0035: 6 MB file volume, set up once at its place"
description: The volume for plugins and files has 6 MB at the end of the flash; a mark in NVS names the volume that was set up, and any other data at its place is erased once.
sidebar:
  order: 35
---

**Status**: accepted
**Date**: 2026-12-29
**Source**: `partitions.csv`, `partitions.release.csv`; `components/plugin_manager/include/plugin_manager/VolumeSetup.h`; `components/plugin_manager/src/PluginStorage.cpp` (`mount`)

## Context

The file volume of firmware 0.9.4 has 2 MB at `0xDF0000`, which plugins and language files fill. The
app partition has room for four times the image. A larger volume in one piece covers the place of the
old one, so its flash is not blank after an update. The firmware never formats a volume because its
mount failed, since that would destroy files that can be repaired.

## Decision

- The flash is divided without a gap: `app0` has 9.1 MB, `keystore` follows, `vfat` has 6 MB at
  `0x9F0000` and ends at the core dump.
- The files of the 2 MB volume are not taken over. The user copies them before the update.
- The key `vfat_place` in the NVS namespace of the wipe markers holds offset and size of the volume
  that was set up. No shell command deletes it; the full wipe does.
- Without the mark, or with the mark of another place, the partition holds data of an earlier layout.
  The firmware erases the whole partition, formats it, stores the mark and tells the user once. Blank
  flash is formatted without a notice. After an interruption the next start begins again, because the
  mark comes last.
- With the mark a failed mount changes nothing in the flash. The same holds when NVS cannot be read.
- The 2 MB place of firmware 0.9.4 needs no mark: with the old partition table the volume stays as it is.

Rejected: copying the files in the firmware. The new volume covers the old one, so a power-safe move
needs a third place in the flash and a state for every step, all for one single start.

## Consequences

- Enables: three times the space for files, and a reserve of more than 5 MB for the firmware.
- Must hold: a change of offset or size of `vfat` empties the volume of every badge at its next update.
- Must hold: settings in NVS that name a file accept that it is missing (language, keyboard map,
  favourites, plugin permissions, lock pictures).
- Cost: the first start after the update erases up to 6 MB, which takes up to about 15 s.
