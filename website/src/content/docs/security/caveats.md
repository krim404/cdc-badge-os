---
title: Beta status & caveats
description: The pre-1.0 beta reality, the no-migration policy, work-in-progress features, the DEBUG_MODE build flag, what a finder of the badge can read, and what the speech output sends.
sidebar:
  order: 6
---

CDC Badge OS is **pre-1.0 beta** firmware. The security model described in the
rest of this section is real and source-verified, but the project is explicit
that data on the badge is **not** authoritative and that some features are
unfinished. Read this page before you trust the badge with anything you cannot
re-create.

## Data loss on flash

Every flash can wipe all stored data on the badge: FIDO2/U2F credentials, TOTP
seeds, password-vault entries, GPG and PIV keys and the badge PIN. The project's own
guidance is blunt about it:

:::caution[Treat the badge as a working copy, not the authoritative store]
Keep an independent, off-badge backup of anything you cannot afford to lose:
FIDO2 recovery codes, a password-manager export, GPG private subkeys, TOTP
seeds. A flash, a breaking change, or a [duress wipe](/security/duress/) can
clear the device. Backup and restore is covered in the user guide.
:::

## No-migration policy

The project does **not** ship migration code. Because it is pre-1.0, every
release is allowed to be data-breaking:

- There are no version-detection or fallback paths that read an older on-device
  format.
- New on-device formats are introduced freely and old ones are deleted in the
  same change.
- When the on-device data layout changes incompatibly, the firmware **wipes and
  re-initialises** instead of converting.

This is enforced mechanically by two markers in NVS, checked at every boot:

- The **data level** is an integer, independent of the firmware version. Each
  firmware carries the minimum data level it reads, raised by one with every
  incompatible change of a stored format. A stored level that is absent or
  below that minimum triggers the full wipe once. A stored level at or above
  the minimum, as after a downgrade, is left alone. The older firmware then does
  not read every record, see
  [Moving back to firmware 0.9.4](/guide/ykman/#moving-back-to-firmware-094).
- The **build-profile byte** encodes the security-relevant build flags. A
  stored byte that is absent, malformed or different from the running build
  triggers the full wipe.

The full wipe erases the NVS partition, the key store partition, the FAT partition (plugins, language
overlays, user files, `backup.cdcbak`), the core-dump partition and every
TROPIC01 ECC and R-Memory slot before the device comes up, then stores both
markers. The [duress self-destruct](/security/duress/) runs the same full wipe on
the running badge and reboots afterwards.

:::note[The build-profile byte is a software guard, not anti-rollback]
The source describes the build-profile byte as the *beta-phase software guard*.
Bypass-resistant enforcement against an active attacker (Secure Boot v2 with
anti-rollback) is on the 1.0 roadmap, not in the current build.
:::

## System lockdown

The badge halts in a **system lockdown** when its secure element fails (alarm,
no response, or three failed attempts to set up a secure session), when its
NVS cannot be initialized, read or wiped at boot, or when a boot step the
stored data depends on fails: finishing a full wipe, or starting the
attestation-key or secure-element storage service (reason "Boot step failed",
the detail names the step). It shows a **SYSTEM LOCKED** screen with the
reason and a detail, then sleeps with no wake source: the buttons do nothing until a reset. The
lockdown stores reason and detail in NVS, so after the reset `VERSION` over
the serial console shows them as `Last lockdown:` and the boot logs them as a
warning (`ERROR_LOG`).

A power cycle (the **RESET** button, SW13) clears a lockdown whose cause has
gone away; an incomplete full wipe runs again from the start. A secure-element
alarm ("Secure element alarm") is the exception: the chip stays in alarm mode
until it loses power, and RESET restarts only the ESP32-S3, so the badge locks
down again at every boot. The screen then says so in the badge language:
unplug USB, then hold **PW ON** (SW12) for 12 seconds on battery, which makes
the charger cut all power, or disconnect the battery. Ship mode is not
reachable from this state, because the lockdown leaves no menu or serial
console running. Nothing is erased; the chip works again after the power
cycle. A false alarm around sleep is a known issue of secure-element
application firmware before 2.2.0, see
[Power saving in sleep](/guide/power-sleep/#power-saving-in-sleep). An NVS that cannot be initialized does not go away by itself, and
the firmware never erases it on its own: the stored data stays on the flash
until you decide what happens to it.

### Repairing an unreadable NVS by hand

Save the data first. Erasing is the last step and destroys everything on the
badge.

1. Put the badge into ROM download mode: hold **FLASH** (SW14), tap **RESET**
   (SW13), release **FLASH**. The display does not change.
2. Back up the NVS partition, then, if you can, the whole 16 MB flash, and keep
   both files:

   ```text
   esptool --chip esp32s3 read-flash 0x9000 0x47000 nvs-backup.bin
   esptool --chip esp32s3 read-flash 0x0 0x1000000 badge-flash-backup.bin
   ```

   A badge built with `cdc_badge_release` (`partitions.release.csv`) has a
   smaller NVS partition: `0x9000` with size `0x46000`. Its flash is encrypted,
   so the backup holds ciphertext that only this chip can use.
3. Only when the data is saved and no other repair is possible, erase the NVS
   partition, or reflash the firmware with an erase:

   ```text
   esptool --chip esp32s3 erase-region 0x9000 0x47000
   ```

   Release layout: `erase-region 0x9000 0x46000`. Never erase `nvs_keys` at
   `0x4F000`.
4. Reset the badge. With the wipe markers gone, the next boot runs the
   [full wipe](#no-migration-policy) (secure element, key store, FAT, core dump) and the
   badge starts fresh, without any of its former data.

## Work-in-progress features

No features are currently flagged as work-in-progress. Badge-to-badge transfer
(vCard and GPG public-key exchange over the
[message-transfer framework](/dev/proto/message-transfer/)) and the BLE serial
console are implemented and usable. The badge is still pre-1.0 beta, so
behaviour can change between releases.

## The `DEBUG_MODE` build flag

`DEBUG_MODE` is a compile-time flag that **defaults to on** (`1`). It adds
development diagnostics: a log line for every CTAPHID packet header and the
main-task stack low-water mark.

It does not decide who sees the log. In every build, `INFO`, `DEBUG` and
`VERBOSE` log lines reach a serial console only while that console has an
authenticated session (`AUTH`): the USB console follows the USB session, the
BLE console follows its own session. Nothing below `WARN` is shown before the
first login, boot messages included. `ERROR` and `WARN` lines reach every
console so failures stay visible. `DEBUG` lines can carry protocol details such as parts of the encrypted FIDO2
PIN hash. Control characters in a log message are printed as `?`.

UART0 on the J3 header carries no console by default: nothing but the ROM
boot messages of the chip is written there, and input there is ignored. The
[UART0 console](/dev/build-system/#uart0-console) is a build setting for
development boards; with it, UART0 shows every log level without `AUTH` and
its input enters the USB session.

`DEBUG_MODE` is folded into the build-profile byte, so changing it is itself a
breaking change that triggers a factory wipe on the next boot.

:::caution[Production builds must disable DEBUG_MODE]
The default `DEBUG_MODE=1` is a development setting. Build production firmware
with `DEBUG_MODE=0`.
:::

:::note[What DEBUG_MODE does not do]
In this firmware, the badge-PIN lockout/recovery logic has no `DEBUG_MODE`
bypass: the recovery timer behaves the same in debug and release builds (see
[ADR-0012](/dev/adr/0012-build-profiles-and-defaults/)). Do not assume
`DEBUG_MODE` only affects logging in every subsystem, but for the badge PIN
specifically there is no debug shortcut around the rate limit.
:::

## Whoever holds the badge can read its secrets

The badge PIN protects the operation of the badge, not the stored data against
someone who has the badge in hand. The shipped build has no secure boot, no
flash encryption and an open download mode, and it opens the secure element with
the **public default pairing key** of the libtropic library. With a few minutes
of physical access and own firmware, a finder of a **locked** badge can therefore,
without the PIN:

- read everything in the R-Memory of the secure element: password vault entries,
  TOTP/HOTP and challenge-response secrets, FIDO2 `hmac-secret` values and the
  PIV management key;
- decrypt the software keys in the flash partition `keystore` with the device
  secret from the R-Memory: PIV keys (RSA, P-384, X25519 and every key in 9D, the
  retired slots and F9), OpenPGP keys on P-384 and X25519, the OpenPGP
  attestation key, the YubiHSM Auth credentials and the keys of the secure channel;
- decrypt the P-256 OpenPGP decryption key and the OpenPGP RSA and AES keys: they are
  encrypted, but with a key derived from the chip serial number, which is not
  secret;
- read the NVS, which can still hold PIV objects of firmware 0.9.4, a
  PIN-protected management key included;
- guess the badge PIN offline, and use the keys generated on the chip, although
  they cannot be copied out of it.

Treat a lost badge as compromised: revoke its keys and change the stored
passwords. An own pairing key together with secure boot and flash encryption
closes this, see [production hardening](/dev/production-hardening/); these steps
are irreversible. The table in the
[security overview](/security/overview/#what-is-not-an-on-chip-key) lists where
each secret lives.

## What a computer can do with 2FA accounts and OTP slots

A computer can add OATH accounts and read their codes without a confirmation on the
badge, except the codes of accounts with the touch property. Without an OATH password
this works for every computer the unlocked badge is connected to; with one, for every
computer that knows it, also while the badge is locked. Deleting, replacing and renaming
an account, the RESET of all accounts and the first password ask on the badge, so read
the name in the question before you press <kbd>Y</kbd>. A serial shell session that you
opened with the badge PIN is trusted: its `TOTP DEL` deletes without a question. Set a password
(`ykman oath access change`) and keep a [backup](/guide/backup-restore/) of the
accounts.

The two Yubico OTP slots work the same way on the unlocked badge: a computer can
program an empty slot, set an access code with it, and use a challenge-response slot
without the touch flag. Overwriting, erasing and swapping slots in use and changing
their settings or access code ask on the badge. The slots are not part of the backup. Set an access code
(`ykman otp settings --new-access-code`) and keep a copy of the secret outside the
badge.

## USB services on a locked badge

OpenPGP, PIV, FIDO2, YubiHSM Auth and OATH with an access key work while the badge is
locked; their own PINs protect them (see
[Lock screen & PIN](/guide/lock-and-pin/#smartcard-fido2-and-challenge-response-while-locked)).
The lock does not protect against a compromised computer: host software that
caches a PIN, such as `gpg-agent` with its PIN cache, verifies it again by
itself after the lock, so malware on that computer can use the keys while the
badge lies locked on the desk. The badge shows every such operation (see
[Feedback on the badge](/guide/lock-and-pin/#feedback-on-the-badge)), but it
does not stop it.

For high assurance, require a confirmation on the badge for each use:

- OpenPGP: set the user interaction flag of each key to On or Cached
  (**GPG ▸ Settings ▸ Touch policy**, or `uif` in `gpg --card-edit`, see
  [Touch confirmation](/guide/gpg-ssh/#touch-confirmation-uif)). A permanent
  flag can not be turned off without resetting the card.
- PIV: set a touch policy on the key (`ykman --reader "CDC BadgeV1" piv keys generate --touch-policy
  always` or `cached`, or later **Settings ▸ PIV touch**, which can only make
  it stricter).
- YubiHSM Auth: add the credential with `--touch`.
- FIDO2: every registration and sign-in needs the key press on the badge
  anyway.

The OpenPGP and PIV prompts appear on the lock screen too, so the keys keep
working while the badge is locked, each use confirmed on the badge. Keep the
`gpg-agent` PIN cache short (`default-cache-ttl`) as well.

## What the secure channel does not do

The [secure channel](/dev/proto/secure-channel/) (SCP03, SCP11) protects the way between a
host program and the badge. It does not protect against a program on the same computer, which can
open a channel or use the badge without one.

- The factory SCP03 keys are public. They encrypt nothing against a listener and prove nothing
  about the host.
- The factory SCP11b certificate is self-signed. Without a pinned certificate (`--scp-ca`) the host
  cannot tell the badge from someone in between.
- No application requires a channel, and the badge does not check the validity period or the
  revocation of a host certificate.

## Speech output

The [speech output](/power/accessibility/) sends a text description of every
screen to a host. That text holds what the display shows, secrets included:
TOTP codes, revealed passwords, BLE passkeys and fingerprints go out spelled
character by character. PIN digits are never sent. The speech output is off by
default; only `A11Y ON` in a serial shell session opened with the badge PIN
turns it on (a badge without a PIN refuses it), and each transport is chosen there:

- **`USB`** goes to whatever computer the badge is plugged into, without
  `AUTH`. Plugging the badge into a foreign computer, for example to sign in
  with FIDO2, hands that computer every announcement. Send `A11Y OFF` first.
- **`KBD`** types the text into whatever field has the focus on the host. A
  chat window or a browser address bar gets the spelled codes as well. While
  the USB keyboard runs, that host is the computer the badge is plugged into,
  a foreign one included. `KBD` never presses <kbd>Enter</kbd>, <kbd>Tab</kbd>
  or any other control key: lines are joined with `. ` and control characters
  are typed as spaces, so no text, plugin text included, can send a message or
  run a command. The text stays in the field, though.
- **`KBD` pauses after your own auto-type** (a password or code typed with
  **Type**) until you hold <kbd>5</kbd>, so no announcement lands in the field
  you just typed into. `USB` and `BLE` go on.
- **`BLE`** goes only to a bonded host connected over an encrypted link.
- **The kept Bluetooth link is not a pairing window.** Once a host is bonded,
  the advertising that waits for it no longer presents the badge as a
  keyboard; a new host finds one only after `BLEHID START` or the menu. While
  Bluetooth is on, the badge stays connectable for other badges and phones;
  a computer or phone pairs only in pairing mode (**Make visible**, or the
  BLE keyboard presenting itself), and any pairing still needs <kbd>Y</kbd>
  on the badge.
- **Plugin text is marked.** Every announcement of a plugin view and every
  plugin announcement starts with `Plugin` and the plugin's name. A plugin
  cannot remove that prefix, so its text cannot pass for a prompt of the badge.

## Keyboard layout of auto-type

The host keyboard layout is **Automatic** by default: it follows the UI
language. Switching the UI language therefore also switches the layout that a
password or 2FA code is typed for, and on a host with another layout a typed
password comes out with swapped or wrong characters (`y` and `z` on a German
host, symbols on most). The toast after typing names the layout used, for
example **Typed (layout DE)**. Set the layout to the host's own layout to keep
it fixed; see [Auto-type](/guide/auto-type/#keyboard-layout).

## Summary

| Caveat | Reality |
| --- | --- |
| Maturity | Pre-1.0 beta |
| Data durability | Can be wiped by flash, breaking change, or duress |
| Migrations | None; breaking changes wipe + reinit |
| Layout guard | Build-profile byte (software, not anti-rollback) |
| WIP features | None currently flagged |
| `DEBUG_MODE` default | On (`1`); must be off for production |
| Physical access | Whoever holds a badge of the shipped build can read its stored secrets without the PIN |
| Auto-type layout | Follows the UI language by default; the "typed" toast names it |
| Speech output | Off by default; carries secrets, `USB` to any host, `KBD` into the focused field without control keys, plugin text marked |
