---
title: Yubico-style OTP HID challenge-response
description: The HMAC-SHA1 challenge-response feature-report protocol emulated by the USB OTP HID module.
sidebar:
  order: 10
---

The `mod_otphid` module emulates the device side of a YubiKey slot-2 HMAC-SHA1
challenge-response exchange over a USB HID feature-report channel. The HMAC
itself is delegated to the 2FA module's `IChallengeResponder` service; this
module is transport only and never hashes. `ykman` does not use this path; it
reaches the [OTP applet](/dev/proto/yubico-otp/) on the smart card interface.

:::caution[Disabled by default]
`mod_otphid` is **default-disabled** in `main/module_defaults.h`
(`X("mod_otphid", false)`). It must be enabled before it registers a USB
interface.
:::

## USB interface and identity

On start the module acquires the UsbManager **Keyboard** interface slot and
registers a vendor-defined HID interface (HID usage page `0xFF00`, not a typing
keyboard). It presents OnlyKey's VID/PID so host tools recognize a
slot-configured OTP token:

| Field | Value |
| --- | --- |
| VID | `0x1D50` |
| PID | `0x60FC` |
| HID interface protocol | None (vendor-defined) |
| Endpoint / report size | 8 bytes |

The status view labels this identity as `OnlyKey 1D50:60FC`.

Because it takes the single Keyboard HID slot, it is mutually exclusive with
`mod_usbhid`. It also needs a free IN endpoint: with the serial console, FIDO2
and CCID/GPG active, all four are taken. `start()` returns cleanly when the slot
is taken or no endpoint is free.

## Report descriptor

The descriptor declares one 8-byte input report and one 8-byte feature report
under the vendor usage page. All status and challenge-response traffic flows
over the **feature report** channel; the input report mirrors the real device
and is unused for CR.

| HID item | Value |
| --- | --- |
| Usage Page | Vendor-defined `0xFF00` |
| Report Size | 8 bits |
| Report Count | 8 |
| Input | Data, Variable, Absolute |
| Feature | Data, Variable, Absolute |

## Status probe (GET_FEATURE, idle)

While idle, a `GET_FEATURE` request returns an emulated YubiKey status structure
(`status_st`, little-endian) in bytes 1 to 6 of the report, where
`yk_read_from_key` reads it; bytes 0 and 7 are zero:

| Field | Value |
| --- | --- |
| version (major.minor.build) | 2.4.0 |
| pgmSeq | 1 |
| touchLevel | `CONFIG2_VALID` (`0x02`) when USB slot 2 is answered (see [below](#what-answers-for-slot-2)), plus `CONFIG2_TOUCH` (`0x08`) when that needs touch; `0` otherwise |

Slot 2 is the slot host tools probe by default. The main-task tick reads the
configuration from the 2FA module, so the bits follow every change.

### What answers for slot 2

The 2FA entry designated as **USB slot 2** answers over the full 64-byte payload.
Without such an entry slot 2 of the
[Yubico OTP application](/dev/proto/yubico-otp/#slot-2-and-the-2fa-entries) answers,
when it holds an HMAC-SHA1 challenge-response and is switched on; it removes the
padding when its flag `HMAC_LT64` is set. A designated entry always comes first.

## Challenge write (SET_FEATURE)

The host writes a 70-byte Yubico frame as a sequence of 8-byte feature reports.
Each report carries 7 data bytes plus a trailing sequence/flag byte.

Frame layout (`FRAME_SIZE = 70`):

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 64 | payload (challenge) |
| 64 | 1 | slot |
| 65 | 2 | CRC16 (little-endian) |
| 67 | 3 | filler |

Per-report trailing byte:

- Bit 7 (`SLOT_WRITE_FLAG = 0x80`) must be set for a write block; a report
  without it is ignored.
- `DUMMY_REPORT_WRITE = 0x8f` (what `yk_force_key_update` sends) aborts the
  exchange in any phase and clears all CR state.
- The low 7 bits are the block index (0 to 9); the data goes to
  `index * 7` within the frame.
- Block 0 supersedes any half-assembled or stale frame.
- While a touch confirmation is pending, write blocks are ignored.

When all ten blocks have arrived, the frame is validated:

1. **CRC16** over the 64-byte payload only is compared against the transmitted
   CRC stored little-endian after the slot byte. A mismatch resets the state.
2. The **slot byte** must equal `SLOT_CHAL_HMAC2 = 0x38` (slot-2 HMAC
   challenge-response); any other slot resets the state.

A valid frame copies the 64-byte payload as the challenge and moves to the
`PENDING` phase. The frame buffer is wiped after validation.

## CRC16

The CRC is CRC16 ISO13239 (`crc16` in `cdc_core/Crc16.h`):

- Polynomial `0x8408`, initial value `0xFFFF`, reflected, processed LSB-first.
- The frame CRC covers the 64-byte payload.
- The residual check for the response side is the ISO13239 residual `0xF0B8`
  (referenced in the source comment).

## Response computation and touch gate

Crypto and UI run on the main task in `tick()`, never in the TinyUSB callbacks
(which only buffer state).

While `usb_applets_locked()` is true (the badge is locked and the USB
keep-unlocked mode is not active), `tick()` drops a
pending challenge without computing it and the state returns to idle.
Otherwise:

1. On `PENDING`, `tick()` requests the `IChallengeResponder` service and calls
   `challengeResponseUsbSlot()` with the full 64-byte payload. This resolves
   [what answers for slot 2](#what-answers-for-slot-2).
2. The Yubico OTP-HID protocol is **SHA1-only**: the computed digest must be
   exactly 20 bytes. A non-20-byte result (for example a SHA256 entry) is
   rejected and the state returns to idle.
3. The 22-byte response is framed as the 20-byte digest plus a 2-byte CRC. The
   CRC appended is the **one's-complement** of `crc16(digest)`, stored
   little-endian, so the host's residual check over digest+CRC yields `0xF0B8`.
4. The phase moves to `WAITING`.

Touch gating uses the per-entry touch-required flag reported by the responder:

- If touch is required, the badge shows an E-Paper confirmation
  (`mod_otphid.cr_confirm`, "Allow challenge-response?") bound to this
  challenge (`ConfirmView::showPrompt()`). Y, taken only after one second on the
  display, releases the response to `READY`. While a PIN entry or another
  exclusive prompt is open the request is declined. Closing the dialog in any
  other way (N, long N, a dialog replacing it) declines and the state returns
  to idle. Without a decision the request expires after 15 seconds and the
  dialog is removed.
- If touch is not required, the response is released immediately.

## Readback (GET_FEATURE, busy)

The trailing byte follows `yk_wait_for_key_status` and
`yk_read_response_from_key` in `ykcore.c`:

| Phase | Frame | Trailing byte |
| --- | --- | --- |
| `PENDING` (computing) | status structure | `0x00` (host keeps polling) |
| `WAITING` (touch) | zeroed | `RESP_TIMEOUT_WAIT_FLAG = 0x20` with the seconds left in the low 5 bits |
| `READY`, data | next 7 response bytes | `RESP_PENDING_FLAG = 0x40` with sequence 0, 1, 2, 3 |
| `READY`, end | zeroed | `RESP_PENDING_FLAG` with sequence 0 |

The four data reports carry the 22 response bytes (the last one is padded with
zeros, 28 bytes in all, as `ykcore.c` expects). The end report returns the
state to idle and wipes the response. A response that is not read within
2 seconds expires. `RESP_TIMEOUT_WAIT_FLAG` makes a host that may block extend
its wait; a host that may not block aborts with `0x8f`.

Every CR state is also cleared when the USB host goes away (module
`onUsbDisconnect`) and when the interface is registered or unregistered.

## KeePassXC / ykchalresp compatibility

The module header and source state that this implements the device side of the
YubiKey slot-2 challenge-response that KeePassXC / ykchalresp speak over the OTP
HID feature-report channel, and that KeePassXC uses a fixed 64-byte challenge
input (which is why a 2FA entry hashes the full 64-byte payload). The protocol references
cited in the source are the `yubikey-personalization` (`ykdef.h`, `ykcore.c`)
and `yubico-c` (`ykcrc.c`) projects.

## GAPs

- **Host-side verification.** Compatibility with KeePassXC / ykchalresp /
  ykinfo is asserted by the source comments and the emulated VID/PID + status
  structure; this page does not include an observed end-to-end test capture.
- **`isConnected()` semantics.** `isConnected()` returns true once the interface
  is registered and `usb_hid_ready()` reports ready; the exact host-enumeration
  condition behind `usb_hid_ready()` is outside `mod_otphid` and not documented
  here.
- **Input report use.** The descriptor declares an 8-byte input report that the
  source describes as mirroring the real device and unused for CR; no behaviour
  is defined for it in this module.
