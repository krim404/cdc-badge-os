---
title: Companion tools
description: The host-side Python scripts in tools/ - flashing, plugin and file upload, serial and BLE consoles, backups, core-dump analysis, language-image building and the PlatformIO build helpers.
sidebar:
  order: 9
---

The `tools/` directory holds host-side Python scripts that talk to the badge or
support the build. Most run over the USB CDC serial port and send `AUTH` when
secure serial is enabled; the BLE console talks over Bluetooth instead.
`upload.py`, `backup.py`, `2fa.py`, `gpg_selftest.py`, `provision.py` and the on-device test
runner `ondevice/run.py` take the PIN from the `BADGE_PIN` environment variable
or ask for it (an empty answer skips `AUTH`); none of them falls back to a fixed
PIN. `fido2_largeblob.py` takes the FIDO2 PIN the same way. They also
accept `--pin`, but a value given there shows up in the process list and the
shell history.
`upload.py`, `backup.py`, `2fa.py` and `gpg_selftest.py` send the PIN only to a
port that answers `VERSION` like a badge.

## Overview

| Tool | Purpose | Primary usage |
| --- | --- | --- |
| `flash_firmware.py` | Flash pre-built firmware (bootloader + partitions + app) from a local directory or a GitHub release. | `--dir <path>` or `--release <tag\|latest>`; `--port`, `--erase-nvs`. |
| `upload.py` | Unified upload over serial: install/manage plugins, write a language overlay, or stream an arbitrary file onto the plugins partition. | `--wasm <f> --meta <f>` (plus `--list`/`--info`/`--delete`/`--start`/`--stop`); `--lang-overlay <lang_<code>.json>` (also writes the `kbd_<code>.json` beside it); `--put <local> [--dir] [--name]`. |
| `ble_serial.py` | Interactive serial console over BLE (Nordic UART Service), like a wireless `pio device monitor`. | run with no args to scan and connect to the remembered badge (first run: pick it from the list); `--address <mac>`, `--name`, `--scan`. |
| `backup.py` | Drive the on-device backup command, transfer the encrypted container over the vFAT serial shell, and decrypt/encrypt it off-device. | `--export`/`--import`, `--delete`; `--download`/`--upload <file>`; `--decrypt`/`--encrypt` with `--out`; the passphrase is asked for unless given. |
| `coredump.py` | Read an ESP32 core dump from flash and analyze it with GDB. | `python tools/coredump.py [port] [--elf <firmware.elf>]`. |
| `build_lang_catalog.py` | Check the `lang_<code>.json` files and their keyboard maps and publish them with their list: `languages.json` for the web flasher's "Install languages" section, or `catalog.json` for the badge's language download. | `--output-dir <dir>` (required), `--lang-dir <dir>` (default `assets/i18n`), `--device`. |
| `publish_lang_catalogs.py` | Build the badge's language catalog of every release tag that has the language download into `<output-dir>/<version>/`. | `--output-dir <dir>` (required); needs a clone with tags and history. |
| `i18n_check.py` | Check the `lang_<code>.json` files against the firmware's English strings: unused keys, printf conversions, characters the display cannot draw; list the keys each file lacks. | run with no args to check `assets/i18n`; `--missing`, `--lang-dir <dir>`. See [Languages](/power/languages/). |
| `2fa.py` | Provision OATH credentials (TOTP/HOTP) over the on-device serial command. | `--list`, `--add-totp`/`--add-hotp <name>` (asks for the secret; a secret given as an argument shows up in the process list and the shell history), `--get`/`--del <index>`, plus `--issuer`/`--digits`/`--period`/`--algo`/`--counter`. |
| `start_webflasher.py` | Serve the local web-flasher over HTTP against the most recent local build and the language files of `assets/i18n`, and open the browser. | `--port`, `--no-browser`, `--build`. |
| `pio_submodules.py` | PlatformIO pre-build hook: initialize the pinned git submodules if missing. | runs automatically during the build. |
| `pio_component_manager.py` | PlatformIO build hook: enable the ESP-IDF Component Manager. | runs automatically during the build. |
| `pio_python_deps.py` | PlatformIO build hook: install Python build dependencies into the PlatformIO env. | runs automatically during the build. |
| `pio_sort_libs.py` | PlatformIO build hook (post script): link the component archives in path order. | runs automatically during the build. |

## Notes on usage

### Flashing

`flash_firmware.py` flashes the three binaries to the ESP32-S3 layout
(bootloader at `0x0`, partition table at `0x8000`, app at `0x50000`). Point it at
a directory of `.bin` files (`--dir`) or let it pull a GitHub release
(`--release latest`), whose files it checks against the `SHA256SUMS` of the
release; it warns when a release has none. `--erase-nvs` additionally erases the whole NVS partition
(as listed in `partitions.csv`) in the same write session. The next boot then runs the
[full wipe](/security/caveats/#no-migration-policy), which erases every key, setting, plugin and file. The port is auto-detected if `--port` is omitted.

### BLE console

`ble_serial.py` never connects to a device only because it is called "CDC Badge".
On the first run it lists the badges in range with their addresses and connects to
the one you pick. After the first successful `AUTH` it stores that address in
`~/.config/cdc-badge/ble_badge` and from then on connects to it without asking while it is in range. If the remembered
badge is not in range, it asks again. The link is paired and encrypted: on Linux
and Windows the tool pairs before it subscribes, on macOS the system asks to pair
on the first encrypted access. On the first connection to a device the tool asks
whether the pairing codes on the badge and the computer matched, and sends nothing
until you type `yes`: without a matching code the device may be an impostor that
reads the PIN you type. Answer `yes` without a code only if your badge is already
paired with this computer. Every write waits for the badge's acknowledgement.
It needs `bleak` 1.0 or later.

### Upload

`upload.py` is the one tool for getting content onto the badge over serial. It
installs and manages plugins (`--wasm`/`--meta`, plus list/info/delete/
start/stop), writes a UI language file and its keyboard map to
`/vfat/system/i18n/` and reloads them (`--lang-overlay`), or streams any file onto the plugins partition via the vFAT
`RECEIVE` path (`--put`). It needs `pyserial`.

### Backups

`backup.py` reproduces the firmware's encrypted container format byte-for-byte.
On-device modes (`--export`, `--import`, `--delete`) drive the AUTH-gated backup
command; `--download`/`--upload` move the container over the vFAT shell (a download
is written only when it matches the size and CRC32 the badge reports); and the
off-device `--decrypt`/`--encrypt` modes work with only the passphrase, no badge
attached. See [Encrypted backup & restore](/guide/backup-restore/).

### Core dumps

`coredump.py` reads the core-dump partition from flash and runs it through GDB to
produce a backtrace. It expects `esp-coredump` and `esptool` and uses the
PlatformIO-bundled GDB. The analysis needs the ELF of exactly the flashed
firmware: by default the local build (run it from the project root), for a
release the `cdc-badge-firmware-<tag>.elf` asset of that release (`--elf`). The
dump holds every task stack; the tool keeps it in a private temporary file
(mode 0600) and deletes it after the analysis.

### Language files

`build_lang_catalog.py` publishes the language files for the web flasher: it runs
the `i18n_check.py` checks, copies every `lang_<code>.json` and the keyboard map
`kbd_<code>.json` beside it to `<output-dir>/i18n/` and writes
`<output-dir>/languages.json`, which lists code, endonym (`core.lang_name`),
path, size and SHA-256 of each file and of its map. `kbd_maps.py` builds the
keyboard maps from the xkb data in `tools/xkb` and checks them (see
[Keyboard maps](/power/languages/#keyboard-maps)). The pages pipelines run
it for the flasher and `start_webflasher.py` runs it for the local flasher; it
writes nothing when a file or a map fails its check. With `--device` it writes the
badge's catalog instead: `catalog.json` with the files beside it.
`publish_lang_catalogs.py` runs the `--device` build of each release tag whose
firmware has the language download, with that tag's own files and tools, into
`i18n/<version>/` of the site, so every release keeps its catalog after the next
deployment.

### Build helpers

The three `pio_*` scripts are PlatformIO build hooks, not interactive tools. They
run during the build to initialize submodules, enable the ESP-IDF Component
Manager, and install Python build dependencies.

:::note
`2fa.py` and `start_webflasher.py` are not in the core power-user workflow but
ship in `tools/` for convenience: `2fa.py` provisions two-factor credentials
from the host, and `start_webflasher.py` runs the browser-based flasher locally.
:::
