---
title: "ADR-0025: Third-party fixes are build-time patches, including TinyUSB"
description: Fixes to vendored and managed components live as patch files applied at configure time.
sidebar:
  order: 25
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `CMakeLists.txt`; `patches/apply_patch.cmake`; `patches/tinyusb_dwc2_txfifo_lock.patch`

## Context

CalEPD, Adafruit-GFX, WAMR and the managed TinyUSB component carry defects the firmware depends
on being fixed. One TinyUSB defect breaks USB under load on the dual-core ESP32-S3: the DWC2
interrupt handler fills an IN endpoint's TX FIFO and updates `DIEPEMPMSK` while `dcd_edpt_xfer()`
on the other core changes the same registers (CCID wedges under console output).

## Decision

Third-party sources are never edited in place. Each fix is a unified diff in `patches/`, applied
by `apply_patch()` from the top-level `CMakeLists.txt` at configure time: a patch whose reverse
applies is skipped, a patch that applies neither way stops the configure run.

- `tinyusb_dwc2_txfifo_lock.patch`: the TX FIFO fill, the `DIEPEMPMSK` update, EP0 packet
  scheduling and the stall flush run under the spinlock `dcd_edpt_xfer()` holds.
- `wamr_espidf_no_exec_heap.patch`: a request for executable memory fails when the memory
  protection of ESP-IDF leaves no executable heap. Plugins run in the interpreter and need none.
- `wamr_espidf_posix_declarations.patch` and `calepd_freertos_include.patch`: includes that the
  sources need with ESP-IDF 6.

## Consequences

- Enables: reproducible builds on unchanged upstream sources, and patches that survive the
  component manager fetching TinyUSB again.
- Must hold: a version bump of a patched component re-checks every patch against the new source;
  the configure step fails loudly when one no longer applies.
- Cost: patches must be rebased by hand on upstream changes until the fixes land upstream.
