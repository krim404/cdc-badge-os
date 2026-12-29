# CDC Badge OS

Modular firmware for the CDC Badge v1.0/v1.1 hardware security key, built around a
TROPIC01 secure element, on an ESP32-S3 with an e-paper display and a 12-button keypad.
Firmware 0.9.5, plugin host API level 0.9.

![CDC Badge Demo](docs/demo.jpg)

> ## ⚠️ Beta - data loss on flash
>
> This firmware is **pre-1.0 beta**. A flash can wipe all stored data on the
> badge: FIDO2/U2F credentials, TOTP seeds, password-vault entries, GPG and PIV
> keys and the badge PIN. The first boot runs a full wipe on a fresh badge,
> after a build-profile change, when the firmware expects a newer data format
> than the one stored (installing 0.9 over an earlier version is such a case),
> and after the web flasher's **Erase device** option.
>
> **Treat the badge as a working copy, not the authoritative store.** Keep an
> independent backup of anything you cannot afford to lose (FIDO2 recovery
> codes, password-manager export, GPG private subkeys, TOTP seeds) somewhere
> off-badge.

## Features

- **FIDO2 / WebAuthn** passkeys and U2F, with the `hmac-secret` extension (WebAuthn PRF).
- **OpenPGP smartcard** over USB CCID for `gpg` and `ssh`, with a per-key touch policy (UIF), one certificate per key and key attestation.
- **PIV** for `ykman piv`, `yubico-piv-tool`, age and SOPS: all 24 key slots, RSA 1024 to 4096, P-256, P-384, Ed25519 and X25519, attestation and a per-key touch policy. The PIN is the badge PIN, or an own PIN with PUK.
- **ykman**: `info`, `config`, `fido`, `oath`, `openpgp`, `piv`, `hsmauth` and `sd` work over the smart card interface, also inside a secure channel (SCP03, SCP11). See [Using ykman](https://krim404.github.io/cdc-badge-os/guide/ykman/).
- **OATH** (TOTP/HOTP) on the badge and for `ykman oath` and authenticator apps, plus OTP challenge-response and the two slots of `ykman otp`.
- **Password vault** with auto-type over USB or as a Bluetooth keyboard.
- **Alarms**: 64 alarms shared by you and all plugins, frontlight blink, 5-minute snooze; a ringing alarm stops by itself after 5 minutes.
- **Bluetooth LE**: badge-to-badge message transfer, vCard exchange, beacon, BLE keyboard.
- **WASM plugins** in a sandboxed runtime, installed without reflashing.
- **Languages**: English, German, French, Italian, Spanish and Polish, with keyboard maps for typing into computers.
- **Accessibility**: speech output that describes every screen as text for a screen reader on a computer or phone (USB, BLE or typed as keyboard input), with codes and passwords spelled, and lists operated by entry number.
- **Power saving**: light sleep, deep sleep and ship mode; a critical battery puts the badge into deep sleep, an empty one into ship mode.

### Lock and PIN

- The badge PIN has 4 to 8 digits. There is **no default PIN**.
- After a correct PIN the unlocked screen shows the time left until the automatic lock (5 minutes without a key press).
- USB services with a PIN or credential of their own keep working while the badge is locked: OpenPGP and PIV after their PIN VERIFY, YubiHSM Auth with the password of a credential, FIDO2 after the key press on the badge, OATH with an access key. Services without one are refused with `6985` and a message on the badge.
- Critical operations (private-key use, key creation and deletion, PIN checks that fail, resets, refusals by the lock) always show a short message on the badge.
- **Keep USB unlocked** (hold <kbd>Y</kbd> in the PIN entry while a computer is connected) keeps the USB applets unlocked across the automatic lock.

## First start

A new badge, and every badge after a full wipe, has no PIN. The lock screen reads
`Any key: set PIN`:

1. Press any key except <kbd>3</kbd> to open **Set PIN**.
2. Type a PIN of 4 to 8 digits and press <kbd>Y</kbd>.
3. Type it again and press <kbd>Y</kbd>.

The badge stores the PIN and opens the unlocked screen. On a badge running the agent
debug build, `BADGE_PIN=<pin> python tools/ondevice/agent.py setup-pin` does the same
over USB.

## Flashing

The [web flasher](https://krim404.github.io/cdc-badge-os/flasher/) (Chrome or Edge,
data-capable USB cable) serves the latest release. On a badge that runs CDC Badge OS, type the
badge PIN on the page and press <kbd>Y</kbd> on the badge; the page switches it to download mode.
On a new or broken badge hold **FLASH**, tap **RESET**, release **FLASH**.

- **Install firmware** writes bootloader, partition table and firmware, on a fresh badge
  and for every upgrade. It offers an **Erase device** checkbox, unticked by default:
  unticked keeps your data, ticked erases all keys, PINs, settings, plugins and files.
- An upgrade needs the partition table as well as the firmware. The web flasher and
  `tools/flash_firmware.py` write both. With the firmware file alone the badge keeps its data, but
  the key store stays off and the file volume stays at 2 MB (see [Partition table](https://krim404.github.io/cdc-badge-os/start/first-flash/#the-partition-table-belongs-to-the-update)).
- An upgrade from 0.9.4 empties the volume for plugins, languages and files, because it grows from
  2 MB to 6 MB. [Copy your files and note your plugins first](https://krim404.github.io/cdc-badge-os/start/first-flash/#before-an-update-from-094-copy-your-files).
- On a fresh or erased badge the first boot runs the full wipe. Wait for it, then set the PIN.
- **Install languages** writes the shipped language files to a running badge over the
  serial shell, with the badge PIN, and changes nothing else. Run it after that first
  boot; English and German work without it.

`tools/flash_firmware.py` flashes release binaries with `esptool` instead.

The TROPIC01 should run application firmware 2.2.0 or newer. With older firmware the
badge keeps the chip awake in sleep and shows `update recommended` after every power-on.
The chip firmware is updated with the separate updater from
[krim404/cdc-badge-updater](https://github.com/krim404/cdc-badge-updater), never by this
firmware.

## Documentation

The full documentation (flashing, first boot, a feature-by-feature user guide, the
security background, plugin and power-user guides, and the developer and protocol
reference) lives on the documentation site:

### **https://krim404.github.io/cdc-badge-os/**

The site is generated from [`website/`](website/) with Astro Starlight and is
deployed to Codeberg, GitHub and GitLab Pages.

## Quick links

| | |
|--|--|
| Web flasher (serves the files of the latest release) | <https://krim404.github.io/cdc-badge-os/flasher/> |
| Plugin SDK, examples and web installer | <https://github.com/krim404/cdc-badge-plugins> |
| TROPIC01 firmware updater | <https://github.com/krim404/cdc-badge-updater> |
| Hardware (schematics and PCB) | <https://github.com/riatlabs/cdc-badge> |

## Build from source

Requires [PlatformIO](https://platformio.org/) with the ESP-IDF framework.

```bash
git submodule update --init --recursive
~/.platformio/penv/bin/pio run -e cdc_badge_usb            # build
~/.platformio/penv/bin/pio run -e cdc_badge_usb -t upload  # flash
~/.platformio/penv/bin/pio device monitor                  # serial monitor (115200 baud)
~/.platformio/penv/bin/pio test -e native                  # host unit tests
python -m pytest tools/tests                               # tool tests
```

| Environment | Purpose |
|-------------|---------|
| `cdc_badge_usb` | The firmware (default). |
| `cdc_badge_agent` | Development boards only: adds the agent debug interface (`DBG` serial command). Never flash it on a conference badge. |
| `native` | Host unit tests under `test/host`. |
| `cdc_badge_release` | Production lockdown for `tools/provision.py` only. Its bootloader burns secure-boot and flash-encryption eFuses, which cannot be undone. It refuses to build without `CDC_PROVISION_EXPERIMENTAL=1` and always refuses `-t upload`. Do not use it on a development badge. |

See the build guide on the documentation site for the partition layout, compile-time
flags and the module system.

## License

GNU General Public License v3.0 - see [LICENSE.md](LICENSE.md).

The OpenPGP applet and the CCID layer are based on pico-openpgp and stay under the GNU
Affero General Public License v3.0: `components/mod_gpg/src/openpgp/openpgp.cpp`,
`components/mod_gpg/include/mod_gpg/openpgp/openpgp.h`, `components/cdc_scard/src/apdu.cpp`,
`components/cdc_scard/src/ccid.cpp`, `components/cdc_scard/include/cdc_scard/apdu.h` and
`components/cdc_scard/include/cdc_scard/ccid.h`. Section 13 of the GPLv3 permits combining
them with the GPLv3 code: the GPLv3 applies to the rest of the firmware, and the network
interaction requirements of AGPLv3 section 13 apply to the combination as such. Third-party code is
listed on the [Third-party licenses](https://krim404.github.io/cdc-badge-os/dev/third-party-licenses/)
page.

---

## Disclaimer

*Co-developed with [Claude Code](https://claude.ai/code) by Anthropic.*

This repository is a **proof-of-concept / demonstrator**. It may contain **serious bugs**, incomplete edge-case handling, and other "sharp edges". Do **not** use it as-is for production or security-critical deployments.

While I'm experienced with cryptography and encryption concepts, this is my first project implemented directly on the ESP32. For ESP-IDF/embedded best practices I relied heavily on external guidance and reviews. As a result, you may still find non-idiomatic ESP32 code, suboptimal design patterns, duplication, or refactoring debt.

The intent is to clean this up before the first major release (v1.0.0), once I have more routine in ESP32 development and can consolidate patterns, structure, and implementation details specific for this device.
