# Security policy

## Reporting a vulnerability

Please report vulnerabilities privately through GitHub:
**[Report a vulnerability](https://github.com/krim404/cdc-badge-os/security/advisories/new)**
(tab **Security**, then **Report a vulnerability**).

Do not open a public issue, pull request or discussion for a vulnerability that is
not fixed yet.

Helpful in a report:

- the firmware version and `Profile:` line (serial command `VERSION`), or the commit;
- the interface: USB (FIDO2, smartcard, serial console, storage), Bluetooth, Wi-Fi,
  plugins, keypad, web flasher or tools;
- what the attacker needs: physical access, radio range, a connected computer, the
  badge PIN, an installed plugin, a locked or unlocked badge;
- the steps or a proof of concept, and what an attacker gains.

Never send real secrets: no PINs, private keys, 2FA seeds, or flash and core dumps of
a badge you use. Reproduce the problem on a badge with test data.

## What happens next

This is a spare-time project without guaranteed response times. The report is discussed
in the private advisory. Once a fix is released, the advisory is published and credits
you, unless you prefer not to be named. Please keep the details private until then.

## Supported versions

| Version | Security fixes |
| --- | --- |
| [Latest release](https://github.com/krim404/cdc-badge-os/releases/latest) | Yes |
| Older releases | No, please update |

The firmware is a pre-1.0 beta. An update can wipe the badge, so keep a backup and read
the release notes first.

## Scope

In scope is everything in this repository: the firmware, the plugin sandbox and host
API, the web flasher and the scripts in `tools/`. Examples:

- reading or using keys, passwords, 2FA codes or PINs without the required PIN,
  confirmation or touch;
- bypassing the lock, the PIN retry limits or the duress wipe;
- a plugin that escapes the sandbox or uses a permission it was not granted;
- code execution, memory corruption or a persistent denial of service from USB,
  Bluetooth, Wi-Fi or a downloaded file;
- Bluetooth pairing or badge-to-badge transfer without the user's consent.

Report flaws in third-party code (ESP-IDF, libtropic, WAMR, TinyUSB, CalEPD and others)
to that project. If this firmware is exposed to such a flaw, report it here as well.

### Known limits

These are documented and need no report, unless you find a way around a protection the
documentation promises:

- The shipped build uses neither secure boot nor flash encryption. Whoever holds the
  badge can read its flash and replace its firmware over USB.
- Some secrets are stored as data instead of non-exportable keys in the secure element.
- The agent debug build (`cdc_badge_agent`) can be controlled over USB by design. It is
  for development only.

Details: [Security overview](https://krim404.github.io/cdc-badge-os/security/overview/)
and [Beta status & caveats](https://krim404.github.io/cdc-badge-os/security/caveats/).
