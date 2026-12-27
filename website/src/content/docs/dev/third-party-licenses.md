---
title: Third-party licenses
description: Open-source code built into the firmware, the web flasher and the plugins, with versions and licenses.
---

CDC Badge OS is licensed under the GNU GPL v3 (`LICENSE.md`). The firmware binary, the web
flasher and the plugins contain the third-party code listed below. Every license is reproduced in
full in the file named in the last column; the firmware sources pin each version (git submodule
commit, `dependencies.lock`, `platformio.ini`).

## Firmware

| Component | Version | License | Where | License text |
|---|---|---|---|---|
| ESP-IDF | 6.1.1 (`framework-espidf @ 4.60101.0`) | Apache-2.0 | PlatformIO package | `LICENSE` of the framework |
| FreeRTOS kernel (in ESP-IDF) | V10.5.1 | MIT | ESP-IDF `components/freertos` | `FreeRTOS-Kernel/LICENSE.md` |
| Mbed TLS with TF-PSA-Crypto (in ESP-IDF) | 4.1.1, 1.1.1 | Apache-2.0 OR GPL-2.0-or-later, used under Apache-2.0 | ESP-IDF `components/mbedtls` | `mbedtls/LICENSE` |
| Apache NimBLE (in ESP-IDF) | ESP-IDF 6.1.1 | Apache-2.0 | ESP-IDF `components/bt/host/nimble` | `nimble/LICENSE` |
| Wi-Fi, PHY and Bluetooth controller libraries (in ESP-IDF) | ESP-IDF 6.1.1 | Apache-2.0 | ESP-IDF `components/esp_wifi`, `esp_phy`, `bt/controller` | `LICENSE` next to each library |
| lwIP (in ESP-IDF) | ESP-IDF 6.1.1 | BSD-3-Clause | ESP-IDF `components/lwip` | `lwip/COPYING` |
| FatFs (in ESP-IDF) | R0.16 | FatFs license (BSD-style, one condition) | ESP-IDF `components/fatfs` | header of `src/ff.c` |
| newlib (in ESP-IDF) | ESP-IDF 6.1.1 | several BSD-style licenses | ESP-IDF `components/newlib` | `COPYING.NEWLIB` |
| WebAssembly Micro Runtime (WAMR) | 2.4.6 | Apache-2.0 with LLVM exception | submodule `components/wamr_runtime/wasm-micro-runtime` | `LICENSE` |
| libtropic (TROPIC01 SDK) | v4.2.0 | Clear BSD | submodule `third_party/libtropic` | `LICENSE.md` |
| CalEPD (e-paper driver) | `ba865e8` | Apache-2.0 | submodule `components/CalEPD` | `LICENSE` |
| Adafruit GFX Library (ESP-IDF port) | `543bce4` | BSD-2-Clause | submodule `components/Adafruit-GFX` | `license.txt` |
| GNU FreeFont FreeMonoBold, as bitmap fonts in `components/Adafruit-GFX/Fonts/` and `components/cdc_views/include/cdc_views/fonts/` | as converted by Adafruit GFX | GPL-3.0-or-later with font exception | font headers | <https://www.gnu.org/software/freefont/license.html> |
| pico-openpgp, basis of the OpenPGP applet and the CCID layer | 2022 | AGPL-3.0 | `components/mod_gpg/src/openpgp`, `components/cdc_scard` | file headers name the origin |
| libjpeg (Independent JPEG Group) | 10 | IJG license | `components/libjpeg` | `components/libjpeg/README` ("LEGAL ISSUES") |
| `espressif/libpng` | 1.6.59~1 | PNG Reference Library License version 2 | ESP Component Registry | `LICENSE` of the component |
| `espressif/zlib` | 1.4.0 | Zlib | ESP Component Registry | `LICENSE` of the component |
| `espressif/libsodium` | 1.0.22~1 (libsodium 1.0.22) | ISC | ESP Component Registry | `LICENSE` of the component |
| `espressif/tinyusb` | 0.21.0~6 | MIT | ESP Component Registry | `LICENSE` of the component |
| `espressif/led_strip` | 3.1.1 | Apache-2.0 | ESP Component Registry | `LICENSE` of the component |
| `espressif/cjson` | 1.7.19~2 | MIT | ESP Component Registry | `LICENSE` of the component |
| `espressif/qrcode` | 0.2.0 | Apache-2.0 | ESP Component Registry | `LICENSE` of the component |

The build downloads the registry components into `managed_components/`; their versions and hashes
are in `dependencies.lock`.

### pico-openpgp (AGPL-3.0)

These files are based on pico-openpgp and stay under the GNU Affero General Public License v3.0:

- `components/mod_gpg/src/openpgp/openpgp.cpp`
- `components/mod_gpg/include/mod_gpg/openpgp/openpgp.h`
- `components/cdc_scard/src/apdu.cpp`, `components/cdc_scard/src/ccid.cpp`
- `components/cdc_scard/include/cdc_scard/apdu.h`, `components/cdc_scard/include/cdc_scard/ccid.h`

Section 13 of the GPLv3 permits combining them with the GPLv3 code of the firmware into one work.
The GPLv3 applies to the rest of the firmware, and the network interaction requirements of section 13
of the AGPLv3 apply to the combination as such.

### libjpeg

Baseline and progressive JPEG decoding use the Independent JPEG Group's libjpeg (version 10),
vendored under `components/libjpeg/`. This software is based in part on the work of the Independent
JPEG Group. The IJG license permits use for any purpose provided that `README` is distributed with
the source.

Project additions, kept separate from the pristine upstream sources:

- `jconfig.h` - build configuration for the ESP toolchain.
- `jmem_psram.c` - the system-dependent memory manager, allocating from PSRAM (replaces the upstream
  `jmemnobs.c`, which is left unmodified).
- `CMakeLists.txt` - ESP-IDF component build.

## Keyboard layout data

`tools/xkb/` holds unmodified files of xkeyboard-config 2.49 (`symbols/de`, `es`, `fr`, `it`,
`latin`, `pc`, `pl`; MIT-style licenses, `tools/xkb/COPYING`) and `keysymdef.h` of xorgproto
2026.1 (license in the file). `tools/kbd_maps.py` builds the keyboard maps `assets/i18n/kbd_*.json`
from them; the German map is compiled into the firmware.

## Web flasher

`web-flasher/vendor/esp-web-tools-10.5.2/` is the built `esp-web-tools` 10.5.2 (Apache-2.0, license
in that folder). The bundle contains its dependencies `esptool-js` (Apache-2.0), `@material/web`
(Apache-2.0), `@improv-wifi/serial-sdk` (Apache-2.0), `lit` (BSD-3-Clause) and `tslib` (0BSD).

## Plugins

The plugin repository lists the Rust crates compiled into the published `.wasm` files, with
versions from its `Cargo.lock`, in its
[README](https://github.com/krim404/cdc-badge-plugins#third-party-licenses).
