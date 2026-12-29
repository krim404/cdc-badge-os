---
title: Yubico OTP applet
description: The two OTP slots on the CCID interface that ykman otp programs, their configuration format, counters, and how the badge types them.
sidebar:
  order: 13
---

The 2FA module serves the Yubico OTP application (AID `A0 00 00 05 27 20 01`)
with two slots on the CCID interface. `ykman otp` programs them, `ykman otp
calculate` uses them for challenge-response over the smart card, and
the badge types Yubico OTP, HOTP and static passwords itself. The applet is
`components/mod_2fa/src/OtpApplet.cpp`, the slots are `OtpSlots.cpp`.

```sh
ykman --reader "CDC BadgeV1" otp info
ykman --reader "CDC BadgeV1" otp chalresp --generate 2
```

## Commands

`SELECT` and `INS 03` answer the status. `INS 01` carries the command in P1, P2 is
`00`:

| P1 | Command | Data | Answer |
| --- | --- | --- | --- |
| `01`, `03` | write slot 1, 2 | configuration (52), access code (6) | status |
| `04`, `05` | update slot 1, 2 | configuration (52), access code (6) | status |
| `06` | swap the slots | access code (6) | status |
| `08`, `09` | NDEF | | `6985`: the badge has no NFC |
| `10` | serial number | none | 4 bytes, as in the [device info](/dev/proto/yubico-management/#device-info) |
| `20`, `28` | Yubico OTP challenge to slot 1, 2 | 6 bytes | 16 bytes |
| `30`, `38` | HMAC-SHA1 challenge to slot 1, 2 | up to 64 bytes, filled up with zeros | 20 bytes |

| Status word | Meaning |
| --- | --- |
| `6982` | wrong access code, or slot 1 protects slot 2 |
| `6985` | badge locked, prompt on the badge declined or not answered, no badge PIN set, slot not open for updates or dormant, NDEF |
| `6A80` | malformed configuration, wrong CRC or a static ticket |
| `6A82` | the slot is empty or of another kind |
| `6A84`, `6581` | key store full, storage error |
| `6700`, `6A86` | wrong length, unknown command |

### Status

| Offset | Field |
| --- | --- |
| 0 | version `05 07 04` |
| 3 | programming sequence |
| 4 | touch level, little endian: `01` and `02` slot 1 and 2 in use, `04` and `08` used by touch (all slots that type, and challenge-response with the touch flag), `10` inverted LED |

Hosts take a write as done only when the sequence went up by exactly one, or went
to 0 with both slots empty. The badge keeps the sequence in RAM: `SELECT` sets it
to 1, or to 0 with both slots empty.

## Configuration

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 16 | fixed part: public ID, HOTP token identifier, scan codes 1 to 16 |
| 16 | 6 | private ID, HMAC key bytes 17 to 20 and initial HOTP counter / 16, scan codes |
| 22 | 16 | key, or scan codes |
| 38 | 6 | new access code, zeros for none |
| 44 | 1 | length of the fixed part, at most 16 |
| 45 | 3 | extended, ticket and configuration flags |
| 48 | 2 | zero |
| 50 | 2 | complement of the CRC16 over the bytes before, little endian |

52 zero bytes empty the slot.

| Kind | Flags | Use |
| --- | --- | --- |
| Yubico OTP | none of the others | typed: public ID and 32 modhex characters |
| HOTP | ticket `40` | typed: token identifier and 6 or 8 digits |
| static password | configuration `02` | typed: up to 38 scan codes |
| HMAC-SHA1 challenge | ticket `40`, configuration `22` | answered |
| Yubico OTP challenge | ticket `40`, configuration `20` | answered: an OTP block with the challenge XORed into the private ID |

A static ticket (configuration `20` without ticket `40`) is refused; no `ykman`
command writes one.

- **Access code**: a slot with one changes only with the right code, compared in
  constant time. It does not guard the use of the slot. Swapping needs a code that
  fits both slots; `ykman` sends none, so it cannot swap protected slots.
- **Update** needs the flag `20` in the stored extended flags. It replaces the
  extended flags, the access code, the tab, pause and Enter flags and the pacing. In
  a challenge-response slot the bits of the pacing mean padding and touch; an
  update leaves them, so a computer cannot remove the touch flag from a stored key.
- **Protection of slot 2** (ticket `80` in slot 1): slot 2 changes only when it has
  the flag too.
- **Dormant** (extended `40`): the slot stays programmed and is not used until an
  update clears the flag.
- **`HMAC_LT64`** (configuration `04`, always set by `ykman`): the trailing bytes
  equal to byte 64 are padding and are not hashed. Without it all 64 bytes are.

## Storage and counters

Both slots with their counters are one record in the
[key store](/dev/build-system/#flash-and-partition-layout), sealed with AES-256-GCM.
A swap or a counter step is therefore stored completely or not at all. The slots need
a badge PIN. They are not part of the [backup](/guide/backup-restore/).

| Counter | Stored |
| --- | --- |
| Yubico OTP usage counter | goes up before the first OTP after each start of the badge and after 256 OTPs; the slot stops at `7FFF` |
| Yubico OTP session counter | in RAM, one step per OTP |
| HOTP counter | one step before every code |

A value leaves the badge only after its counter is stored, so none repeats after a
power cut. Writing a slot starts its counters anew; an update keeps them, a swap
moves them along.

## Typing

A slot that types is a row below the accounts of the 2FA app. Only the key press on
that row types; no command of a computer does. The badge uses the
[auto-type](/guide/auto-type/) keyboard: the USB keyboard module, which takes the
place of the smart card interface when no endpoint is free, or the BLE keyboard.

- Modhex, digits, tab and Enter go through the host keyboard layout set on the
  badge, so an OTP arrives correctly on every layout.
- The scan codes of a static password are sent as they are. `ykman` chose them for
  the layout of its option `--keyboard-layout`.
- The pacing flags add 10, 20 or 30 ms to the delay between two keys, the pause flags
  wait half a second. Digits come from the numeric keypad with the extended flag
  `08`.

## Confirmation and lock

A write, an update or a swap asks on the badge before it changes a slot in use:

| Command | Question |
| --- | --- |
| write of 52 zero bytes | **Delete OTP slot 1?** |
| write of a configuration | **Overwrite OTP slot 1?** |
| update | **Change settings and access code of OTP slot 1?** |
| swap with at least one slot in use | **Swap OTP slots 1 and 2?** |

The configuration, the access code and the update flag are checked first, so a command
that cannot succeed asks nothing. Without <kbd>Y</kbd> within 15 seconds the command
answers `6985`; slots and programming sequence stay as they are. Writing an empty slot
asks nothing.

A challenge to a slot with the touch flag asks **Allow challenge-response?** on the
badge. The command waits for <kbd>Y</kbd> for 15 seconds, or for the time set with
`ykman config usb --chalresp-timeout`.

No credential authorizes the use of a slot, so the locked badge refuses everything
but the status and the serial number with `6985`, unless the USB keep-unlocked mode is
active (see [ADR-0018](/dev/adr/0018-applets-work-while-locked/)).

## Slot 2 and the 2FA entries

The OTP slots and the challenge-response entries of the 2FA app are separate. `ykman`
does not see the entries, and nothing is copied between them.

The [USB OTP HID module](/dev/proto/otp-hid-cr/) knows one slot 2:

1. The 2FA entry designated as **USB slot 2** answers, always over all 64 bytes.
2. Without such an entry OTP slot 2 answers, when it holds an HMAC-SHA1 challenge and
   the application is switched on. Its flag `HMAC_LT64` applies there too.

A key that `ykman` wrote to a YubiKey gives the same answers in an OTP slot. As a 2FA
entry it gives other answers for challenges below 64 bytes, because the entry hashes
the padding.
