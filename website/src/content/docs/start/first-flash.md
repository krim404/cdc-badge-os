---
title: Flashing the firmware
description: How to flash CDC Badge OS with the web flasher or the Python tool, and how to enter bootloader mode.
sidebar:
  order: 2
---

CDC Badge OS targets the **ESP32-S3** on the CDC Badge v1.0/v1.1. This page covers the two ways
to flash it, the browser web flasher and the Python flash tool, and how to enter bootloader mode.

:::danger[Pre-1.0 software]
This firmware is pre-1.0. A flash can wipe stored data, and breaking changes between versions
are expected. If an update boots into a broken state, run **Install firmware** again, then run
**Install languages** after the first boot.
:::

## Option A: Browser web flasher (easiest)

The [web flasher](https://krim404.github.io/cdc-badge-os/flasher/) flashes directly from the
browser over Web Serial, with [ESP Web Tools](https://esphome.github.io/esp-web-tools/).

Requirements:

- Google Chrome or Microsoft Edge (desktop) with Web Serial support.
- A data-capable USB cable. Charge-only cables will not enumerate the device.
- No other program or browser tab that uses the badge's serial port.

### The badge runs CDC Badge OS

1. Connect the badge, type its PIN on the page and press **Restart into the bootloader**. Choose
   the badge in the browser's port list. A badge without a PIN needs an empty field.
2. If the badge runs firmware older than 0.9.5, the page lists what the update erases. Copy your
   files first, tick **I have copied what I need** and press **Continue**.
3. Press <kbd>Y</kbd> on the badge within 30 seconds.
4. Press **Install firmware**. In bootloader mode the badge is a different USB device, so the
   browser asks for a port again: choose **ESP32_S3** or **USB JTAG/serial debug unit**. A port you allowed before
   is used without asking.
5. The badge starts by itself after the install. If its display does not change, press **RESET**
   once. The first start after an update can take a few minutes; do not unplug the badge meanwhile.

The page reads the version with `VERSION`, sends the PIN with one `AUTH`, then `BOOTLOADER`. It
neither stores nor logs the PIN and never repeats a wrong one, because the badge allows
[three remote attempts](/security/pin-lockout/#keypad-and-remote-attempts).

### New or not responding badge

Use the [keys](#hardware-always-works) to enter bootloader mode, then press **Install firmware**
and choose **ESP32_S3** or **USB JTAG/serial debug unit**.

### Leave the bootloader without an install

Press **RESET** on the badge, or **Leave the bootloader** on the page when a case covers the key.
The badge starts its installed firmware after about 10 seconds.

### What the install writes

**Install firmware** writes bootloader, [partition table](#the-partition-table-belongs-to-the-update)
and app. Use it on a fresh badge and for every upgrade. Keys, PIN, 2FA, passwords, vCards, WiFi and
plugin settings stay unless the first boot runs the full wipe (see below). Plugins, language files,
your own files and backups on the badge stay only when it already runs 0.9.5 or newer: from an
older version, copy them first and install plugins and languages again afterwards.

The install shows an **Erase device** checkbox, unchecked by default. Unchecked keeps your data.
Ticking it erases the whole flash before writing: FIDO2/U2F, GPG and TOTP keys, passwords, PINs,
settings, plugins and files go, and the first boot runs the full wipe. Tick it only to reset the
badge completely, for example when its stored data is broken or the badge changes hands.

Below the install, **Install languages** writes the shipped UI language files to a badge
that runs CDC Badge OS, over the serial shell and with the badge PIN, without touching anything
else on the badge. Use it after a first boot with the full wipe and after an upgrade to get
languages that are new in the release.
See [Languages](/power/languages/#installing-the-shipped-languages).

The first boot runs the full wipe on a fresh badge, after a build-profile change, and when the
new firmware expects a higher data level than the one stored on the badge (installing 0.9 on a
badge with an earlier version is such a case). The full wipe erases NVS, the key store, the plugins partition,
the core-dump partition and every secure-element slot, so everything has to be set up again.
Ticking **Erase device** always leads to this wipe. That boot takes longer than usual; do not
unplug while the display is still updating. English and German are built in and keep working;
French, Italian, Spanish, Polish and an up-to-date German overlay need **Install languages**. The
order is: **Install firmware**, first boot (wait for the wipe, set the PIN), **Install languages**.

## Option B: Python flash tool

Put the badge into [bootloader mode](#bootloader-mode) first.

`tools/flash_firmware.py` flashes the pre-built CI/release binaries with `esptool`. It can
flash from a local directory or download a GitHub release.

```bash
# Download and flash the latest GitHub release
python tools/flash_firmware.py --release latest

# Flash a specific release tag
python tools/flash_firmware.py --release v1.0.0

# Flash from a local directory of .bin files
python tools/flash_firmware.py --dir ./artifacts/

# Pick the serial port manually
python tools/flash_firmware.py --dir ./artifacts/ --port /dev/cu.usbmodem1101

# Erase the NVS partition while flashing; the first boot then runs the full wipe
python tools/flash_firmware.py --release latest --erase-nvs
```

What the tool does:

- Targets chip `esp32s3` at 460800 baud, flash mode `dio`, 80 MHz, 16 MB.
- Auto-detects the serial port (or use `--port`).
- Resets into the app automatically after flashing (`--after hard_reset`).
- With `--erase-nvs`, it erases the whole NVS partition (offset and size from `partitions.csv`,
  `0x9000` and `0x47000` bytes) in the same write session, before the badge restarts. The wipe
  markers go with it, so the first boot runs the full wipe: keys, PINs, plugins and files are
  erased too, not only the settings. If that write fails, the tool reports an error.

It writes three binaries at these offsets:

| Offset | Binary |
|--------|--------|
| `0x0` | bootloader |
| `0x8000` | partitions |
| `0x50000` | firmware (app) |

:::note
The application partition lives at `0x50000`, not the ESP-IDF default of `0x10000`.
:::

## Bootloader mode

The badge must be in the ESP32-S3 ROM download (bootloader) mode for flashing. The web flasher
switches a running badge itself. For the Python tool, or without the page, there are two ways in.

### Software (badge already running CDC Badge OS)

- On the badge UI, open **Settings → Expert → Bootloader**, or
- over the USB serial console, authenticate first, then request the bootloader and
  press <kbd>Y</kbd> on the badge:

  ```text
  AUTH <pin>
  BOOTLOADER
  ```

The `BOOTLOADER` serial command requires an authenticated session, so you must send `AUTH`
with the badge PIN first. After a successful `AUTH`, `BOOTLOADER` shows a question on the badge.
<kbd>Y</kbd> within 30 seconds reboots the device into USB download mode. After flashing, the
device hard-resets back into the new firmware on its own.

### Hardware (always works)

1. Press and hold the **FLASH** button.
2. Briefly press **RESET** while still holding **FLASH**.
3. Release **FLASH**.

:::note
In bootloader mode the e-paper display does not update and the badge can look switched off.
That is expected.
:::

## The partition table belongs to the update

Always flash the partition table (`0x8000`) together with the firmware. The web flasher and
`tools/flash_firmware.py` do that, and so does `pio run -t upload`. Writing the table erases
no data by itself.

### Before an update from 0.9.4: copy your files

This firmware has a larger volume for plugins and files: 6 MB instead of 2 MB. It covers the place of
the old volume, so **the update empties it**. Before you flash:

1. Copy your files to a computer, over the
   [USB drive](/power/storage-tools/#usb-mass-storage-mod_msc) or with `VFAT GET`. The backup file
   `backup.cdcbak` and the lock pictures are among them.
2. Note your plugins: the **Plugins** menu lists them, as does `tools/upload.py --list`. The folder
   `data` of the USB drive holds the files the plugins stored.

At the first start the badge erases the volume, which takes up to about 15 seconds, and says
**Storage was enlarged and is empty now**. Then install the languages and plugins again and copy your
files back.

Everything outside the volume stays: keys, PINs, passwords, contacts and settings. That includes what
belongs to a plugin:

- **Permissions:** the same plugin file starts without a question. Another version asks again.
- **Settings** a plugin stored in the badge are back with the plugin. Files in its data folder are not.
- **Favorites** show `?` until the plugin is installed.
- **Language:** the badge speaks English until the language file is back, then the language you chose.
  German is built in.

### With the firmware file alone

A badge that got only `firmware.bin` may still have the table of firmware 0.9.4. It starts and keeps
its data, also the files in the 2 MB volume, but the key store is off:

- PIV takes P-256 keys in `9A`, `9C`, `9D`, `9E`, `82` and `83`, and Ed25519 keys in `9A`, `9C` and
  `9E`. Every other key and PIV attestation are refused with `6985`.
- OpenPGP takes no P-384 and X25519 keys and has no attestation key.
- `ykman config set-lock-code` is refused.

Everything else works. Flash again with the partition table to switch the key store on and to get the
larger volume; copy your files before.

To install an older firmware, read [Moving back to firmware 0.9.4](/guide/ykman/#moving-back-to-firmware-094)
first.

## Partition and flash layout

The on-device partition table:

| Partition | Type | Offset | Size |
|-----------|------|--------|------|
| `nvs` | NVS (settings) | `0x9000` | `0x47000` |
| `app0` | app (factory) | `0x50000` | `0x920000` |
| `keystore` | NVS (sealed keys, certificates) | `0x970000` | `0x80000` (512 KB) |
| `vfat` | FAT (plugins, language overlay, user files) | `0x9F0000` | `0x600000` (6 MB) |
| `coredump` | coredump | `0xFF0000` | `0x10000` |

The CI builds one install manifest for the web flasher, `manifest.json`. It targets
`chipFamily` `ESP32-S3`, sets `new_install_prompt_erase: true` and flashes three parts:

| Part | Offset (decimal) | Offset (hex) |
|------|------------------|--------------|
| `bootloader.bin` | 0 | `0x0` |
| `partitions.bin` | 32768 | `0x8000` |
| `firmware.bin` | 327680 | `0x50000` |

The manifest writes neither `nvs` nor `keystore` nor `vfat`.

Next to the manifest the pages pipeline publishes `languages.json` and the language files under
`i18n/`, generated from `assets/i18n` of the release by `tools/build_lang_catalog.py`; the
**Install languages** section reads them.

## After flashing

- Plugins are optional and live in the separate 6 MB FAT partition. They can be installed and
  updated without re-flashing the firmware, via the plugin web installer.
- For a first boot with the full wipe, allow extra time while it runs, then run **Install languages**.

## If the badge shows SYSTEM LOCKED

The badge stops with a **SYSTEM LOCKED** screen when its secure element, its
settings storage (NVS) or another boot step fails. The screen names the reason. Nothing is
erased.

1. Press **RESET** (SW13). A cause that has gone away clears with this, and an
   interrupted full wipe starts again.
2. Reason "Secure element alarm": unplug USB, then hold **PW ON** (SW12) for
   12 seconds on battery, or disconnect the battery. The secure element only
   leaves its alarm mode without power.
3. Reason "Non-volatile storage unreadable": back up the flash before anything else. The steps are in
   [Repairing an unreadable NVS by hand](/security/caveats/#repairing-an-unreadable-nvs-by-hand);
   erasing is the last step and removes every setting and key.

After the next reset, `VERSION` on the serial console shows the reason as
`Last lockdown:`. Details: [System lockdown](/security/caveats/#system-lockdown).

:::note
Internal documentation links on this site use root-relative paths. If the site is served
under a base path, those links may need the base prefix applied.
:::
