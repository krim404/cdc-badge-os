---
title: Build and flash
description: Build CDC Badge OS with PlatformIO and ESP-IDF, understand the MODULES-list code generation, the flash partition layout, and the internal-RAM-versus-PSRAM memory model.
sidebar:
  order: 2
---

CDC Badge OS builds with PlatformIO on top of the ESP-IDF framework. The firmware environment is `cdc_badge_usb` (`platformio.ini`); `cdc_badge_agent` adds the [agent debug interface](/dev/agent-debug/) for development boards, and `native` runs the host tests. `cdc_badge_release` is the production lockdown build for `tools/provision.py` only: its bootloader burns the secure-boot and flash-encryption eFuses, which cannot be undone, so it refuses to build without `CDC_PROVISION_EXPERIMENTAL=1` and always refuses `-t upload` (see [Production hardening](/dev/production-hardening/)). The [padlock on the unlocked screen](/guide/lock-and-pin/#what-the-padlock-tells) shows which kind of firmware a badge runs.

## Prerequisites

The build pulls in git submodules (the WAMR runtime and other vendored components). Initialize them first:

```bash
git submodule update --init --recursive
```

`tools/pio_submodules.py` runs the same command before a build for every submodule that is still empty. During the CMake configure step the root `CMakeLists.txt` applies the patches in `patches/` to the CalEPD, Adafruit-GFX and WAMR submodules. A patch whose reverse applies counts as applied. A patch that applies neither way stops the configure step and leaves the submodule unchanged.

A changed patch does not apply to a submodule that still carries its older version. The configure error then names the submodule and the command that restores its checked-out state, for example:

```bash
git -C components/CalEPD checkout -- . && git -C components/CalEPD clean -fd
```

The command discards every local change in that submodule, so it is never run automatically. The next build applies all patches again.

The `pio` binary is not on `PATH` in the standard setup; use its full path under the PlatformIO virtualenv.

## Build and flash commands

```bash
# Build firmware
~/.platformio/penv/bin/pio run

# Build and flash
~/.platformio/penv/bin/pio run -t upload

# Monitor serial output (115200 baud)
~/.platformio/penv/bin/pio device monitor
```

The serial monitor speed is 115200 baud, configured as `monitor_speed` in `platformio.ini`.

:::caution[Flash sparingly]
Each flash cycle stresses the chip and is time-consuming. Review changes carefully before flashing instead of relying on trial and error.
:::

### Whether a manual reset is needed after upload

Whether the chip needs a manual reset after `pio run -t upload` depends on how download mode was entered:

- Via the serial `BOOTLOADER` command (send `AUTH <pin>` then `BOOTLOADER` over the CDC port, press <kbd>Y</kbd> on the badge; `cdc_badge_agent` does not ask): no reset needed. After each esptool operation the chip auto-reboots into the new firmware and re-enumerates as `BadgeV1`.
- Via manual flash mode (hold BOOT and press RESET): the chip stays in the ROM bootloader after upload, so you must press RESET manually to boot the firmware.

Wait a few seconds for re-enumeration as `BadgeV1` before running host-side checks.

## Environment configuration

Key settings from `platformio.ini`:

| Setting | Value |
| --- | --- |
| `platform` | `espressif32` |
| `framework` | `espidf` |
| `board` | `cdc-badge-usb` |
| `board_build.flash_size` | 16 MB |
| `board_build.psram` | enabled |
| `board_build.partitions` | `partitions.csv` |
| C++ standard | `-std=gnu++17` (c++2b/c++23 explicitly unflagged) |

Three pre-build scripts run before compilation: a Python dependency installer, a submodule fetcher, and a component manager (`tools/pio_python_deps.py`, `tools/pio_submodules.py`, `tools/pio_component_manager.py`). Two post scripts follow. `tools/pio_sort_libs.py` links the component archives in path order, so every CMake configure run yields the same link line. `tools/pio_ext_bss_guard.py` checks every object file after the firmware link and fails the build when one holds an initializer in `.ext_ram.bss` (see the UI framework page). All three environments run both: `cdc_badge_agent` inherits the scripts of `cdc_badge_usb`, and `cdc_badge_release` lists them after its release guard. The CI pipelines (GitHub, Forgejo, GitLab) build with `pio run`, so they run the check too. The project has no `idf.py` build path.

`APP_VERSION` in `build_flags` is the firmware version. A CI run for a tag `vX.Y.Z` fails unless `APP_VERSION` is `X.Y.Z`.

## ESP-IDF configuration

`sdkconfig.cdc_badge_usb` is the only ESP-IDF configuration source. It holds every option of the build; the project has no `sdkconfig.defaults`. The `cdc_badge_agent` environment uses the same file, and `cdc_badge_release` layers `sdkconfig.release` on top of it. To change an option, run `pio run -t menuconfig` (or edit the file), build once, and commit the rewritten file. A build must leave every tracked file unchanged: CI runs `git diff --exit-code` after the build.

Internal RAM is the scarce resource of the badge. The FreeRTOS functions and the interrupt handlers of the I2C, RMT, GPTimer, MCPWM and SPI slave drivers therefore run from flash (`CONFIG_FREERTOS_IN_IRAM` and the `*_ISR_HANDLER_IN_IRAM` options are off). `CONFIG_BT_NIMBLE_SMP_REMOVE_BOND_ON_PAIR_FAIL_AS_CENTRAL` is off, so a failed pairing attempt never deletes a stored bond. `CONFIG_MBEDTLS_THREADING_C` must stay on: the PSA key store is shared by all tasks.

## Pinned dependencies

Every build input has an exact version:

- `platformio.ini` pins the platform (`espressif32@9.0.0`) and the framework (`framework-espidf @ 4.60101.0`, ESP-IDF 6.1.1).
- The `idf_component.yml` manifests name exact ESP Component Registry versions. `dependencies.lock` is tracked and records every resolved component, including indirect ones such as `espressif/zlib`, with its `component_hash`.
- `tools/pio_python_deps.py` installs an exact `intelhex` version; the CI pipelines install an exact PlatformIO Core version.
- The GitHub and Forgejo workflows pin every action to a full commit hash (the release tag stands in a comment next to it). Tool downloads (Doxygen) are checked against a SHA-256 in the workflow, the GitLab release job uses an exact image tag.

To update a component, change its version in the manifest, build once, and commit the manifest together with the rewritten `dependencies.lock`. CI fails when a build changes `dependencies.lock` or any other tracked file.

`sdkconfig.cdc_badge_usb` sets `CONFIG_APP_REPRODUCIBLE_BUILD`, so the app and bootloader descriptors carry no build date and the debug info no host paths. CI sets `SOURCE_DATE_EPOCH` to the commit time, which fixes `__DATE__` and `__TIME__`. Two builds of the same commit with the same `SOURCE_DATE_EPOCH` in the same project path produce the same images.

## Releases and the web flasher

A tag `vX.Y.Z` builds once, after the host tests pass. The release carries the bootloader, partition table, app, the app ELF (`cdc-badge-firmware-<tag>.elf`, needed to analyse a core dump of that release with `tools/coredump.py --elf`) and `SHA256SUMS` over all of them. The Pages deployment does not build firmware: it downloads the files of the release, checks them against `SHA256SUMS`, serves them in the web flasher and fails when a served file differs from the release file. The UI language files the flasher's "Install languages" section offers, and their list `languages.json`, come from `assets/i18n` of the tag checkout (`tools/build_lang_catalog.py`, which runs the `i18n_check.py` checks first). The language catalog of the badge's language download is published per release under `i18n/<version>/` (`catalog.json` plus the `lang_<code>.json` files): `tools/publish_lang_catalogs.py` builds it from every release tag whose firmware has the language download, so the Pages checkout fetches the full history with tags. A manual Pages run takes the release tag as input. The build workflow token can only read the repository; write access is limited to the job that publishes the release. GitLab keeps the artifacts of tag builds without expiry, because the release links point at them.

## UART0 console

UART0 (GPIO43 TX, GPIO44 RX) is on the J3 header. By default it stays silent: `sdkconfig.cdc_badge_usb` selects `CONFIG_ESP_CONSOLE_NONE`, so the second-stage bootloader, ESP-IDF, panic messages and the serial shell write nothing to UART0 and read nothing from it. Only the ROM boot messages of the chip remain; turning those off would need the irreversible `UART_PRINT_CONTROL` eFuse. Logs and the shell stay on USB CDC.

To use UART0 on a development board, select `CONFIG_ESP_CONSOLE_UART_DEFAULT=y` in `sdkconfig.cdc_badge_usb` (`pio run -t menuconfig`: Component config, ESP System Settings, Channel for console output, "Default: UART0"). The `cdc_badge_agent` environment shares this file. UART0 then shows the boot output and log lines of every level without `AUTH`, mirrors the echo and output of the USB console, and its input counts as USB input, inside the USB session. Never hand out a badge with this setting: anyone at the header reads every console reply and types into the USB session.

## USB start

The badge prepares the USB PHY and descriptors in boot stage 1 but starts the TinyUSB stack only at the end of the boot, after the persisted USB service switches (`usbsvc`) are applied and every module has registered its interfaces. The host sees one enumeration per boot, with the final interface set, and the serial port appears right before the shell runs. Warnings and errors logged before that are kept in the error log (`ERROR_LOG`, `DBG LOG` in the agent build). The `cdc_badge_usb`, `cdc_badge_agent` and `cdc_badge_release` builds all work this way.

`CONFIG_USB_EARLY_DEBUG` (menu "CDC Badge USB") starts the stack in stage 1 instead, so a terminal sees the warnings and errors of the boot live; lines below `WARN` stay hidden until a login, which the shell accepts only after the boot. The badge then enumerates first with the serial console and the default interface set, and re-enumerates for every service switch and module interface that changes the descriptor and once more at the end of the boot. Use it only on a development board; for the complete boot output use the [UART0 console](#uart0-console).

## Compile-time feature flags

`components/cdc_core/include/cdc_core/feature_flags.h` holds `#ifndef`-guarded
compile-time toggles; any of them can be overridden with a `-D` compile
definition without editing the header. The display refresh policy is tuned
there (see [ADR-0014](/dev/adr/0014-epaper-refresh-escalation/)):

| Flag | Default | Meaning |
| --- | --- | --- |
| `FEATURE_EPD_MAX_PARTIALS_BEFORE_FAST` | 50 | Consecutive partial refreshes before the next one is promoted to FAST |
| `FEATURE_EPD_MAX_FASTS_BEFORE_FULL` | 10 | FAST refreshes before the next one is promoted to FULL |
| `FEATURE_EPD_SETTLE_AFTER_REFRESHES` | 12 | PARTIAL or FAST refreshes since the last FULL after which revealing the lock screen uses FULL |
| `FEATURE_EPD_FAST_REFRESH` | 1 | Enable the hardware FAST waveform; 0 maps FAST requests to FULL |
| `FEATURE_EPD_LONGPRESS_FULL_REFRESH` | 1 | Long-press key 5 triggers a manual FULL refresh |

## The MODULES list and generated registration

Feature modules are listed in the `MODULES` list in `main/CMakeLists.txt`, and each one has its factory default in `MODULE_DEFAULT_MAP` in `main/module_defaults.h`.

```cmake
set(MODULES
    mod_2fa
    mod_fido2
    mod_password
    mod_gpg
    mod_piv
    mod_hsmauth
    mod_sao
    mod_rtc
    mod_vcard
    mod_ble_serial
    mod_nvsedit
    mod_blehid
    mod_usbhid
    mod_otphid
    mod_vfat
    mod_browser
    mod_msc
)
```

That list does three things during the CMake configure step:

1. Each name is added to the `main` component's `REQUIRES`, so the module component is linked in.
2. CMake generates `modules_init.gen.h` in the build directory. For every entry it emits an `extern "C" void <name>_register();` declaration and a call inside a generated `modules_register_all()` function.
3. The generated header also holds a `static_assert` per entry that `MODULE_DEFAULT_MAP` lists it, and one that the map has no other entries. A module missing from the map, or a map entry without a module, fails the build.

`main.cpp` includes the generated header and calls `modules_register_all()` at boot, followed by `ModuleRegistry::instance().runAllInitializers()`, then rebuilds the UI menus with `ui_on_modules_ready()`. There are no manual includes per module.

### Adding a module

1. Create the component under `components/mod_<name>/` with its own `CMakeLists.txt`.
2. Export `extern "C" void mod_<name>_register(void);`.
3. Add `mod_<name>` to the MODULES list in `main/CMakeLists.txt`.
4. Add `X("mod_<name>", <true|false>)` to `MODULE_DEFAULT_MAP` in `main/module_defaults.h`.

Deleting a module's folder and removing its line from the MODULES list and from `MODULE_DEFAULT_MAP` is enough to remove it cleanly, because the core never references modules directly. See [Architecture](/dev/architecture/) for the isolation rules and the `IModule` lifecycle.

## Flash and partition layout

The flash layout comes from `partitions.csv`. On the ESP32-S3 the bootloader lives at offset `0x0` and the partition table at `0x8000`; the partitions below start after that.

| Name | Type | SubType | Offset | Size |
| --- | --- | --- | --- | --- |
| `nvs` | data | nvs | `0x9000` | `0x47000` |
| `app0` | app | factory | `0x50000` | `0x920000` (about 9.1 MB) |
| `keystore` | data | nvs | `0x970000` | `0x80000` (512 KB) |
| `vfat` | data | fat | `0x9F0000` | `0x600000` (6 MB) |
| `coredump` | data | coredump | `0xFF0000` | `0x10000` (64 KB) |

The `vfat` FAT partition is mounted at `/vfat`. Installed WASM plugins and the runtime i18n overlay files live under the `system/` subfolder (`/vfat/system/<id>.wasm`, `/vfat/system/i18n/lang_<code>.json`); the partition root is the user file area. The `coredump` partition stores crash dumps for offline analysis.

NVS holds offset and size of the volume that was set up (namespace `boot_profile`, key `vfat_place`). Without this mark, or with another place in it, the firmware erases and formats `vfat` once; with it a failed mount never formats ([ADR-0035](/dev/adr/0035-file-volume-place/)). The place in the table of firmware 0.9.4, 2 MB at `0xDF0000`, needs no mark. A change of offset or size in `partitions.csv` therefore empties the volume of every badge.

The `keystore` partition is a second NVS partition, used only through `cdc_core/KeyStore.h`. Secret records are sealed with AES-256-GCM under a key derived from the device secret in R-Memory slot 0, so they exist only after the first badge PIN is set and are unreadable without the chip. Certificates are stored as they are. The firmware formats the partition once, before its first use, and records that in the main NVS (namespace `keystore`, key `formatted`). An init error later never formats it: the key store stays off and the rest of the badge works. The same holds for a badge whose partition table lacks the partition. The full wipe erases it.

The main `nvs` partition holds the PIN record, which is written before every PIN comparison. Code that stores data growing with use there writes through `cdc_core/NvsSpace.h`, which leaves 252 entries free and reports `ESP_ERR_NVS_NOT_ENOUGH_SPACE`. A value that needs no more entries than the one it replaces may pass through this reserve. A badge that boots without the reserve gives back the space of the secure-element index cache (`cdc_core/TropicStorage.h`), which then lives in PSRAM and is read from the chip at every boot until there is room again.

## Memory model

Internal SRAM on this build is the bottleneck; PSRAM is the default allocation pool. PSRAM is configured as octal mode at 80 MHz, with BSS allowed in external memory (`sdkconfig.cdc_badge_usb`):

```ini
CONFIG_SPIRAM=y
CONFIG_SPIRAM_MODE_OCT=y
CONFIG_SPIRAM_SPEED_80M=y
CONFIG_SPIRAM_USE_MALLOC=y
CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y
```

Wi-Fi uses Espressif's minimum memory rank for the ESP32-S3 with PSRAM: 4 static RX and 4 static TX buffers (both DMA buffers in internal RAM, about 1.6 KB each, held from `esp_wifi_init()` to `esp_wifi_deinit()`) and the Wi-Fi library code in flash (`CONFIG_ESP_WIFI_IRAM_OPT` and `CONFIG_ESP_WIFI_RX_IRAM_OPT` off). Throughput is lower than with the defaults; the badge needs none of it. CPU power-down in light sleep (`CONFIG_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP`, `sleep_cpu_configure()`) is on; its retention buffers take about 13.5 KB of internal RAM, which leaves about 34 KB internal and 27 KB DMA-capable RAM free with Wi-Fi, Bluetooth and a plugin sync running.

Guidelines for new code:

- Reserve internal RAM for task stacks, ISR-touched data, BLE/WiFi-internal buffers, and small static state. Everything else goes to PSRAM.
- Large static buffers use the `EXT_RAM_BSS_ATTR` attribute so they land in PSRAM rather than internal BSS.
- Runtime allocations larger than a few kilobytes use PSRAM. `cdc::core::psramAlloc<T>(count)` (in `cdc_core/Raii.h`) wraps `heap_caps_malloc(..., MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)` and returns a `PsramUniquePtr<T>` that frees through the caps allocator on destruction.
