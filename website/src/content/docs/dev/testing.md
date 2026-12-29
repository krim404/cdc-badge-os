---
title: Testing
description: Host unit tests in CI and the on-device harness that verifies the shipped firmware on a real badge.
sidebar:
  order: 5
---

CDC Badge OS has two kinds of tests: host-side unit tests that run in CI, and on-device tests that
verify the shipped firmware on a real badge.

## Host unit tests (CI)

Portable, hardware-independent logic is tested on the build machine with the PlatformIO `native`
environment:

```bash
~/.platformio/penv/bin/pio test -e native
```

No badge is connected and no flash is performed. The tests live under `test/host/` (one folder per
test, Unity framework). Each test compiles the real firmware source and checks a lasting contract:
parsers and encoders (CBOR, CTAPHID, CCID, APDU, JSON, Markdown, vCard, CRCs), state machines (PIN
lockout, WiFi, keypad, message transfer), storage formats (key store, PIN record, credential
records) and security rules (secure element session, sanitizers of untrusted text, plugin ids and
links). The smart card applications (PIV, OpenPGP, OATH, OTP, FIDO, management) run against models of the
secure element and the flash and get the commands that `ykman` and `gpg` send. A one-off reproducer of a fixed bug
does not go into the tree. CI runs this stage before building the firmware.

Stand-ins for ESP-IDF, FreeRTOS or firmware headers a test cannot compile on the host live in that
test's own folder, which the native environment puts first on that test's include path. The
environment adds no stand-in folder to the include path of every test, so a test never builds
against another test's fake. Shared behaviour models (for example `fakes/PowerManagerModel.h`) sit
in `test/host/fakes/` and are included by relative path.

## Host tool tests (CI)

The host tools in `tools/` have their own tests under `tools/tests/` (pytest, no badge, no real
subprocesses or serial ports):

```bash
python -m pytest -q tools/tests
```

They need `pytest`; `pyserial` and `bleak` enable the tests of the serial and BLE tools (see
`tools/requirements.txt`), and `cmake` (on `PATH` or PlatformIO's `tool-cmake`) the test of
`patches/apply_patch.cmake`. `test_crypto_vectors.py` checks the crypto layer against known answers;
it compiles the library sources a firmware build installs (ESP-IDF in `PLATFORMIO_CORE_DIR`,
`managed_components`) and is skipped without them. CI therefore runs these tests after the firmware
build. It installs CMake 4.5.1, the version PlatformIO's `tool-cmake` runs the build with.

## On-device tests

On-device tests verify the **installed release as-is** on a real badge. The release is flashed once;
every test reaches its state at runtime (serial commands, power-cycle, factory-reset/duress, button
input). No test-only or alternate-profile firmware is flashed per test or per state.

Both categories below are **optional**: the harness is a developer/QA tool and is not part of CI.

The PIN-driving tools (`ondevice/run.py`, `fido2_largeblob.py`, `gpg_selftest.py`) take the badge PIN from the `BADGE_PIN` environment variable, else they ask for it; none of them falls back to a fixed PIN, so a run never spends a retry with a guessed one. Export `BADGE_PIN` once in the shell (for example with `read -rs BADGE_PIN; export BADGE_PIN`) and every command below uses it. `--pin` also works, but puts the PIN in the process list and the shell history.

List the catalog without a device:

```bash
~/.platformio/penv/bin/python tools/ondevice/run.py --list
```

### Automatic

Driven end-to-end over the USB-CDC serial console by `tools/ondevice/`, unattended and
self-cleaning:

```bash
~/.platformio/penv/bin/python tools/ondevice/run.py
~/.platformio/penv/bin/python tools/ondevice/run.py --mutating --slow
```

Before each test the runner checks the shell session with `PIN STATUS` and logs in again if a
previous test ended it (locking the badge ends every session). The default run is fast and leaves stored data alone. `--mutating` adds the tests that write user
data and restore it afterwards: PIN change, TOTP, password vault, vCard (only the lines from
`BEGIN:VCARD` to `END:VCARD` are written back), clock and NVS settings, GPG key generation, backup
round-trip, attestation-certificate import and GPG cross-signing. GPG key generation skips when a
key exists, the backup round-trip skips when `/backup.cdcbak` exists, and the attestation test ends
with `ATTEST CLEAR`, which also removes a certificate imported before the run. The automatic
catalog has no slow test; `--slow` selects the host-client catalog's `L-DEEPSLEEP`. The automatic catalog covers system
smoke, PIN change, the serial-AUTH retry countdown and its restore by the correct PIN (it never uses up the remote
counter: only a keypad PIN restores that), TOTP, the password vault, vCard storage and
`VCARD ADD` of a received card (with an invalid and an aborted paste), GPG key generate/export,
encrypted-backup round-trip, i18n overlay reload, time and NVS, the setting commands (`TZ`,
`TZ DST`, `BRIGHTNESS`, `AUTOSLEEP`, `USBSVC UNLOCK_LIMIT`, `USBHID UNICODE`, `BLEHID UNICODE`,
`BLEKBD LAYOUT`: read, set, read back, refuse bad input, restore), BLE and BEACON switches and name,
WiFi control, secure-element health, the read-only `GPG UIF` / PIV `TOUCH` policy listing and its
refusals, FIDO2 attestation-certificate import (with a key-mismatch rejection check), and GPG
cross-signing of a received key (with a fingerprint-mismatch rejection check and OpenPGP
packet-structure verification of the exported certification).

### Host clients

The host-client catalog drives the badge through the programs a user runs, without a person at
the badge: python-fido2 over USB HID, GnuPG, `ykman` and OpenSC `pkcs11-tool` over PC/SC, the serial shell and
`PLUGIN CMD`. A confirmation prompt on the badge is answered with `DBG KEY Y` and each test starts
from the unlocked main menu (rescue chord, then the PIN on the keypad), so the catalog needs the
[agent firmware](/dev/agent-debug/); without it the tests that need the badge UI are skipped.
Append it with `--clients`:

```bash
~/.platformio/penv/bin/python tools/ondevice/run.py --clients --mutating
```

| Test | Client | Checks |
|------|--------|--------|
| `L-GETINFO` | python-fido2 | getInfo: `FIDO_2_1`, AAGUID, `clientPin` set, `credMgmt`, `largeBlobs`, `largeBlobKey` |
| `L-FIDO2` | python-fido2 | discoverable credential with the badge PIN, three sign-ins with a rising signCount, largeBlob write and read, credential management lists and deletes it |
| `L-GPG-CARD` | gpg | `--card-status` names the badge reader and three keys matching `GPG EXPORT`; sign and verify, encrypt and decrypt with PW1 (generates a key first when none exists and resets GPG afterwards) |
| `L-YK-OATH` | ykman | add a TOTP account, compare its code with the host, replace, rename, delete; everything but adding the account waits for a confirmation on the badge, as does setting the first access key |
| `L-YK-OTP` | ykman | program an empty OTP slot with a challenge-response key, compare its answers with the host, confirm one with the touch flag; overwriting and deleting the slot wait for a confirmation on the badge |
| `L-YK-PIV` | ykman | `piv info` reports 5.7.4; a P-256 key generated in slot 9e with the factory management key exports unchanged (skipped while the management key is protected by the PIN) |
| `L-PKCS11` | pkcs11-tool | OpenSC lists the badge slot with a token and its objects |
| `L-SHELL` | serial | 70 read-only commands and rejected arguments (including `WIFI IP` / `WIFI SECURITY`, `BLE` / `BEACON`, `FAV`, `LANG`, `PLUGIN SHOP_*`, `GPG UIF` and the `HELP` listing) answer with the documented lines; destructive commands are sent only without their confirmation token |
| `L-HOTP-CR` | serial | HOTP codes and counters and a `CHALRESP` response equal RFC 4226 and HMAC-SHA1 computed on the host |
| `L-PLUGIN-CMD` | serial | reply lines, status line and handler error of `PLUGIN CMD` against `hello_world`, run from the unlocked main menu; after every call the shell session must still be logged in and the view stack unchanged |
| `L-WIFI` | serial | `WIFI CONNECT` with `BADGE_WIFI_SSID` / `BADGE_WIFI_PASS` and an address in `WIFI STATUS`; the network stays saved |
| `L-WIFI-CFG` | serial | `WIFI IP` and `WIFI SECURITY` of the saved network: read, change, read back, refuse bad input, restore; skipped without a saved network (run `L-WIFI` first) |
| `L-FAV` | serial | `FAV IDS/LIST/SET/ICON/MOVE/DEL` with each change visible in `FAV LIST` and the favorites of the unlocked screen, unknown actions and icons, a bad slot and an edge move refused; the slots are restored |
| `L-SHOP` | serial | `PLUGIN SHOP_SOURCE/SHOP_LIST/SHOP_INSTALL` over WiFi: consistent catalog, unknown id refused, install of a plugin that is not installed with progress and caps lines, its permission page shows the manifest texts; the plugin is deleted and WiFi restored |
| `L-LANG` | serial | `LANG INFO/SOURCE/CATALOG/DOWNLOAD/SET`: switch the UI to Italian (downloaded over WiFi when the badge lacks it), plugin permission-page texts fall back to English; language, language files, plugins and WiFi are restored |
| `L-DEEPSLEEP` | serial | `DBG DEEPSLEEP` refused outside the lock screen, then deep sleeps with a timer wake: each returns as a `DEEPSLEEP` boot with one BOOT event, no watchdog or lockdown event, a working shell and no new core dump |

Every test except `L-GETINFO`, `L-PKCS11`, `L-SHELL`, `L-PLUGIN-CMD` and `L-DEEPSLEEP` needs `--mutating`; `L-DEEPSLEEP` needs `--slow`. `L-FAV`, `L-SHOP`, `L-LANG` and `L-DEEPSLEEP` need the agent firmware. `L-SHOP` and the download path of `L-LANG` need `BADGE_WIFI_SSID` / `BADGE_WIFI_PASS`. `L-LANG` downloads Italian only when the badge lacks it, and that download needs a published language catalog, which exists only for tagged releases; without one the test fails in the catalog step unless the language file is already on the badge, in which case it switches to that file. `L-LANG` is skipped when Italian is the UI language already. `L-PLUGIN-CMD` is skipped until `hello_world` is installed and its permission page confirmed on the badge. The FIDO2 and
PIV PIN is the badge PIN (`BADGE_PIN`); the OpenPGP user PIN comes from `BADGE_PW1`, else the
default `123456` is tried once. No PIN, password or WiFi credential is printed. A missing host
program skips its tests. The tests stop the scdaemon of the default GnuPG home before they use
the card.

### Standalone automated drivers

These run fully unattended without the serial catalog, over their native interface:

```bash
# USB-HID FIDO2 authenticatorLargeBlobs (0x0C): read-only check, write/read round-trip with --mutating
~/.platformio/penv/bin/python tools/fido2_largeblob.py --mutating

# Software RSA self-test (generate/sign/verify/decrypt) for 2048/3072/4096-bit keys (agent debug build)
~/.platformio/penv/bin/python tools/gpg_selftest.py --bits all

# OpenPGP smartcard (CCID) functional test through stock gpg
# (PW1 from BADGE_PW1 or a prompt; BADGE_PW3 enables the cardholder-data test)
~/.platformio/penv/bin/python tools/gpg_card_test.py
```

`fido2_largeblob.py` checks that largeBlobs are advertised and readable; with `--mutating` it
obtains a `largeBlobWrite` pinUvAuth token, writes a large-blob array, reads it back through device
NVS, asserts a byte-exact round-trip and writes the original array back (also when interrupted; a
failed restore is a FAIL). `gpg_selftest.py` exercises the
OpenPGP RSA software keys over the `GPG RSA_SELFTEST` serial command, which only the agent debug
build (`cdc_badge_agent`) has. `gpg_card_test.py` drives the
badge as an OpenPGP card through stock GnuPG (card PINs supplied via loopback): enumeration,
public-key / SSH export, signing (PSO:CDS), decryption (PSO:DECIPHER), authentication (INTERNAL
AUTHENTICATE via the ssh-agent), and the admin cardholder-data path, which writes the previous
cardholder name back (a card without a name keeps the test name). The PINs reach gpg over a pipe,
never on a command line. It stops only the scdaemon of the default GnuPG home to release the card.
It pulls the card's full public key from the default keyring, so that key must be present there.

### Semi-automatic

These run last and need an operator: a button press / user-presence touch, a host CTAP2 or CCID
stack, a second badge, or a look at the display. Append them with `--semi`:

```bash
~/.platformio/penv/bin/python tools/ondevice/run.py --semi
```

The harness drives the serial-checkable parts and prompts the operator for the rest, then asks for a
pass/fail confirmation. The semi-automatic catalog covers FIDO2 register/assert, OpenPGP
sign/decrypt over CCID, BLE vCard transfer, cross-signature return over BLE, BLE HID keyboard, USB
keyboard / Yubico OTP, e-paper refresh, the lock-screen lockout countdown, the duress wipe, keypad
/ T9 input, and the plugin sandbox.

The duress-wipe test is destructive (it erases all keys and settings) and runs only with
`--mutating` plus an explicit on-screen confirmation. It arms a random duress PIN for the run and
disarms it (`PIN DURESS_CLEAR`) when the run ends before the wipe. The step-by-step procedures and pass
criteria of the semi-automatic tests are the operator prompts in `tools/ondevice/catalog_semi.py`.

### Selecting tests

Run exactly the tests you name (this ignores the `--mutating`/`--slow`/`--clients`/`--semi` gating):

```bash
~/.platformio/penv/bin/python tools/ondevice/run.py --only A-PWD,A-2FA
```

### Requirements

The harness needs `pyserial` (see `tools/requirements.txt`). The attestation and cross-signing tests
additionally need `cryptography`; `tools/fido2_largeblob.py` needs `fido2`; `tools/gpg_card_test.py`
needs GnuPG 2.2+. The host-client catalog needs `fido2`, GnuPG, `ykman` 5 and OpenSC for their
tests. The serial commands the harness uses are listed in the
[Serial command reference](/dev/proto/serial-commands/).
