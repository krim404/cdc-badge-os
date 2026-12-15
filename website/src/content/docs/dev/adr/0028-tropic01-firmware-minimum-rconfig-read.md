---
title: "ADR-0028: TROPIC01 firmware minimum and a read-only R-Config"
description: The firmware recommends TROPIC01 application firmware 2.2.0 or newer and never writes the R-Config.
sidebar:
  order: 28
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_core/include/cdc_core/feature_flags.h` (`FEATURE_TR01_RISCV_FW_MIN_*`); `components/cdc_hal/src/Tropic01Element.cpp` (sleep model, `checkRConfigBits`); `components/cdc_os_ui/src/AppUi.cpp` (`ui_on_system_ready`)

## Context

TROPIC01 application firmware older than 2.2.0 can raise a false alarm around the sleep
stand-by window; the alarm stops the badge in lockdown until the secure element is power-cycled.
The sleep command and a disabled maintenance mode are R-Config settings. Writing the R-Config without erasing it first can put the
chip permanently into alarm mode, and the regular firmware has no reason to change it.

## Decision

- `FEATURE_TR01_RISCV_FW_MIN_*` (2.2.0) is the lowest application firmware the badge trusts with
  sleep. `init()` reads the firmware versions once; `sleep()` does nothing when the version is
  unknown or older, or after three failed sleep requests in a row in one boot. libtropic is
  v4.2.0, so application firmware up to 2.2.0 is accepted.
- After a power-on reset with older firmware, an info toast names the version and recommends an
  update; `TR01 INFO` and the hardware info page show it too. The update itself is a provisioning
  step outside this firmware.
- At session start the firmware only reads the R-Config (`lt_r_config_read`) and logs whether
  the sleep command is enabled and maintenance mode is disabled. It never writes or erases the
  R-Config; changing it is a provisioning step with the erase-then-write procedure.

## Consequences

- Enables: badges with old secure element firmware keep working, awake, and tell the owner.
- Must hold: no code path in the regular firmware calls an R-Config write or erase, an I-Config
  write or a firmware update; the pairing-key write is reachable only in the `FEATURE_PROVISIONING` build (`TR01 PAIR_WRITE`).
- Cost: on firmware older than 2.2.0 the secure element stays awake and draws more power in
  light sleep.
