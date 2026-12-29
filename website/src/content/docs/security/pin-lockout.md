---
title: PINs & lockout
description: The badge PIN with its rate-limiting recovery timer, versus the OpenPGP card PINs (PW1 user / PW3 admin) with smartcard-style lockout.
sidebar:
  order: 4
---

The badge has two independent PIN systems with **different lockout behaviour**.
Confusing them is the most common source of "did I just brick my badge?"
worries, so this page keeps them strictly apart.

- The **badge PIN** unlocks the device UI and the serial console. Its lockout
  is a temporary **rate limit** that recovers automatically.
- The **OpenPGP card PINs** (PW1 / PW3) follow **smartcard semantics**: their
  retry counters are persistent and reaching zero blocks the PIN until it is
  reset.

PIV uses the badge PIN. Only if you choose an own PIV PIN with a PUK
(**Settings ▸ PIV PIN**), PIV has PINs of its own with smartcard semantics, see
[PIV smart card](/dev/proto/piv/#own-pin-and-puk).

The badge PIN and the card PINs are managed by `PinManager`. Secure-element R-Memory slot 0 holds a
random device secret, written once when the first badge PIN is set and never
rewritten. The PIN record (badge-PIN, OpenPGP PIN and duress PIN verifiers,
all retry counters, the minimum badge-PIN length and a required badge-PIN
change from CTAP2 `setMinPINLength`) is one NVS blob. Every verifier is an HMAC with the device
secret over the PIN hash. See [Storage and its states](#storage-and-its-states).

:::note[The two PIN-hash forms are protocol-driven, not an inconsistency]
The badge PIN (which doubles as the FIDO2 CTAP2 ClientPIN) is checked as
`LEFT(SHA-256(PIN), 16)` and stored as an HMAC of that value with the device
secret, while the OpenPGP PW1/PW3 PINs use Iterated+Salted S2K.
This is dictated by the external protocols: CTAP2 ClientPIN transmits exactly the
first 16 bytes of `SHA-256(PIN)`, so the authenticator can only compare that
value, whereas the OpenPGP card advertises a KDF-DO and receives an S2K hash. The
duress PIN is internal-only and also uses S2K. Both forms are stored only as an
HMAC with the device secret. See
[ADR-0004](/dev/adr/0004-two-kdf-pin-hashing/).
:::

## Badge PIN

| Property | Value | Source |
| --- | --- | --- |
| Length | 4-8 digits, digits only | `PinManager.h` `BADGE_PIN_MIN`/`MAX`; `PinManager.cpp` |
| Default | none, set on first use | `PinManager::setInitialBadgePin` |
| Stored as | `HMAC-SHA256(device secret, LEFT(SHA256(PIN), 16))` | `PinManager.cpp` `computeVerifier` |
| Max attempts | 3 on the keypad, 3 remote (`MAX_RETRIES`, separate counters) | `PinManager.h` |
| Comparison | constant-time-style | `PinManager.cpp` `compareHash` |

### How the badge PIN lockout actually works

This section describes the keypad counter; PINs from a computer use their own
counter (see [Keypad and remote attempts](#keypad-and-remote-attempts)).
The remaining attempts and the number of **consecutive lockouts** are part of
the PIN record. Every attempt is stored **before** the comparison, so a
power-cycle cannot give back an attempt. The behaviour is a self-recovering
rate limit whose recovery window grows with every lockout:

1. Each attempt decrements the counter and is stored; the last one also
   increments the lockout count. Only then is the PIN compared.
2. A correct PIN restores the counter to 3, resets the lockout count to 0 and
   restores the remote counter to 3.
3. When the counter reaches zero, the recovery timer starts. A boot with no
   attempt left starts it as well.
4. After the recovery window expires, the counter is restored to 3. The lockout
   count stays until a correct PIN is entered.

The recovery window is `60 s × 2^(lockouts − 1)`, capped at 1024 × 60 s (about
17 hours): 60 s after the first lockout, 2 min after the second, 4 min after the
third, and so on. The PIN record stores the remaining attempts and the lockout
count, but not the elapsed time of the timer. A boot with no attempt left
therefore starts the window again from the beginning, with the full duration for
the recorded lockout count: a reboot never shortens the wait and can lengthen it.

| Consecutive lockouts | Recovery window |
| --- | --- |
| 1 | 60 s |
| 2 | 2 min |
| 3 | 4 min |
| 5 | 16 min |
| 8 | ~2 h |
| 11 or more | ~17 h (cap) |

:::note[Wrong PINs cannot permanently brick the badge PIN]
Reaching zero attempts blocks entry only until the recovery timer expires; then
attempts are restored. The window is capped and never terminal. The verify
path has no debug bypass either, and no command resets the attempt counters;
the recovery is unconditional in source.
A lost PIN record (see [Storage and its states](#storage-and-its-states)) is
the one block that does not recover by waiting.
:::

### Keypad and remote attempts

The badge PIN has two attempt counters. Both are part of the PIN record and
both store an attempt before the comparison.

- **Keypad**: the lock screen, the PIN change view and the FIDO2 approval prompt
  on the badge. Three attempts per window with the recovery timer above.
- **Remote**: every badge PIN sent by a computer or phone: `AUTH` and
  `PIN CHANGE` on the serial console (USB and Bluetooth), PIV `VERIFY` and
  `CHANGE REFERENCE DATA` (`ykman --reader "CDC BadgeV1" piv access change-pin`), and the
  FIDO2 ClientPIN exchange of a browser (PIN token requests and changePIN).
  Three attempts, no timer.

A wrong remote PIN uses a remote attempt only. It never touches the keypad
counter, never starts the recovery timer and never counts toward the lockout
schedule. When the remote attempts are used up, every remote PIN is refused,
the right one included, until the badge PIN is entered correctly on the keypad.
That keypad entry restores both counters; a correct remote PIN restores only the
remote counter. While the keypad counter is empty (recovery timer running),
remote PINs are refused as well.

PIV counts here only while it uses the badge PIN. An own PIV PIN
(**Settings ▸ PIV PIN**) and its PUK have own counters without a timer, see
[PIV smart card](/dev/proto/piv/#own-pin-and-puk).

A computer therefore cannot lock the owner out of the keypad: at worst it uses
up the three remote attempts, and the next unlock on the badge restores them.
After a wrong `AUTH` the serial console reports the remaining remote attempts;
`PIN STATUS` shows both counters. A [duress PIN](/security/duress/) sent with
`AUTH` starts the wipe while remote attempts are left; sent to PIV or FIDO2 it is
an ordinary wrong remote attempt.

Every wrong badge PIN, on any path, also replaces the FIDO2 ClientPIN key
agreement key. A recorded ClientPIN request from the owner's computer therefore
stops working after the first wrong guess and cannot be replayed to restore the
counter.

### Setting and changing the badge PIN

A badge without a PIN (new, or after a full wipe) asks for the first PIN at the
first unlock request (see [First boot](/start/first-boot/#setting-the-first-pin)).
Change it later from the badge's PIN settings, with `PIN CHANGE` over serial, from a
browser or `ykman` (FIDO2 PIN), or over PIV; all go through `PinManager::changeBadgePin`, which verifies the current PIN
through the retry counter first. A new badge PIN must satisfy the 4-8 digit
rule and, if a [duress PIN](/security/duress/) is armed, must differ from it.

## Storage and its states

| Slot 0 (device secret) | NVS record | State |
| --- | --- | --- |
| empty | ignored | **not provisioned**: no PIN exists, the first one can be set |
| present | readable | **ready** |
| present | missing or unreadable | **locked**: every PIN is blocked, nothing is written; only a full wipe helps |
| chip unreachable or secret unreadable | - | **locked** until the chip answers again |

The PIN entry on the badge names the reason of a block
(`PinManager::getBadgeBlock`): the countdown of the recovery timer,
**Secure element error** for the unreachable chip, or **PIN data lost** for the
missing record. Only in the last state it offers a way out: <kbd>Y</kbd> and a
second confirmation on the keypad run the full wipe (`selfDestruct`, the same
wipe as the [duress PIN](/security/duress/)), after which the badge is not
provisioned and asks for a first PIN. Nothing starts this wipe on its own, and
no host command reaches it. See
[Lock screen & PIN](/guide/lock-and-pin/#pins-blocked-by-the-storage).

There is no default badge PIN and no fallback to one. Setting the first PIN
writes the record first and the device secret second, so an interruption leaves
either a badge without a PIN or a ready badge with the new PIN. Later changes
rewrite only the record; an NVS blob write leaves either the old or the new
record. Without USB power the record is not written below 3.4 V battery voltage
(`IPowerManager::isWriteSafe`): the attempt or change fails before the
comparison and no counter moves.

:::caution[Known limit: counters in plain flash]
The retry counters sit in plain NVS flash. Whoever can write the flash can
restore them and keep guessing on the badge itself; on this board that is
equivalent to the public pairing key, which already gives access to the secure
element. A copy of the record alone does not allow offline guessing: every
verifier in it is an HMAC with the device secret in the chip.
:::

## OpenPGP card PINs (PW1 / PW3)

When the badge is used as an OpenPGP smartcard over USB CCID, it presents the
two standard OpenPGP PINs. These are **separate** from the badge PIN, with their
own values and their own counters.

| PIN | Role | Min length | Max length | Default | Max attempts |
| --- | --- | --- | --- | --- | --- |
| **PW1** | User PIN (sign/decrypt/authenticate) | 6 | 16 | `123456` | 3 (default), 1 to 99 |
| **PW3** | Admin PIN (card management) | 8 | 16 | `12345678` | 3 (default), 1 to 99 |

Both are hashed with OpenPGP **iterated + salted S2K** over SHA-256 with a
per-PIN random 8-byte salt: salt and PIN are repeated until 100000 bytes
(`DEFAULT_ITERATIONS`, the S2K byte count) have been hashed, as required by the
OpenPGP card KDF-DO (see [ADR-0004](/dev/adr/0004-two-kdf-pin-hashing/)), and stored as an
HMAC of that hash with the device secret. The defaults are
set when the first badge PIN is set. They are public, so the card refuses them
with `6985` while the badge is locked.

A computer with the Admin PIN can set the attempts of PW1, PW3 and the Resetting
Code to 1 to 99 (`ykman --reader "CDC BadgeV1" openpgp access set-retries`); a card
reset restores 3.

### Lockout and reset

PW1 and PW3 use **smartcard semantics**: the retry counter is decremented and
persisted **synchronously before** the comparison, so a power-cycle in the
middle of a verify cannot resurrect an attempt. When a counter reaches zero,
that PIN is **blocked**.

- A blocked **PW1** can be unblocked by the **admin (PW3)** via the OpenPGP
  *RESET RETRY COUNTER* command, or by the *Resetting Code* path.
- A blocked **PW3** cannot be unblocked: no command resets the admin PIN's
  counter on its own. The way back is a reset of the OpenPGP card (see below).

:::caution[A blocked PW3 costs the OpenPGP keys]
The *RESET RETRY COUNTER* APDU on this firmware unblocks **PW1** (with admin
authorisation or the Resetting Code). It does not reset **PW3**. Once **both**
PW1 and PW3 are blocked (with PW3 blocked, wrong PW1 entries get there),
the card accepts *TERMINATE DF* without any PIN; otherwise it needs a verified
PW3. Either way the badge asks **Reset all GPG keys?** and waits for
<kbd>Y</kbd>. A following *ACTIVATE FILE* resets the
OpenPGP card: it deletes the OpenPGP keys and card data and sets PW1 and PW3
back to `123456` and `12345678` with 3 attempts each. The badge PIN is not
affected.
:::

The OpenPGP card protocol itself (CCID transport, APDUs, status words) is
covered in the developer protocol docs.

## At a glance

| | Badge PIN | OpenPGP PW1 | OpenPGP PW3 |
| --- | --- | --- | --- |
| Scope | device UI + serial | OpenPGP card user | OpenPGP card admin |
| Length | 4-8 | 6-16 | 8-16 |
| Counter | persistent; keypad self-recovering, remote restored by a keypad unlock | persistent, blocks at zero | persistent, blocks at zero |
| After max attempts | escalating recovery window (60 s, 2 min, 4 min, ... up to ~17 h), then restored | blocked until PW3/RC reset | blocked until an OpenPGP card reset (TERMINATE DF + ACTIVATE FILE), which deletes the OpenPGP keys |
