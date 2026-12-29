---
title: Using ykman
description: Install ykman, reach the badge with it, what every command group does on the badge, which PIN it asks for, where the keys lie, and what each reset erases.
sidebar:
  order: 9
---

[`ykman`](https://github.com/Yubico/yubikey-manager) is Yubico's command line
tool for the YubiKey. The badge serves the same smart card applications for
FIDO2, OATH, OpenPGP, PIV, Yubico OTP and YubiHSM Auth, so `ykman` can manage them. The badge is not a
YubiKey and does not claim to be one: some commands behave differently, and some
do not work at all.

## Install

| System | Command |
| --- | --- |
| macOS | `brew install ykman` |
| Linux | the package of your distribution (often `yubikey-manager`), or `pipx install yubikey-manager`. `pcscd` must run, for example `sudo apt-get install pcscd` on Debian and Ubuntu |
| Windows | the installer from the [release page](https://github.com/Yubico/yubikey-manager/releases) |

On the badge, at least one of the modules PIV, 2FA, GPG and HSM Auth must run, because they
bring up the smart card interface. All of them run by default.

## Reach the badge

### ykman 5

This page describes version 5.9.2. It lists only readers with the name of a
YubiKey, so name the badge in every command:

```sh
ykman list --readers
ykman --reader "CDC BadgeV1" info
```

`--reader` matches any part of the name, ignoring case. pcscd on Linux appends
numbers to the name. `ykman list` without `--readers` does not show the badge. An
alias saves typing:

```sh
alias ykbadge='ykman --reader "CDC BadgeV1"'
ykbadge piv info
```

### ykman 6

Version 6 has no `--reader`. It looks at every reader and finds the badge on its
own; this page was tested with 6.0.0-beta.1:

```sh
ykman list
ykman info
```

With a YubiKey or a second badge plugged in, choose the device by the serial
number that `ykman list` shows:

```sh
ykman --device <serial> piv info
```

The examples below use the form of version 5. Leave out `--reader "CDC BadgeV1"`
for version 6.

### Reader in use

Only one program can hold the card. GnuPG's `scdaemon` often does: run
`gpgconf --kill scdaemon` first, or let it share the card (see
[Sharing the card](/guide/gpg-ssh/#sharing-the-card-with-ykman-and-pkcs11-tool)).

## What `ykman info` shows

| Line | Meaning |
| --- | --- |
| Device type | Version 5 shows `YubiKey 5 NFC`. It builds the name itself and ignores the one the badge sends. Version 6 shows `CDC Badge` |
| Serial number | The last four bytes of the badge's MAC address, the same as the OpenPGP card serial |
| Firmware version | `5.7.4`: the YubiKey version whose commands the badge follows, not the version of the badge firmware |
| NFC transport is enabled, NFC column | What the smart card reader serves, see below |

**The badge has no NFC.** `ykman` treats every reader without "Yubico YubiKey" in
its name as an NFC reader and looks up the applications in the NFC column.
The badge therefore repeats there what it serves over the USB smart card
interface. Without that, `ykman` would refuse the applications.

## What works

| Command | On the badge | Different from a YubiKey |
| --- | --- | --- |
| `info` | works | see above |
| `list` | version 6 | version 5 lists only `list --readers` |
| `config usb` | switches PIV, OATH, OpenPGP, Yubico OTP, YubiHSM Auth and FIDO, `--list`, `--enable-all` | FIDO2 and U2F only together. `--touch-eject` and `--autoeject-timeout` are refused. `--chalresp-timeout` sets how long the badge asks for a challenge to an OTP slot |
| `config set-lock-code` | works | needs a badge PIN. A forgotten lock code goes only with a full wipe |
| `config mode` | all modes | version 6 needs `--force`. OTP is the application on the smart card, not a keyboard |
| `config nfc` | refused | the badge has no NFC |
| `config reset` | version 6 | version 5 refuses it on its own; use the resets of the single applications |
| `fido info`, `fido access`, `fido credentials`, `fido config` | work | the PIN is the badge PIN. `enable-ep-attestation` needs a list of sites first (`ATTEST RPID`, see [Enterprise attestation](/security/attestation/#enterprise-attestation)) |
| `fido fingerprints` | refused | no fingerprint sensor |
| `fido reset` | works | needs a step on the badge and keeps the PIN, see [Reset FIDO](#reset-fido) |
| `oath` | all commands | an issuer has at most 32 characters, a period 15 to 300 seconds, a secret 64 bytes; 100 accounts |
| `openpgp info`, `access`, `certificates`, `keys` | all commands | `sig` and `aut` keys on Ed25519 and P-256 lie in the secure element, all others are software keys |
| `piv info`, `keys`, `certificates`, `objects` | all commands | most keys are software keys, see [Where the keys lie](#where-the-keys-lie). A key in the secure element cannot be moved and cannot do key agreement |
| `piv keys` with ML-DSA or ML-KEM (version 6) | not available | no post-quantum keys |
| `piv access` | `change-pin`, `change-management-key` | `set-retries`, `change-puk` and `unblock-pin` need an [own PIV PIN](#pins) |
| `otp` | all commands except `ndef` | the badge types a slot from its menu, see [OTP slots](#otp-slots) |
| `hsmauth` | all commands except `credentials change-password` | that one needs version 5.8.0, see [YubiHSM Auth](#yubihsm-auth) |
| `sd`, options for SCP | all commands, SCP03 and SCP11a, b, c in every application | every change of keys asks on the badge, see [Secure channel](#secure-channel) |

What this hardware cannot do: NFC, fingerprints, a FIPS mode, and an attestation
that leads to a Yubico root. `piv keys attest` and `openpgp keys attest` work,
but the certificates lead to a CA that the badge made itself (see
[PIV attestation](/dev/proto/piv/#attestation) and
[OpenPGP attestation](/dev/proto/openpgp-ccid/#attestation)).

A switched-off application disappears for the computer only. Its data stays, and
**Settings ▸ USB ▸ USB Services** on the badge switches it on again, also without
the lock code.

## OTP slots

```sh
ykman --reader "CDC BadgeV1" otp yubiotp --serial-public-id --generate-private-id --generate-key 1
ykman --reader "CDC BadgeV1" otp chalresp --generate --touch 2
```

**Type a slot.** The badge has no touch button. Unlock it, switch on the
[USB keyboard or the BLE keyboard](/guide/auto-type/), open the 2FA app and press
<kbd>Y</kbd> on the row of the slot, for example **OTP 1: Yubico OTP**. Nothing a
computer sends makes the badge type. While the USB keyboard is on, it can take the
place of the smart card interface; `ykman` then does not find the badge until you
switch the keyboard off again.

- A static password is typed with the keys `ykman` chose for `--keyboard-layout`. Name
  the layout of the computer you type on. OTP and HOTP follow the
  [layout set on the badge](/guide/auto-type/).
- `otp swap` is refused while a slot has an access code. Remove the code first with
  `otp --access-code <code> settings <slot> --delete-access-code`.
- A forgotten access code: only `config reset` or a full wipe empties the slot.
- `otp settings` does not remove `--touch` from a challenge-response slot. Program the
  slot again for that.
- `otp hotp --identifier ubhe` ends with an error, because the serial number of the
  badge has more than the 8 digits `ykman` expects. Give all 12 characters.
- The slots need a badge PIN, and they are not part of the backup.
- **KeePassXC** can use a challenge-response slot over the smart card. This is not tested
  with the badge yet. It sends a test challenge while it looks for keys, so a slot with
  `--touch` asks once then.

The challenge-response entries of the 2FA app are separate from the slots; `ykman`
does not show them (see
[Yubico OTP applet](/dev/proto/yubico-otp/#slot-2-and-the-2fa-entries)).

## YubiHSM Auth

This application keeps the keys that open a session with a YubiHSM 2:

```sh
ykman --reader "CDC BadgeV1" hsmauth access change-management-password
ykman --reader "CDC BadgeV1" hsmauth credentials generate --touch hsm-admin
ykman --reader "CDC BadgeV1" hsmauth credentials export hsm-admin public.pem
```

- Change the management password first. The factory value is empty, and the locked badge
  refuses it.
- Eight wrong passwords **delete** the credential. Eight wrong management passwords block
  adding and deleting until `hsmauth reset`.
- `credentials change-password` fails: `ykman` sends it only to version 5.8.0 or later. Delete
  the credential and add it again.
- The credentials need a badge PIN and are not part of the backup. The use with a real YubiHSM 2
  is not tested yet.

Details: [YubiHSM Auth applet](/dev/proto/yubihsm-auth/).

## Secure channel

`ykman` can encrypt everything between itself and the badge, for example when the smart card
is forwarded over a network. The options stand in front of the command:

```sh
ykman --reader "CDC BadgeV1" sd keys export 0x13 1 badge.pem
ykman --reader "CDC BadgeV1" --scp-ca badge.pem piv info
```

Run the first command once over a connection you trust. The second one accepts only the badge
with this certificate.

:::caution
The factory SCP03 keys (`40 41 .. 4F` three times) are public, as on a YubiKey. A channel with
them hides nothing.
:::

Own keys, one line per kind:

```sh
ykman --reader "CDC BadgeV1" --scp <factory keys> sd keys import 0x1 2 <K-ENC>:<K-MAC>:<K-DEK>
ykman --reader "CDC BadgeV1" --scp <keys> sd keys generate 0x11 3 public.pem
ykman --reader "CDC BadgeV1" --scp <keys> sd keys import 0x10 3 host-ca.pem
```

Version 6 wants `--key-type scp03` for the first one. Storing an own SCP03 set deletes the
factory set. How the host certificates work, what the badge checks and what it does not check
is on [Secure channel and Security Domain](/dev/proto/secure-channel/).

`ykman` 6.0.0-beta.1 sends the commands of `ykman apdu` without protection unless they name
an expected length. The badge refuses them with `6982` then.

## Confirm on the badge

Where `ykman` asks you to touch the YubiKey, the badge shows a question:
<kbd>Y</kbd> confirms, <kbd>N</kbd> refuses. Without an answer the command fails
after 15 seconds, for FIDO after 30 seconds. The prompt takes <kbd>Y</kbd> only
after one second on the display and does not open over a PIN entry.

| Command | Question on the badge |
| --- | --- |
| `config usb`, `config set-lock-code`, `config mode` | one; the badge must be unlocked |
| `config reset` | two; the badge must be unlocked |
| `piv reset`, `oath reset` | one; the badge must be unlocked |
| `openpgp reset`, `fido reset` | one |
| `oath access change` | only for the first password |
| `oath accounts delete`, `rename` | one per account, with its name |
| `oath accounts add`, `uri`, `import` | one per account that exists already; a new account asks nothing |
| `oath accounts code` | only for an account with `--touch` |
| `otp delete`, `settings`, and every command that programs a slot | one for a slot in use; an empty slot asks nothing |
| `otp swap` | one, when a slot is in use |
| `otp calculate` | only for a slot with `--touch` |
| `hsmauth reset` | one; the badge must be unlocked |
| a session with a YubiHSM 2 | only for a credential with `--touch` |
| `sd keys generate`, `import`, `delete`, `set-allowlist`, `sd reset` | one per command; the badge must be unlocked |
| `openpgp keys set-touch` | only when the new policy asks less often |
| a key operation with PIV or OpenPGP | only with a touch policy on the key |
| a management key set with `--touch` | one per authentication |

These questions come also with `--force`, which skips only those of `ykman`. After a
refusal nothing is changed, and `ykman` ends with an error: version 5 with
`SW=0x6985 (CONDITIONS_NOT_SATISFIED)` for `oath` and `Failed to write to the YubiKey` for
`otp`, version 6 with `APDU error: SW=0x6985` for both.

Generating, importing, moving and deleting keys of PIV and OpenPGP asks nothing on the badge. The
management key or the PIN guards it, and the badge shows a message.

On the locked badge most commands work with their PIN. It refuses every `otp` command except
`otp info`, factory PINs,
the factory management keys of PIV and YubiHSM Auth, `piv keys move`, `delete` and `attest`,
`piv access set-retries` and the commands marked above. See
[While the badge is locked](/guide/lock-and-pin/#smartcard-fido2-and-challenge-response-while-locked).

## PINs

| Application | PIN | After too many wrong PINs |
| --- | --- | --- |
| FIDO | the badge PIN, 4 to 8 digits | the badge refuses every PIN from a computer until you enter the PIN on the keypad; after three wrong FIDO PINs in a row also reconnect the badge |
| PIV | the badge PIN (default) or an own PIN with PUK | badge PIN: as above. Own PIN: the PUK sets a new one |
| OpenPGP | User PIN `123456`, Admin PIN `12345678`; change both | the Admin PIN unblocks the User PIN; with both blocked only a reset helps |
| OATH | optional password | 5 wrong ones on the locked badge: unlock the badge |
| YubiHSM Auth | management password, factory value empty; one password per credential | 8 wrong ones: only a reset helps against a blocked management password; the credential is deleted |

**Use a badge PIN of 6 to 8 digits.** `ykman` changes only PIV PINs of 6 to 8
characters. `ykman piv access change-pin` and `ykman fido access change-pin`
change the badge PIN, for the keypad too. A computer has 3 attempts of its own and
cannot use up those of the keypad (see
[Keypad and remote attempts](/security/pin-lockout/#keypad-and-remote-attempts)).

The badge PIN has no PUK, so `piv info` reports `PUK is blocked`.

**Own PIV PIN.** You need it only for `piv access set-retries`, `change-puk` and
`unblock-pin`, or if the badge PIN shall not open PIV. Choose it under
**Settings ▸ PIV PIN**, or with `PIV PIN OWN` on the
[serial console](/power/serial-console/). It starts with PIN `123456` and PUK
`12345678`; change both:

```sh
ykman --reader "CDC BadgeV1" piv access change-pin
ykman --reader "CDC BadgeV1" piv access change-puk
```

`set-retries` sets both back to these values. Going back to the badge PIN deletes
the own PIN and PUK; keys and certificates stay. Details:
[PIV smart card](/dev/proto/piv/#pin).

## Where the keys lie

Keys in the TROPIC01 secure element never leave the chip. All other keys are
software keys: they are stored encrypted, and the ESP32 loads them into its RAM
for each operation. They are weaker than keys on a YubiKey (see
[Secure element & keys](/security/secure-element-keys/)). The badge shows
**Key stored in software on the ESP32, not in the secure element** when such a
PIV or OpenPGP key is generated or imported.

| Application | In the TROPIC01 | Software key |
| --- | --- | --- |
| PIV | P-256 and Ed25519 in `9a`, `9c`, `9e` | RSA, P-384 and X25519 in every slot; every key in `9d`, `82` to `95` and `f9` |
| OpenPGP | Ed25519 and P-256 for `sig` and `aut` | every `dec` and `att` key; RSA and P-384 for `sig` and `aut` |
| FIDO2, U2F | every credential key | none |
| OATH | none: the chip stores the secrets, and the ESP32 computes the codes | |
| Yubico OTP | none | both slots |
| YubiHSM Auth | none | every credential |
| Security Domain | none | every SCP key |

`ykman` 5 generates RSA-2048 PIV keys unless you name an algorithm. For a key in
the secure element write:

```sh
ykman --reader "CDC BadgeV1" piv keys generate --algorithm ECCP256 9a public.pem
```

Generating an RSA-4096 key takes minutes. `ykman` waits meanwhile.

## Remove a single key

| Key | Command |
| --- | --- |
| PIV | `piv keys delete <slot>`; the certificate stays, remove it with `piv certificates delete <slot>` |
| OpenPGP | `openpgp keys delete <key>` in version 6; the slot is set to RSA-2048 afterwards. Version 5 has no command for it |
| FIDO2 | `fido credentials delete <id>`, or **WebAuthn** on the badge |
| OATH | `oath accounts delete <name>`, or the 2FA app on the badge |
| YubiHSM Auth | `hsmauth credentials delete <label>` |
| Security Domain | `--scp <keys> sd keys delete <KID> <KVN>`; the last key stays |
| Yubico OTP | `otp delete <slot>`, with `otp --access-code <code>` for a protected slot |

## Resets

Unlock the badge first. No reset of an application touches the badge PIN,
passwords, contacts, files, plugins or settings.

| Command | Erases | Stays |
| --- | --- | --- |
| `piv reset` | every PIV key, certificate and data object; the management key goes back to its default, an own PIN and PUK to `123456` and `12345678` | the attestation key and its certificate, the PIV serial, the choice between badge PIN and own PIN |
| `openpgp reset` | the signature, decryption and authentication key, their certificates and the cardholder data; User PIN, Admin PIN and attempts go back to their defaults | the attestation key and its certificate |
| `oath reset` | every TOTP and HOTP account and the password | challenge-response entries |
| `fido reset` | every passkey and U2F key, the large blobs, the FIDO2 settings with the minimum PIN length | the PIN, which is the badge PIN, and the attestation certificate |
| `hsmauth reset` | every credential; the management password goes back to its factory value | |
| `sd reset` | every SCP key with its certificates and allow lists; the factory keys return, with a new SCP11b key | |
| `config reset` (version 6) | all of the above except the SCP keys, and both OTP slots; every application is switched on again | as above. Remove a lock code first with `config set-lock-code --clear` |

- After `piv reset` `ykman` prints the default PIN `123456`. With the badge PIN that
  is wrong: the PIV PIN is still the badge PIN.
- `ykman` 6 guesses the PIN `00000000` before `piv reset`. With the badge PIN this
  uses up the attempts of the computer: enter the PIN once on the keypad
  afterwards.
- `openpgp reset`, and `piv reset` with an own PIN, block the PINs before the badge
  asks. If you refuse the question, the keys stay but the PINs are blocked. Run the
  reset again.

A [full wipe](/security/caveats/#no-migration-policy) erases everything, the
attestation keys included.

### Reset FIDO

The badge accepts a FIDO reset only for 10 seconds after it was plugged in, or
after you allow it:

1. Run `ykman --reader "CDC BadgeV1" fido reset`. `ykman` asks you to remove the
   key from the reader.
2. Leave the badge plugged in. On the unlocked badge open **WebAuthn**, press
   <kbd>3</kbd> and choose **Allow reset by PC**. The smart card
   disappears for 5 seconds and comes back.
3. Confirm **RESET FIDO2** with <kbd>Y</kbd>.

With `--force` `ykman` does not wait: run it within 10 seconds after you plugged
in the badge.

## Moving back to firmware 0.9.4

Firmware 0.9.4 starts with the data of this firmware and wipes nothing, but it
does not know every record. Flash it with its own partition table, for example
with `tools/flash_firmware.py --release v0.9.4`.

:::danger[Set the OpenPGP attempts back to 3 first]
With other limits from `openpgp access set-retries`, 0.9.4 cannot read the PIN
record. It then blocks every PIN and offers only a full wipe. Run this before you
flash:

```sh
ykman --reader "CDC BadgeV1" openpgp access set-retries 3 3 3
```
:::

| Data | On 0.9.4 |
| --- | --- |
| PIV keys and objects in the partition `keystore`: every key but P-256 in `9a`, `9c` and `9e`, and new certificates | not visible. P-256 keys in `9d`, `82` and `83` and objects that 0.9.4 stored itself and nobody replaced still work |
| Ed25519 keys in `9a`, `9c`, `9e` | not usable |
| AES-192 management key, also the factory key of a PIV application set up or reset with this firmware | not usable. Set another type before: `piv access change-management-key --algorithm aes256 --generate`, without `--protect`, and write the key down |
| Own PIV PIN and PUK | ignored: the badge PIN opens PIV |
| OpenPGP with a P-384 or X25519 key, or with an attestation key | the card cannot read its state and works only after **GPG ▸ Reset**, which erases its keys. The badge makes the attestation key at the first `openpgp keys attest` or `openpgp certificates export att`, and a reset of the card keeps it |
| Passkeys with a display name or a user name above 31 bytes | reported as damaged, not usable; they stay in their slots |
| YubiHSM Auth credentials, SCP keys | not available; they work again after an update back to this firmware |
| OTP slots | not available; they work again after an update back to this firmware |
| Applications switched off with `config usb`, lock code | ignored: all applications are on |

0.9.4 leaves the partition `keystore` alone. After an update back to this firmware
the keys in it work again, with two exceptions: a key that 0.9.4 stored in the same
PIV slot replaces the one in the partition, and a full wipe under 0.9.4 makes all
of them unreadable. A `piv reset` under 0.9.4 does not erase the keys in the
partition; they are back after the update.

Plugins, language files and your own files are not available on 0.9.4: its volume lies inside the larger
one and cannot be read there. Copy your files to a computer first. 0.9.4 may damage the larger volume,
so run a full wipe after the change in either direction, or erase the flash while flashing.
