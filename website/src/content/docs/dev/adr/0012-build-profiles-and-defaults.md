---
title: "ADR-0012: Build profiles and real feature-flag defaults"
description: Secure-serial gate and DEBUG_MODE defaults, the build profile byte and the SC-013 release gate.
sidebar:
  order: 12
---

**Status**: accepted
**Source**: reverse-spec Discrepancy D1/D3; NFR-008; SC-013; `components/cdc_core/include/cdc_core/feature_flags.h`

## Context

`feature_flags.h` defines the security-relevant build flags. Documentation previously described
some of these defaults incorrectly (D1: serial AUTH gate; D3: what `DEBUG_MODE` disables). The
on-device behaviour is the ground truth. SC-013 defines what makes a build a release vs. a beta.

## Decision

The real compile-time defaults are recorded as follows, and documentation must match them:

- `FEATURE_SECURE_SERIAL` follows Kconfig `CONFIG_SECURE_SERIAL`, which defaults to **y**
  (`components/serial_cmd/Kconfig.projbuild`); `sdkconfig.cdc_badge_usb` and `sdkconfig.release`
  set it. The serial AUTH gate is therefore on in every firmware build. The fallback 0 in
  `feature_flags.h` applies only without the Kconfig symbol (host tests).
- `DEBUG_MODE` defaults **1** (on). It adds development diagnostics (CTAPHID packet logs, main-task
  stack watermark). It disables no lockout and does not open the log gate: in every build
  `INFO` and `DEBUG` log lines reach a serial console only while that console is authenticated.
  It does NOT bypass the self-recovering badge-PIN lockout (that recovery is identical in debug
  and release builds, per FR-003).
- `FEATURE_PLUGIN_AOT` defaults **0** (interpreted WASM only; AOT native code off; see ADR-0006).
- `FEATURE_NVS_EDIT` defaults **0** (destructive NVS-editor actions off).
- `FEATURE_AGENT_DEBUG` defaults **0**. It requires `DEBUG_MODE` and `FEATURE_SECURE_SERIAL`
  (`#error` in `feature_flags.h`).
- The IDF console is off (`CONFIG_ESP_CONSOLE_NONE=y` in `sdkconfig.cdc_badge_usb`), so nothing
  is written to UART0; logs reach the USB serial console.

The PlatformIO environments are the build profiles:

- `cdc_badge_usb` (default): the header defaults above.
- `cdc_badge_release`: the lockdown build for `tools/provision.py`; `DEBUG_MODE=0`,
  `sdkconfig.release` (secure boot, flash and NVS encryption) layered on the dev config, and
  `partitions.release.csv`.
- `cdc_badge_agent`: `FEATURE_AGENT_DEBUG=1` (the `DBG` command) on the dev config; never for a
  conference badge.

Release gate (SC-013): a **release** is a build with firmware version ≥ 1.0 and MUST have
`DEBUG_MODE=0`, `FEATURE_SECURE_SERIAL=1`, `FEATURE_PLUGIN_AOT=0`, and `FEATURE_NVS_EDIT=0`.
Everything before 1.0 is **beta** and is NOT bound by this gate (`DEBUG_MODE` may remain on
during beta). The gate is a release criterion; no build script checks it
(`tools/pio_release_guard.py` checks the opt-in for the lockdown build and refuses a direct
upload, not these flags).

`BUILD_PROFILE_BYTE` encodes only `FEATURE_SECURE_SERIAL` and `DEBUG_MODE`. A change of
`FEATURE_PROVISIONING`, `FEATURE_PLUGIN_AOT`, `FEATURE_NVS_EDIT`, `FEATURE_AGENT_DEBUG` or the
TROPIC01 pairing key between two flashes leaves the byte unchanged and triggers no wipe; the
provisioning firmware relies on this to rotate the pairing key without a wipe.

## Consequences

- Enables: a measurable release gate distinct from the permissive beta defaults; the
  `BUILD_PROFILE_BYTE` factory wipe (ADR-0005) fires whenever `DEBUG_MODE` or
  `FEATURE_SECURE_SERIAL` changes between flashes.
- Must hold: the documentation states these real defaults; a release build (≥ 1.0) with any flag
  deviating does not meet the gate; beta builds are exempt.
- Cost: the default beta profile ships with development diagnostics, so beta devices are not
  hardened until the release flags are set.
