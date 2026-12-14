---
title: Bluetooth
description: Enabling Bluetooth, pairing a host from either side, managing bonded devices, BLE serial, the BLE keyboard, scanning and the beacon for badge-to-badge transfer.
sidebar:
  order: 8
---

The badge has a single Bluetooth Low Energy (BLE) controller that several
features share: the **BLE keyboard** (auto-type), badge-to-badge **transfer**
(the beacon, used by [vCard exchange](/guide/vcard/)), and the **BLE serial**
console. They all run on top of the same controller, so turning Bluetooth on or
off affects all of them at once.

You reach everything from **Settings → Bluetooth**. The menu has these rows,
in this order:

1. **Bluetooth: on** / **Bluetooth: off**: the Bluetooth switch.
2. **Pair device**: pairing mode, see below.
3. **Paired devices**: the bonded hosts; select one to forget it.
4. **BLE serial: on** / **BLE serial: off**: the BLE serial console switch.
5. **Beacon**: the beacon for badge-to-badge transfer.
6. **BLE Keyboard**, while the BLE keyboard module runs (see
   [Auto-type](/guide/auto-type/)).
7. **Scan Devices**: a scan for nearby Bluetooth devices.
8. **Details**: address, connection and advertised name.
9. **Forget all bonds**: deletes every bond after a confirmation.

## Turning Bluetooth on and off

The first item in the Bluetooth menu toggles the controller. When it is on the
row shows a `*` marker and reads **Bluetooth: on**; when off it reads
**Bluetooth: off**. The **Bluetooth** entry in Settings shows the same `*`.
While Bluetooth is off, the **Paired devices**, **Scan Devices** and
**Forget all bonds** rows are disabled.

Some features turn Bluetooth on by themselves when you start them:

- Entering **Pair device** enables the controller if it was off.
- Switching **BLE serial** on enables the controller if it was off.
- Enabling the **beacon** (for badge-to-badge transfer) enables the controller
  if it was off.

## Pairing a host

A host can start the pairing from either side:

- **From the host.** While Bluetooth is on, the badge is always discoverable
  and connectable: it advertises its name, so it appears in the Bluetooth
  settings of a computer or phone (on a Mac under **Nearby Devices**). Start
  the pairing there. This is the way for the BLE serial console.
- **From the badge.** Select **Pair device** to open pairing mode. The screen
  shows the badge's advertised name; while the BLE keyboard module runs, it
  makes the badge advertise as a keyboard at the fast rate, so the host finds
  it quickly. While the screen is
  open the badge stays awake; after 5 minutes without a key press it locks like
  any other screen, which also ends pairing mode. The screen shows
  **Waiting for device...** until a host connects, then **Connected**. Press
  <kbd>N</kbd> to leave pairing mode.

The advertised name is **CDC Badge** until the beacon is switched on; from
then until the next restart it is the beacon name (see
[the beacon](#the-beacon-badge-to-badge-transfer)). The lock screen name is
never advertised.

Whoever starts it, every pairing waits for your confirmation on the badge, as
described below; the badge never accepts a pairing on its own. When the badge
cannot show the prompt (another pairing prompt is open, or a PIN entry), it
rejects the pairing.

On an unlocked badge, accepting a pairing prompt needs no PIN. On a locked
badge the prompt still appears over the lock screen, as for a WebAuthn request;
<kbd>Y</kbd> then opens the PIN entry, and the pairing is accepted only after
the PIN is correct and while the host still waits for it.

### Confirming the code (numeric comparison)

Pairing uses **numeric comparison** with a host that has a display. When the
host requests it, the badge shows a six-digit confirmation code. Check that it
matches the code shown on the host, then:

- <kbd>Y</kbd> accepts the pairing.
- <kbd>N</kbd> rejects it.

If you do nothing, the prompt rejects automatically after a timeout (30 seconds).
Closing the prompt in any other way, for example with a long press of
<kbd>N</kbd>, rejects it as well. When the host cancels the pairing or
disconnects, the prompt closes by itself.

### Typing the code on the host (passkey entry)

A host with a keyboard but no display pairs with **passkey entry**. The badge
shows a random six-digit passkey with the hint **Type it on the device, then
Y**. Type the passkey on the host, then press <kbd>Y</kbd> on the badge;
<kbd>N</kbd> rejects the pairing and disconnects the host. Timeout, closing and
the locked badge work as for numeric comparison.

### One request at a time

The badge handles one pairing request at a time. While a prompt is open, or a
pairing accepted on the locked badge waits for the PIN, every further request
is rejected. The answer belongs to the request it was given for: if that host
disconnects or its pairing ends, a later request is never accepted by it.

The prompt counts only keys pressed after it is fully drawn. A key that was
already pressed when the request arrived is discarded, and a key still held
counts only after you release it. A request that arrives while a PIN entry is
open is rejected without a prompt; start the pairing again on the host. The
same applies to the prompt for an incoming badge-to-badge transfer.

Pairing requires LE Secure Connections (Bluetooth 4.2 or later). A device
that supports only legacy pairing cannot pair with the badge.

Every encrypted link to the badge must be MITM-authenticated. A peer that
offers only "Just Works" pairing (no display, no keyboard) is disconnected as
soon as encryption comes up, its bond is deleted, and the pairing is reported
as failed.

Data the badge sends on its own (keystrokes of the BLE keyboard, BLE serial
console output, 2FA challenge-response answers) goes only to a paired device
that is connected over such an encrypted, MITM-authenticated link and has
subscribed to it. Other connections do not change the recipient: if an
unpaired device connected first, the keystrokes still go to the paired host.

:::caution[Limit: unpaired devices can subscribe]
Any device in range can connect without pairing and enable notifications on
these characteristics. It receives no data. Badge-to-badge transfer keeps its
offer, accept and decline signalling unencrypted by design (see the
[message-transfer protocol](/dev/proto/message-transfer/)); the transferred
data needs the encrypted link.
:::

The badge holds up to two Bluetooth connections and stays discoverable while
one of them is free, also while a device is connected. A device connected
without encryption is disconnected after 40 seconds without any activity on
the link (no read, write, subscription or notification). It stays connected
while the badge waits for you to confirm its pairing and while the link
carries a badge-to-badge transfer, also one that waits behind another.

:::note
This is the same numeric-comparison confirmation that badge-to-badge transfer
uses, just initiated by a host instead of another badge.
:::

## Paired devices (bonds)

Select **Paired devices** to list the hosts the badge has bonded with. Each row
shows the device's identity address and whether it is `pub` (public) or `rnd`
(random); a connected device is marked with `*`.

The badge keeps at most **5** bonded devices. Pairing another device replaces
the oldest bond.

To remove a single bond, select it and confirm **Forget this device?**. To wipe
every bond at once, use **Forget all bonds** from the Bluetooth menu and confirm.
Both need Bluetooth to be on. A forgotten device that is connected is
disconnected at once.

A bonded device cannot pair again while the badge keeps its bond: the badge
ignores the request. If a host lost its pairing (for example after you removed
the badge on the host), forget the device on the badge first, then pair anew.

## Scanning for nearby devices (Scan Devices)

**Scan Devices** runs an 8-second BLE scan and lists what it finds, sorted by
signal strength (strongest first). Each row shows a signal-bar icon, the device
name and its RSSI in dBm.

Devices that do not advertise a name initially show their MAC address. While the
results are on screen the badge tries, one device at a time, to connect and read
each unnamed device's GATT *Device Name*, then updates the row in place. This is
read-only: it does not pair with or bond to the scanned devices.

## The beacon (badge-to-badge transfer)

The badge-to-badge transfer **beacon** has its own submenu, **Settings →
Bluetooth → Beacon**. When on, the badge advertises the message-transfer service so other
badges can find it and send it a contact card or other typed payload. The beacon
keeps advertising while you scan and resumes automatically after a transfer, so
the badge stays discoverable without a manual reset. While nothing else uses
Bluetooth the beacon advertises at a slow rate to save power, and at a fast rate
while you scan or transfer (see
[Bluetooth advertising](/guide/power-sleep/#bluetooth-advertising)).

The beacon submenu has three items:

- **Beacon** toggle (on/off): shows **Beacon: on** (with a `*` when actively
  advertising) or **Beacon: off**.
- **Beacon name**: the name other badges see. It is **Badge** on every badge
  until you enter your own; the badge name from the lock screen is never
  advertised. An empty entry restores **Badge**. Every scanner in range can
  read this name together with the badge's fixed Bluetooth address, so enter
  only a name you want to share.
- **Beacon scan**: a read-only scan that continuously lists other badges
  advertising the transfer service, with their signal strength. It runs as a
  multi-role scan: the badge keeps advertising its own beacon while scanning, so
  two badges with the scan open still discover each other. The list updates live
  as badges come and go, and shows **Searching for badges...** while none are in
  range.

Every transfer confirms the numeric-comparison code, and a transfer never
adds the other badge to **Paired devices**: its pairing ends with the
connection. Some transfers, such as a back-and-forth messenger, remember the
other badge for the current session: your badge then accepts that badge's
transfers without the consent prompt, the code still appears. Your badge skips
its prompt only for badges it has sent to itself; another badge cannot switch
the prompt off, and a locked badge always asks. This trust lasts only until the
badge reboots.

While a transfer runs, a host that pairs with the badge is not remembered:
pair it again after the transfer.

See [vCard exchange](/guide/vcard/) for the full send/receive flow, and the
developer page [cdc_msg message-transfer protocol](/dev/proto/message-transfer/)
for the wire details.

## Details

**Details** shows a read-only summary: whether Bluetooth is ON or OFF, the
badge's MAC address, whether a device is connected (with the connected RSSI in
dBm), and the badge's advertised name.

## Features that use Bluetooth

- **BLE keyboard** for [auto-type](/guide/auto-type/): pair via **Pair device**.
  Its settings are under **Settings → Bluetooth → BLE Keyboard** while the
  `mod_blehid` module runs.
- **Badge-to-badge transfer** (the beacon): used by
  [vCard exchange](/guide/vcard/).
- **BLE serial** console. One switch turns it on and off: the
  **BLE serial** row of the Bluetooth menu. It is the state of the
  `mod_ble_serial` module, so **Expert → Modules** and the serial command
  `MODULE ENABLE mod_ble_serial` / `MODULE DISABLE mod_ble_serial` show and
  change the same switch. It is off by default and survives a restart. While
  it is on, the badge advertises at the fast rate. Its characteristics require
  an encrypted, paired link: pair the computer or phone first (numeric
  comparison), for example from the host's Bluetooth settings. An unpaired connection
  receives no console output and its writes are rejected. The console belongs
  to one connection: the first paired device that subscribes to the console
  output and then types. Input from every other connection is dropped, and
  output goes to that device only. When it disconnects, its typed input and its
  session are discarded; after a reconnect, send `AUTH` again. Other Bluetooth
  connections coming and going (a keyboard host, a vCard transfer) do not
  affect the console. The serial `AUTH` session is per transport:
  authenticating over USB does not authenticate the BLE console, and the PIN
  typed after `AUTH` is echoed as `*`.
