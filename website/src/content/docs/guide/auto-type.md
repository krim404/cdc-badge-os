---
title: Auto-type via HID keyboard
description: Type passwords and 2FA codes from the badge as a keyboard over BLE or USB.
sidebar:
  order: 6
---

The badge can act as a keyboard and type stored data into a connected device.
This is used to type a stored password from the
[password vault](/guide/password-vault/) and to type a 2FA code
from the 2FA menu. Two transports provide the keyboard: Bluetooth (BLE HID) and USB.

The **Type** action and the 2FA menu use the USB keyboard while its module runs,
otherwise the BLE keyboard. A keyboard module that is disabled or stopped types
nothing.

## BLE keyboard (default)

The Bluetooth keyboard module (`mod_blehid`) is **enabled by default**. It
advertises the badge as a HID keyboard (the standard HID over GATT service) and
delivers keystrokes only to a paired host that is connected over an encrypted,
MITM-authenticated link and has subscribed to the keyboard input. Until such a
host is connected, the keyboard counts as not connected, even if other devices
are. See [Bluetooth](/guide/bluetooth/). It does not use a USB
interface slot, so it works alongside the USB FIDO2 and GPG functions.

To use it, open **Settings &rarr; Bluetooth &rarr; BLE Keyboard**:

| Menu item | Action |
|-----------|--------|
| Status | Show connection state and the selected Unicode method. |
| Start / Stop Advertising | Make the badge discoverable as a keyboard, or stop. |
| Unicode Method | Choose how non-ASCII characters are typed (see below). |
| Disconnect | Disconnect the current host (only when connected). |

Pair from the host's Bluetooth settings while the badge is advertising. Once
connected, open a password entry and press <kbd>Y</kbd> to type it, or use the
2FA menu to type a code.

## USB keyboard

The USB keyboard module (`mod_usbhid`) is **disabled by default**. When enabled
and started, it registers a USB HID keyboard interface and takes precedence over
the BLE keyboard for as long as it runs. When it stops, typing goes to the BLE
keyboard again, if that module runs.

Its menu lives under **Settings &rarr; USB &rarr; USB Keyboard**:

| Menu item | Action |
|-----------|--------|
| Status | Show whether the interface is active, waiting for the host, or connected. |
| Unicode Method | Choose how non-ASCII characters are typed (see below). |

### USB interface budget

The badge enumerates as a single composite USB device. The chip offers four IN
endpoints besides the control endpoint. The serial console (CDC) takes two of
them, every other USB interface one:

| Module | USB interface | Default |
|--------|---------------|---------|
| FIDO2 | FIDO2 / U2F HID | enabled |
| GPG | OpenPGP smartcard (CCID) | enabled |
| USB keyboard (`mod_usbhid`) | USB keyboard | disabled |
| OTP HID (`mod_otphid`) | Yubico OTP challenge-response | disabled |
| USB storage (`mod_msc`) | Mass storage | disabled |

With the default set (serial console, FIDO2 and GPG) all four IN endpoints are
in use. Starting the USB keyboard then removes the smartcard (GPG, PIV, OATH)
from the bus for as long as the keyboard module runs and brings it back when
the module stops. The OTP HID module and USB storage do not borrow; they fail
with "No free USB slot" until an endpoint is free. Disable another USB module
under **Settings &rarr; Expert &rarr; Modules** or over serial
(`MODULE DISABLE <name>` / `MODULE ENABLE <name>`), or turn off the serial
console.

:::note
The USB keyboard and the OTP HID module share the same interface slot and cannot
run at the same time. Toggling USB modules re-enumerates the device; replug the
USB cable if the host does not pick up the new configuration.

The USB keyboard speaks the HID report protocol only. Firmware setup screens and
boot loaders that accept only boot-protocol keyboards do not see it.

The BLE keyboard uses **no** USB interface slot, so it is unaffected by the USB
budget.
:::

## Unicode method

Both keyboards offer the same setting for how non-ASCII characters (for example
accented letters) are typed. The default is **ASCII only**.

| Method | Behaviour |
|--------|-----------|
| ASCII only | Fallback transliteration (for example `ae`, `oe`, `ue`). Works everywhere. |
| Windows (Alt+Numpad) | Alt + numeric-keypad code sequences. |
| Linux (Ctrl+Shift+U) | Ctrl+Shift+U hex entry. |
| macOS (limited) | Same as ASCII only: transliteration, no Option-key sequences. |

Pick the method that matches the operating system you are typing into. If in
doubt, **ASCII only** is the safe choice for passwords made of plain ASCII
characters.

## Typing a password

1. Connect a keyboard transport (pair over BLE, or enable and connect the USB
   keyboard).
2. Open the [password vault](/guide/password-vault/) and select an entry.
3. In the detail view, press <kbd>Y</kbd> to type the password into the focused
   field on the connected device.

If no keyboard is connected, the detail view offers no Type action. If the
keyboard goes away before you press <kbd>Y</kbd>, the badge shows "No keyboard
connected"; if typing fails, it shows "Typing failed".
