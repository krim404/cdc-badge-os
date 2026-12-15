---
title: "ADR-0025: Third-party fixes are build-time patches, including TinyUSB"
description: Fixes to vendored and managed components live as patch files applied at configure time.
sidebar:
  order: 25
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `CMakeLists.txt`; `patches/apply_patch.cmake`; `patches/tinyusb_cdc_rx_prep.patch`; `patches/tinyusb_dwc2_txfifo_lock.patch`

## Context

CalEPD, Adafruit-GFX, WAMR and the managed TinyUSB component carry defects the firmware depends
on being fixed. Two TinyUSB defects break USB under load on the dual-core ESP32-S3:

- The CDC class arms the OUT endpoint from the application's read call. The USBD task clears the
  busy flag of a completed OUT transfer before `cdcd_xfer_cb()` has moved its data into the RX
  FIFO, so an application read on another task can start the next transfer over unread bytes
  (lost bytes in plugin uploads).
- The DWC2 interrupt handler fills an IN endpoint's TX FIFO and updates `DIEPEMPMSK` while
  `dcd_edpt_xfer()` on the other core changes the same registers (CCID wedges under console
  output).

## Decision

Third-party sources are never edited in place. Each fix is a unified diff in `patches/`, applied
by `apply_patch()` from the top-level `CMakeLists.txt` at configure time: a patch whose reverse
applies is skipped, a patch that applies neither way stops the configure run.

- `tinyusb_cdc_rx_prep.patch`: an application read only requests the OUT arming, which runs
  deferred on the USBD task (`usbd_defer_func`), serialized with `cdcd_xfer_cb()`.
- `tinyusb_dwc2_txfifo_lock.patch`: the TX FIFO fill, the `DIEPEMPMSK` update, EP0 packet
  scheduling and the stall flush run under the spinlock `dcd_edpt_xfer()` holds.

## Consequences

- Enables: reproducible builds on unchanged upstream sources, and patches that survive the
  component manager fetching TinyUSB again.
- Must hold: a version bump of a patched component re-checks every patch against the new source;
  the configure step fails loudly when one no longer applies.
- Cost: patches must be rebased by hand on upstream changes until the fixes land upstream.
