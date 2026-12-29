---
title: Two-factor codes (TOTP / HOTP / challenge-response)
description: Adding OATH accounts, viewing codes, and using HMAC challenge-response on the badge.
sidebar:
  order: 2
---

The 2FA module turns the badge into an OATH authenticator. It stores TOTP and
HOTP accounts, renders their codes on the E-Paper display, and can answer raw
HMAC challenge-response requests. The module is enabled by default.

Account secrets are held in the TROPIC01 secure element, not in plain flash.

## Account types

The module supports three OATH entry types:

| Type | Meaning |
| --- | --- |
| TOTP | Time-based one-time password (counter derived from the clock). |
| HOTP | Counter-based one-time password (counter advances per use). |
| CR | Raw HMAC challenge-response (no displayed code; answered over a transport). |

## Algorithms, digits and period

These limits are enforced when an account is saved.

| Setting | Supported values |
| --- | --- |
| Hash algorithm (TOTP / HOTP) | SHA1, SHA256, SHA512 |
| Hash algorithm (CR) | SHA1, SHA256 only |
| Digits (TOTP / HOTP) | 6, 7 or 8 (default 6) |
| TOTP period | 15 to 300 seconds (default 30) |

A zero digit count falls back to 6 digits; a zero TOTP period falls back to 30
seconds. Values outside the allowed range are rejected.

The on-device wizard offers a subset of these: digits 6/7/8, algorithm SHA1 /
SHA256 / SHA512 (SHA1 / SHA256 for CR), and period 30 s or 60 s. The serial
interface accepts any value inside the limits above.

## Capacity

The 2FA module owns 100 secure-element R-Memory slots (slots 31 to 130), so up
to 100 OATH accounts can be stored.

## Adding an account

There are two ways to add an account: on the badge itself or over the serial
console.

### On the badge

Open the 2FA app from the main menu and select **Add Account**. The wizard walks
through these steps:

1. **Type**: TOTP, HOTP or CR.
2. **Account Name**: the label shown in the list (up to 64 characters; for
   TOTP and HOTP the issuer, a `:` and a period other than 30 s written as
   `<seconds>/` count toward the same 64).
3. **Secret (Base32)**: the shared secret, Base32-encoded.
4. **Issuer (optional)**: up to 32 characters, only for TOTP/HOTP (skipped
   for CR).
5. **Digits**: 6, 7 or 8 (only for TOTP/HOTP).
6. **Algorithm**: SHA1 / SHA256 / SHA512 (SHA1 / SHA256 for CR).
7. **Period**: 30 s or 60 s (TOTP only).

For CR entries the wizard instead asks for a **Touch confirm** choice and a
**USB slot 2** designation (see below).

Text is entered with the T9 input view. The name and secret are both required;
an empty name or secret aborts the save.

### Over the serial console

Connect at 115200 baud and use the `TOTP` command group (the serial path is
PIN/AUTH-gated):

```text
TOTP ADD <type> <name> <secret> [issuer] [digits] [period] [algo] [counter]
TOTP LIST
TOTP GET <index>
TOTP DEL <index>
```

- `<type>` is `totp`, `hotp` or `cr`.
- `<secret>` is the Base32 secret.
- `<algo>` is `sha1`, `sha256` or `sha512` (default `sha1`).
- `[digits]`, `[period]` and `[counter]` are plain decimal numbers. Any other
  type or algorithm word, or a number with extra characters, is rejected.
- `[counter]` sets the initial HOTP moving factor (ignored for TOTP).
- In `<name>` and `[issuer]`, use `\ ` (backslash space) to embed a literal space.

`TOTP GET <index>` prints the current code. For HOTP it also advances and
persists the counter.

## Viewing codes

Select an account from the list to open the code view.

- **TOTP** shows the current code in large digits with a progress bar and a
  remaining-seconds countdown for the current step. The code refreshes once per
  second. Next to the countdown, "Clock set" names the local date and time the
  clock was last set (by hand or over NTP), so an unexpected time change shows.
- **HOTP** shows the code for the current counter value and the counter that
  produced it. Opening the view consumes and persists one counter step, so a
  new account shows the code for counter 0 first. **Next code** in the context
  menu (<kbd>3</kbd>) advances to the next code (one more counter step).
- **CR** entries have no displayable code; they are answered over a transport
  (see below).

If a USB keyboard is connected, press <kbd>Y</kbd> to type the displayed code on
the host. Press <kbd>3</kbd> for the context menu: **Edit** opens the entry in
the edit wizard, and for HOTP **Next code** advances the counter. <kbd>N</kbd>
goes back.

Editing never shows the stored secret: the secret step starts empty, and
leaving it empty keeps the stored secret. Type a new secret only to replace it.

## TOTP needs a valid clock

TOTP codes depend on the system time. The badge treats the clock as valid once
it is set: it was not earlier than the firmware build date at boot, or it was
set since (see [WiFi & time](/guide/wifi-time/)). While the clock is unset,
TOTP entries show
a "Time not set" message and dashes instead of a code; HOTP entries are
unaffected because they do not use the clock.

## Challenge-response (CR) entries

A CR entry stores an HMAC key and answers a raw `HMAC(secret, challenge)`
request without truncation. The response is 20 bytes for SHA1 or 32 bytes for
SHA256.

CR requests can be served over three paths:

- **Serial**: `CHALRESP <name> <hex-challenge>` computes the response for the
  named CR entry and prints it as hex. This path is AUTH-gated and does not ask
  for touch confirmation.
- **BLE**: a GATT service accepts a challenge and notifies the response. The
  characteristics require an encrypted link, so the host pairs first, and the
  host subscribes to the response before it writes a challenge. A challenge
  from any other link, also from a known badge, is ignored. The
  badge turns Bluetooth on at boot for this service only while at least one CR
  entry exists.
- **USB OTP HID**: a Yubico-style slot-2 responder (requires the separate USB
  OTP HID module; see the developer protocol page).

The BLE and USB OTP HID paths do not answer while the badge is locked.

### Per-entry touch confirmation

When you add a CR entry you can set **Touch confirm** to *Required*. When
required, the badge shows an on-device confirmation prompt before releasing the
response over the BLE and USB transports; the request is only answered after you
confirm. The serial `CHALRESP` path does not apply this gate.

### ykman over CCID

`ykman` finds a smart card on its own only when the reader is named like a
YubiKey. The badge keeps its own reader name, `CDC BadgeV1`, so every `ykman`
command needs `--reader "CDC BadgeV1"`. `--reader` matches any part of the
name, ignoring case; pcscd on Linux appends numbers. An alias saves typing:

```sh
alias ykbadge='ykman --reader "CDC BadgeV1"'
ykbadge info
ykbadge oath accounts list
```

`ykman` 6 has no `--reader` and finds the badge without it. See
[Using ykman](/guide/ykman/).

### OATH over CCID while locked

With an access key (password, `ykman --reader "CDC BadgeV1" oath access change`) the CCID (YKOATH)
interface works while the badge is locked: VALIDATE with the password
authorizes codes and changes as usual. Without an access key the locked badge
answers only SELECT, LIST and SEND REMAINING. `RESET` is always refused while
the badge is locked. After 5 wrong passwords on the locked badge, `VALIDATE` is
refused as well until you unlock the badge; a correct password starts the count
again. A refused command is answered with `6985` (see
[Lock screen & PIN](/guide/lock-and-pin/#smartcard-fido2-and-challenge-response-while-locked)).
A slot the badge cannot read stays; the badge then shows a failed deletion with the number of such slots, while the host sees a completed reset. On the unlocked badge `RESET` (`ykman --reader "CDC BadgeV1" oath reset`) asks for a confirmation on the
badge (<kbd>Y</kbd> within 15 seconds, else `6985`) and removes every TOTP and HOTP account and the access key, and gives the
applet a new device ID; if an account cannot be erased, the access key stays; challenge-response entries are not OATH accounts and
stay.

Setting the first access key asks **Let the computer set an OATH password?** on
the badge, because that password opens the accounts on the locked badge too.
Changing or removing it needs the current password and no confirmation. `ykman`
waits for the answer in all these cases.

Over CCID an account is identified by issuer and name together: adding
`GitLab:alice` next to `GitHub:alice` creates a second account, adding
`GitHub:alice` again replaces the first one in place. A rejected add (for
example 9 digits) leaves an existing account unchanged. Names are limited as on
the badge: the YKOATH name (`[period/]issuer:name`) has at most 64 characters,
the issuer at most 32.

Before a computer deletes, replaces or renames an account, the badge asks with the
name of the account: **Delete 2FA account GitHub:alice?**, **Replace 2FA account
GitHub:alice?** or **Rename GitHub:alice to GitHub:bob?**. Each account asks on its
own. <kbd>N</kbd> or 15 seconds without an answer change nothing and answer `6985`.
Adding a new account asks nothing, and the menus of the badge keep their own
questions.

With an access key (password) set, one `SELECT` allows two password attempts, so
the right password works directly after an outdated remembered one. Further
attempts need a new `SELECT`.

An account the badge refuses (a period outside 15 to 300 seconds, 9 digits, a
secret above 64 bytes) answers `6A80`, a full store `6A84`. A storage or secure
element error answers `6F00`, never `6581`: `ykman` takes `6581` as a broken
account and deletes it. `CALCULATE ALL` leaves out an account the badge cannot
read and answers the codes of all others; the badge shows a failed code, and the
account stays in the list.

### Touch-required codes over CCID

A TOTP or HOTP account stored with the touch property (for example
`ykman --reader "CDC BadgeV1" oath accounts add --touch`) is not computed silently over the CCID
(YKOATH) interface. `CALCULATE ALL` lists it with the touch tag instead of a
code, and a single `CALCULATE` for it shows a confirmation prompt on the badge
that names the account and waits for the answer. The prompt takes <kbd>Y</kbd> only
after one second on the display and does not open over a PIN entry. <kbd>Y</kbd> releases
exactly one code of that account; <kbd>N</kbd> or 15 seconds without an answer
release nothing and answer `6982` (`ykman`: "Touch account timed out!").

### USB slot 2 designation

A CR entry can be designated as the single **USB slot 2** responder. The USB OTP
HID transport answers with whichever entry carries this designation. Designating
a new entry, on the badge or by restoring a backup, clears the designation from
any previous one, so exactly one entry is ever the USB responder.

:::note
The USB OTP HID module that consumes the USB-slot-2 entry is disabled by default
and must be enabled separately. Its challenge-response is SHA1-only. See the
[Yubico-style OTP HID challenge-response](/dev/proto/otp-hid-cr/)
protocol page.
:::

An entry always hashes the full 64-byte block. A key that `ykman` wrote to a
YubiKey answers shorter challenges the same way only in an
[OTP slot](#yubico-otp-slots). Without a designated entry, OTP slot 2 answers for
USB slot 2.

## Yubico OTP slots

`ykman otp` programs two slots on the badge, like those of a YubiKey (see
[Using ykman](/guide/ykman/#otp-slots)). A slot with a Yubico OTP, a HOTP or a static
password appears below the accounts in the 2FA app, for example
**OTP 1: Yubico OTP**. Open the row with <kbd>Y</kbd> and the badge types it on the
host. A slot with a challenge-response key has no row.

## PIV identity for age and SOPS

The badge's PIV applet can hold an age identity for `age` and `sops`. See
[Encrypt files with age and SOPS](/guide/age-sops/).
