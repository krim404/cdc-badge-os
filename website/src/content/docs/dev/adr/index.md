---
title: Architecture Decision Records
description: Index of the load-bearing architecture decisions for CDC Badge OS, recorded as ADRs.
sidebar:
  order: 99
---

Architecture Decision Records (ADRs) capture the load-bearing technical decisions of CDC Badge OS:
the context, the decision, its status, and its consequences. New ADRs use the MADR-style template
(`_template.md` in this folder).

## Catalog

| ADR | Title | Status | Source |
|-----|-------|--------|--------|
| ADR-0001 | PSRAM-first memory model; internal SRAM reserved | accepted | Constitution II |
| ADR-0002 | Module isolation & single-point registration | accepted | Constitution I |
| ADR-0003 | TROPIC01 slot allocation (`tropic_slot_map.h` authoritative) | accepted | slot map |
| ADR-0004 | Two-KDF PIN hashing is protocol-driven (CTAP2 vs OpenPGP S2K) | accepted | reverse-spec D2 |
| ADR-0005 | No-migration policy + build-profile-byte factory wipe | accepted | Constitution V |
| ADR-0006 | Plugin WAMR sandbox & capability model; AOT default-off | accepted | spec 010 |
| ADR-0007 | `host_api.h` canonical + SDK byte-mirror + versioning | accepted | spec 010 |
| ADR-0008 | Single BLE controller via `IBluetoothController` | accepted | Constitution I |
| ADR-0009 | E-paper refresh-mode discipline (PARTIAL_LIGHT never promoted) | accepted, amended by ADR-0014 | spec 014 |
| ADR-0010 | CP437 display pipeline (no `gfx->print` for i18n text) | accepted | spec 015/016 |
| ADR-0011 | Attestation-signed PIN record in R-Memory slot 0 | superseded by ADR-0015 | spec 002 |
| ADR-0012 | Secure-serial gate + `DEBUG_MODE` build profiles (real defaults) | accepted | reverse-spec D1/D3 |
| ADR-0013 | Off-device plugin emulator re-hosts firmware sources (HAL-factory backends) | accepted | spec 022 |
| ADR-0014 | E-paper refresh escalation chain (PARTIAL → FAST → FULL) | accepted | user reports / GDEY029T94 guidance |
| ADR-0015 | Device secret in R-Memory slot 0, PIN record in NVS (supersedes ADR-0011) | accepted | PIN storage |
| ADR-0016 | Journaled R-Memory record writes through slot 500 | accepted | `rmemWriteWithHeader` |
| ADR-0017 | One prioritized feedback queue for critical operations | accepted | `feedback_report.h` |
| ADR-0018 | Applets with their own credential work on the locked badge | accepted | `usb_applet_lock.h` |
| ADR-0019 | CCID APDUs on a worker task; shared response chaining | accepted | `ccid_driver.cpp`, `resp_chain.h` |
| ADR-0020 | Event-driven WiFi station state machine | accepted | `WifiStateMachine.h` |
| ADR-0021 | Long press of N is the system cancel | accepted | `ViewStack::dispatchLongPress` |
| ADR-0022 | Frame sequencer for e-paper animations, exposed to plugins | accepted | `FrameSequencer.h` |
| ADR-0023 | Alarm service with one shared pool of 64 alarms | accepted | `AlarmService.h` |
| ADR-0024 | Plugin commands return a framed reply | accepted | `host_cmd_reply` |
| ADR-0025 | Third-party fixes are build-time patches, including TinyUSB | accepted | `patches/` |
| ADR-0026 | Yubico management applet, no YubiKey impersonation | accepted | `cdc_scard/mgmt.h` |
| ADR-0027 | Light-sleep power policy with an RTC watchdog backstop | accepted | `SleepManager`, `SleepBackstop.h` |
| ADR-0028 | TROPIC01 firmware minimum and a read-only R-Config | accepted | `Tropic01Element.cpp` |
| ADR-0029 | Known badges in a bond store apart from the host bonds | accepted | `KnownBadgeTable.h` |
| ADR-0030 | BLE client devices with class drivers | accepted | `BleClientManager.h` |
| ADR-0031 | Stable menu ids and favorites | accepted | `MenuActions.h`, `FavoritesStore.h` |
| ADR-0032 | Keypad operating concept | accepted | `KeyCodes.h`, `ViewStack.cpp`, `keypad-navigation.md` |
| ADR-0033 | Security texts come only from the firmware | accepted | `SecurityTexts.h` |
| ADR-0034 | Plugin triggers with one waiting event, taken through the UART and GPIO calls | accepted | `PluginTrigger.h`, `TriggerCore.h` |
| ADR-0035 | 6 MB file volume, set up once at its place | accepted | `VolumeSetup.h` |

ADR files (`NNNN-title.md`) live next to this index, which lists every one of them.
