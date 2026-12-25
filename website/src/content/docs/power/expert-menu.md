---
title: Expert menu
description: "The Expert menu under Settings: hardware info, module enable/disable, encrypted backup, the duress PIN, secure-element cache maintenance, ship mode and bootloader entry."
sidebar:
  order: 6
---

The Expert menu groups the maintenance and diagnostic actions that are not part
of everyday use. Open it from **Main menu → Settings → Expert**, the last
entry of Settings. On entry the badge
shows a "Caution" notice over the menu; <kbd>Y</kbd> or <kbd>N</kbd> dismisses it
without selecting an entry.

:::caution
These actions reach hardware and stored data directly. Rebooting into the
bootloader and rebuilding secure-element caches keep your data but interrupt
normal operation; toggling modules and setting a duress PIN change how the
badge behaves. Read each entry below before using it.
:::

## Entries

The menu is built from a fixed top group, then any module-provided entries (for
example the **System Files** explorer), then a fixed bottom group. The fixed
entries are:

| Entry | What it does |
| --- | --- |
| **Hardware Info** | Opens a read-only screen that probes the I2C bus, power IC (BQ25895), keypad expander (TCA9535), display, TROPIC01 secure element (including its session state, RISC-V/SPECT firmware versions, with `(update recommended)` after a RISC-V version older than 2.2.0, and R-Memory slot size), WiFi and BLE, and reports heap/DRAM memory usage. |
| **Firmware Check** | Opens a read-only screen showing the running firmware version and the plugin host API level. When WiFi is already connected it also checks the upstream GitHub releases and reports whether a newer version is available; while online it also syncs the clock over NTP and stores the latest found version with the check date (shown as `v0.7.3 (checked: 24.06.26)` here and in the `VERSION` serial command). Only a release tag of the form `vX.Y.Z` counts as a result; any other answer is reported as a failed check. With WiFi off it shows the version info, the last stored result, and a note that the update check needs WiFi. Press `[Y]` to re-check; if WiFi is off, `[Y]` connects using the saved network first, or opens WiFi Setup when none is saved, then checks. Only one check runs at a time: reopening the screen while a check is still running shows that check instead of starting another. |
| **Modules** | Opens the module list. Each row shows a module name and its current status. Selecting a module toggles it enabled/disabled and starts or stops it; a module that failed to start shows an error and selecting it offers a retry. |
| **Backup** | Opens the encrypted backup submenu (Export / Import / Delete). See [Encrypted backup & restore](/guide/backup-restore/). |
| **Set Duress PIN** | Starts the duress-PIN setup flow. See [Duress PIN / self-destruct](/security/duress/). |
| **TR01 Cache Rebuild** | Rebuilds the cached TROPIC01 metadata and reports OK or failure. |
| **TR01 Cache Cleanup** | Erases TROPIC01 records that sit in another module's slot range, rebuilds the cache and reports OK or failure. |
| **Shipping Mode** | Disconnects the battery for storage/shipping after a confirmation prompt. See [Ship mode](/guide/power-sleep/#ship-mode). |
| **Bootloader** | Reboots the badge into USB download mode for flashing after a confirmation prompt. It shows a "bootloader mode" lock screen, sets the ROM download-boot bit and restarts; the restart disconnects USB so the host sees the ROM loader. |

:::note[Module-provided entries]
Modules can add their own rows between the top and bottom groups. The **System
Files** explorer (the full file view, including the `system/` folder) appears
here when the `mod_vfat` module is enabled, and the **NVS Browser** (or **NVS
Editor**) when the `mod_nvsedit` module is enabled. See
[File storage & NVS tools](/power/storage-tools/).
:::

## Modules: enable and disable

The **Modules** screen lists every registered module with a status marker.
Selecting an entry:

- toggles the module's enabled state and immediately starts or stops it;
- if a module fails to start, shows the failure reason. A start can fail because
  a secure-element slot is in error, because there is no free USB interface
  slot, or for a generic reason;
- if the toggle changes the USB configuration (for example enabling a USB-HID
  module), shows an alert that you need to re-plug the badge. It stays until
  <kbd>Y</kbd>, <kbd>N</kbd> or holding <kbd>N</kbd> closes it.

A module that is in an error state shows that error; selecting it offers to
retry initialization rather than toggling it.

Toggling asks for no PIN. The menu is reachable only on an unlocked badge, and
the choice stays in effect after the badge locks.

The factory-default enabled state of each module is fixed at build time. Your
own enable/disable choices persist independently in NVS and survive reboots.

## TROPIC01 cache maintenance

The badge keeps a cache of the record names stored in the TROPIC01 secure
element, so lists open without reading the chip. The boot rebuilds the cache
from the chip when it is missing or was built for another slot layout, and the
next boot rebuilds it after a cache read or write failed. A new record goes only
into a slot the chip reports as empty, so an outdated cache never causes an
overwrite. Two Expert actions maintain the cache:

- **TR01 Cache Rebuild** re-reads the secure element and rebuilds the cache.
- **TR01 Cache Cleanup** erases every record whose header names a module that
  does not own its slot, then rebuilds the cache. It decides from the chip
  only; slot 0 and data without a record header are never erased.

Both run synchronously, show a working indicator, and report OK or failure. Use
them if the badge reports inconsistent secure-element state.

## Ship mode

**Shipping Mode** disconnects the battery so the badge can be stored or shipped
without draining it. Selecting it shows a confirmation prompt first; on confirm
the badge draws a ship-mode notice on the e-paper and then the charger opens its
BATFET, so the badge powers off (or keeps running from USB if USB is attached).
The same action is available by holding the Flash button for three seconds or via
the `SHIPMODE` serial command. Full details are on the
[Power, battery & sleep](/guide/power-sleep/#ship-mode) page.

## Bootloader entry

**Bootloader** is the on-device way to enter USB download mode without holding
the BOOT button. Selecting it asks for confirmation first, like **Shipping
Mode**. On confirm the badge switches to a quiet lock-screen state ("BOOTLOADER
MODE", "RESET or esptool resumes"), sets the ROM download-boot bit and restarts
with `esp_restart()`. Its shutdown handlers disconnect USB, and the ROM loader
then enumerates so a flashing tool on the host can talk to it. The bit survives
that software restart. The RESET button clears it and starts the firmware
again, and so does esptool after flashing with its default `--after hard-reset`.
The `BOOTLOADER` serial command (after `AUTH`) does the same, with the same
prompt on the badge.
