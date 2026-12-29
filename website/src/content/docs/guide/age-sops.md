---
title: Encrypt files with age and SOPS
description: Keep an age identity in a PIV slot of the badge and use it with age and SOPS, with the badge PIN and a key press on the badge.
sidebar:
  order: 9
---

The badge's PIV applet works with
[`age-plugin-yubikey`](https://github.com/str4d/age-plugin-yubikey), so
[`age`](https://github.com/FiloSottile/age) and
[`sops`](https://github.com/getsops/sops) can keep an age identity on the badge.
The private key stays on the badge: decrypting needs the badge, the badge PIN
and, by default, a key press on the badge. Protocol details are on the
[PIV smart card](/dev/proto/piv/) page.

## How it works

- The identity is a P-256 key in a retired PIV slot: plugin slot 1 is PIV `82`,
  slot 2 is `83`, up to slot 20 (`95`).
- The recipient has the form `age1tag1...`. The identity file holds only a
  stub (`AGE-PLUGIN-YUBIKEY-1...`) that names the badge by its PIV serial and
  the slot. Neither is secret.
- The PIV PIN is the badge PIN, unless you chose an own PIV PIN under
  **Settings ▸ PIV PIN** (see [PIV smart card](/dev/proto/piv/#pin)).
- A touch is a key press on the badge: it shows **Use PIV key 82?**,
  <kbd>Y</kbd> confirms, <kbd>N</kbd> refuses. Without an answer within 15
  seconds the operation fails.
- Only the plugin's non-hybrid type `tag` works. Its default type `tagpq`
  needs post-quantum key material that the badge does not store.
- The key is a software key, encrypted in the badge's flash, because the
  secure element has no ECDH. It is weaker than a key on a YubiKey; see
  [secure element keys](/security/secure-element-keys/).

`age1tag1` recipients are not post-quantum. `age` 1.4.0 prints a warning when
it encrypts to one or decrypts with one and goes on; its README says future versions will
refuse classic recipients for encryption.

## Prerequisites

Checked against the current releases in December 2026: age 1.4.0,
age-plugin-yubikey 0.6.0, sops 3.13.3, ykman 5.9.2.

| | macOS | Linux |
| --- | --- | --- |
| Tools | `brew install age age-plugin-yubikey sops ykman` | Homebrew as on macOS, or the packages of your distribution, or the release binaries of each project |
| PC/SC | Built in (CryptoTokenKit), nothing to install | `pcscd` must run, for example `sudo apt-get install pcscd` on Debian and Ubuntu. The CCID driver knows the badge's USB ID, no driver entry is needed |

`ykman` is optional here. This guide uses it to inspect the badge; what else it
does is on [Using ykman](/guide/ykman/).

On the badge:

- The PIV module runs (it does by default).
- The badge PIN has 6 to 8 digits. `--generate` accepts a shorter PIN, but
  every decryption then refuses it with `PIN was too short.` and asks again.
  Change the PIN before you start.
- The badge PIN is not `123456`. With that PIN the plugin insists on changing
  the PIN and the PUK, and the badge PIN has no PUK. Change the badge PIN first
  (**Settings ▸ Change PIN**).
- The PIV management key is the factory default (a fresh badge) or stored on
  the badge behind the PIN. The plugin replaces the default on first use.

## 1. Find the badge

```sh
ykman list --readers
ykman --reader "CDC BadgeV1" piv info
```

The reader is named `CDC BadgeV1` on macOS; pcscd on Linux appends numbers.
`--reader` matches any part of the name, ignoring case. The badge does not
claim to be a YubiKey, so `ykman` finds it only with `--reader`. With two
badges plugged in, macOS names the second reader `CDC BadgeV1 01` and `ykman`
stops with `Multiple external readers match name.`: pass the full name of one
reader, or unplug the other badge.

`piv info` shows `PIV version: 5.7.4`, the remaining PIN tries and
`PUK is blocked` (the badge PIN has no PUK). A fresh badge also shows
`WARNING: Using default Management key!`.

### A YubiKey or a second badge plugged in at the same time

`age-plugin-yubikey` has no reader option. It opens every PC/SC reader and
uses every card that answers the PIV commands, a YubiKey included. To pick a
card it reads only the version and the serial of each; `--list` and
`--identity` without `--serial` also read the slot certificates of every card.
It sends no PIN and runs no key operation on a card it does not use.

- Simplest: unplug the YubiKey or the other badge while you set up and use
  the badge.
- With both plugged in, `--generate`, `--identity` and `--list` stop with
  `Multiple YubiKeys are plugged in. Use --serial to select a single
  YubiKey.` Add `--serial <badge serial>`. The interactive setup (`age-plugin-yubikey`
  without options) lists each card as `<reader name> (Serial: <n>)`; read the
  badge serial there, or set up the badge right there.
- Decryption needs no option: the stub names the badge by its serial.

The badge serial here is the PIV serial, a random number drawn when PIV is
set up. It differs from the serial that `ykman info` shows. A full wipe draws
a new one; PIV RESET keeps it.

## 2. Generate the identity

```sh
age-plugin-yubikey --generate --type tag --slot 1 \
    --pin-policy once --touch-policy always > badge-identity.txt
```

1. The plugin asks for the PIN. Enter the badge PIN.
2. On a fresh badge it replaces the default management key with a random key,
   stored on the badge behind the PIN.
3. It generates the key in slot `82` and signs the slot certificate with it.
   With touch `always` or `cached` the badge asks **Use PIV key 82?**; press
   <kbd>Y</kbd>.
4. It writes the identity to `badge-identity.txt`: comment lines with serial,
   slot, policies and recipient, then the stub.

| Option | Values | Effect |
| --- | --- | --- |
| `--pin-policy` | `once` (default), `always`, `never` | `once`: the PIN once per session. Each run of the plugin starts a new session on the badge, so every `age` or `sops` run asks once. `always`: before every decryption. `never`: no PIN. |
| `--touch-policy` | `always` (default), `cached`, `never` | `always`: a key press for every decryption. `cached`: one key press covers this key for 15 seconds. `never`: no key press. |

PIV works on the locked badge (see [below](#with-the-badge-locked)), so keep
the defaults. With `never` for both, any program on a computer the badge is
plugged into can decrypt without asking while the badge is unlocked; the locked
badge refuses such a key. **Settings ▸ PIV touch** on the
unlocked badge can make the touch policy stricter later (never, cached,
always); nothing relaxes it short of a new key.

- `--slot 1` is PIV `82`, `--slot 2` is `83`. Without `--slot` the plugin
  takes the first empty one.
- All 20 slots can hold an identity.
- A filled slot is refused. `--force` overwrites it, and the old identity is
  gone for good.

Print the stub again at any time:

```sh
age-plugin-yubikey --identity --slot 1 > badge-identity.txt
```

## 3. Export the recipient

```sh
age-plugin-yubikey --list --slot 1 > badge-recipient.txt
```

The file holds comment lines and the `age1tag1...` recipient. Recipients are
public: share them with anyone who encrypts for you.

## 4. Encrypt and decrypt with age

```sh
age -R badge-recipient.txt -o notes.txt.age notes.txt
age -d -i badge-identity.txt -o notes.txt notes.txt.age
```

Encryption uses only the recipient; the badge is not needed. Decryption needs
`age-plugin-yubikey` on the `PATH`, asks for the badge PIN in the terminal and
for a key press on the badge.

## 5. Use it with SOPS

1. Make sure `age-plugin-tag` is on the `PATH`. `sops` hands `age1tag1`
   recipients to a binary of that name. Every machine that encrypts to the
   badge needs it; `age` does not. Homebrew's `age` ships it
   (`command -v age-plugin-tag`). Where it is missing, link the plugin under
   that name:

   ```sh
   ln -s "$(command -v age-plugin-yubikey)" ~/.local/bin/age-plugin-tag
   ```

   Any directory on the `PATH` works.

2. Add the stub to the identity file of `sops`:

   ```sh
   cat badge-identity.txt >> "$SOPS_AGE_KEY_FILE"
   ```

   Without `SOPS_AGE_KEY_FILE`, `sops` reads `$XDG_CONFIG_HOME/sops/age/keys.txt`,
   else `~/.config/sops/age/keys.txt` on Linux and
   `~/Library/Application Support/sops/age/keys.txt` on macOS.

3. Name the recipients in `.sops.yaml`, the badge and a backup key (see
   [Backup and recovery](#backup-and-recovery)):

   ```yaml
   creation_rules:
     - age: >-
         age1tag1...,
         age1...
   ```

4. Work with files:

   ```sh
   sops -e secrets.yaml > secrets.enc.yaml
   sops -d secrets.enc.yaml
   sops edit secrets.enc.yaml
   sops updatekeys secrets.enc.yaml
   ```

Encrypting needs no badge. `sops -d`, `sops edit` and `sops updatekeys`
decrypt the file's data key once: one PIN entry and one key press per run.
`updatekeys` re-wraps an existing file after you change the recipients in
`.sops.yaml`.

`sops` wraps the data key for each recipient on its own, so a post-quantum
backup recipient (`age1pq1...`) may sit next to the badge in `.sops.yaml`.
Plain `age` refuses to mix post-quantum and classic recipients in one file.

## What the badge shows

| Step | Computer | Badge |
| --- | --- | --- |
| PIN | The plugin asks: `Enter PIN for YubiKey with serial <n>` | **PIV: PIN accepted** or **PIV: wrong PIN, 2 left** |
| Touch | Waits for the badge | **Use PIV key 82?**: <kbd>Y</kbd> confirms, <kbd>N</kbd> or 15 seconds without an answer refuses |
| Result | The plaintext | **PIV: decrypted** or **PIV: decryption failed** |

Generating an identity runs several PIV operations in a row (PIN, management
key, key, certificate); the badge shows a message for each, or one summary for
a quick burst. See [Feedback on the badge](/guide/lock-and-pin/#feedback-on-the-badge).

## With the badge locked

PIV works on a locked badge: the badge PIN and its attempt counter protect it,
not the lock (see
[Lock screen & PIN](/guide/lock-and-pin/#smartcard-fido2-and-challenge-response-while-locked)).
`age -d` and `sops -d` ask for the PIN as usual, and the touch prompt appears
on the lock screen. The first smartcard command after the badge locks resets
the card, so a PIN entered before the lock is asked again, and an `age -d` or
`sops -d` that runs while the badge locks fails: run it again. **Settings ▸ PIV
touch** needs the unlocked badge, and so does the first setup: the locked badge
refuses the factory management key.

## Backup and recovery

The private key exists only on the badge and is not part of the
[encrypted backup](/guide/backup-restore/). It is gone after:

- PIV RESET (`ykman --reader "CDC BadgeV1" piv reset`, confirmed on the badge);
- `ykman config reset`;
- a full wipe, a factory reset, a [duress wipe](/security/duress/), or a flash
  that erases the badge (see [data loss on flash](/security/caveats/#data-loss-on-flash));
- generating again in the same slot with `--force`;
- `ykman --reader "CDC BadgeV1" piv keys delete <slot>`.

A full wipe also draws a new PIV serial, so old stubs no longer find the badge.

Encrypt every file to a second recipient as well, for example a key kept on
paper:

```sh
age-keygen -pq=false -o backup-key.txt
```

`-pq=false` makes a classic X25519 key, which `age` can combine with the
badge's classic recipient in one file. Add its public key (the
`# public key:` line, or `age-keygen -y backup-key.txt`) next to the badge in
`.sops.yaml`, or as a second `-r` for `age`. Print or store `backup-key.txt`
offline and delete it from the computer. A YubiKey or a second badge works as
a second recipient too.

To recover, decrypt with the backup key:

```sh
age -d -i backup-key.txt -o notes.txt notes.txt.age
SOPS_AGE_KEY_FILE=backup-key.txt sops -d secrets.enc.yaml
```

Then generate a new badge identity, replace the old `age1tag1...` recipient
in `.sops.yaml` and run `sops updatekeys` on each file.

## Troubleshooting

| Symptom | Cause and fix |
| --- | --- |
| `Please insert the YubiKey`, or the badge is missing from the list | macOS: `The Crypto Token Kit service is not running`. Linux: `pcscd is not running`; start it. Another program holds the card exclusively, often GnuPG's `scdaemon`: run `gpgconf --kill scdaemon`. Check that the PIV module runs. |
| `Multiple YubiKeys are plugged in` | Add `--serial <badge serial>` or unplug the other key or badge, see [above](#a-yubikey-or-a-second-badge-plugged-in-at-the-same-time). |
| `Could not open YubiKey with serial <n>` or `other connections outstanding`, on every second run | GnuPG's `gpg-agent` serves SSH (`SSH_AUTH_SOCK` points to `S.gpg-agent.ssh`). The plugin wakes the SSH agent after each run, `gpg-agent` starts `scdaemon`, and `scdaemon` holds the badge. Run `gpgconf --kill scdaemon` before the run, or run it with `SSH_AUTH_SOCK=` empty. See also [sharing the card with scdaemon](/guide/gpg-ssh/). |
| `Could not find YubiKey with serial <n>`, or the plugin keeps asking to insert it | The badge is not plugged in, or a full wipe changed its serial and the identity is gone. Use the backup key. |
| `Slot <n> does not contain an age identity or compatible key.` | Wrong slot. `age-plugin-yubikey --list` shows the filled slots. |
| Generation in slot 3 or higher fails | The flash lacks the partition `keystore`, because only the firmware file was flashed. Flash again [with the partition table](/start/first-flash/#the-partition-table-belongs-to-the-update), or use `--slot 1` or `--slot 2`. |
| `Slot <n> is not empty.` | Use another slot. `--force` overwrites and destroys the old identity. |
| `Custom unprotected management keys are not supported.` | The management key was changed and not stored on the badge. Store it with `ykman --reader "CDC BadgeV1" piv access change-management-key --protect` (asks for the current key), or run PIV RESET, which erases every PIV key. |
| `PIN was too short.`, asked again and again | The badge PIN has fewer than 6 digits. Stop with <kbd>Ctrl</kbd>+<kbd>C</kbd> (no attempt is counted), change the PIN on the badge and run again; the identity stays valid. |
| The plugin asks to change the PIN and PUK | The PIV PIN is `123456`. Change the badge PIN on the badge first. With an own PIV PIN change PIN and PUK with `ykman`. |
| `Invalid PIN (<n> tries remaining before it is blocked)` | Wrong PIN. The badge PIN counts on the remote attempt counter, an own PIV PIN on its own counter. |
| `6983` or PIN blocked | The remote PIN attempts are used up. Enter the badge PIN on the keypad (lock and unlock the badge), then retry. See [keypad and remote attempts](/security/pin-lockout/#keypad-and-remote-attempts). An own PIV PIN is unblocked with its PUK. |
| `6982` | Security status not satisfied: the PIN is not verified, the touch was refused with <kbd>N</kbd> or not answered within 15 seconds, or the management key is not authenticated. Retry and press <kbd>Y</kbd> in time. |
| `6985` | Conditions of use not satisfied: a confirmation on the badge was refused (PIV RESET), the badge refused a new PIN, or the badge is locked and refuses the factory management key or a key without PIN and touch. Unlock the badge and retry. |
| `6A88` | The slot holds no key. |
| `incompatible recipients: can't mix post-quantum and classic recipients` | `age` got an `age1pq1...` and an `age1tag1...` recipient. Use a classic backup key (`age-keygen -pq=false`). |
| `sops` fails to encrypt with an error that names `age-plugin-tag` | The `age-plugin-tag` link is missing from the `PATH`. |
