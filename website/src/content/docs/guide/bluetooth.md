---
title: Bluetooth
description: Enabling Bluetooth, pairing a host from either side, managing bonded devices, connecting an external keyboard, BLE serial, the BLE keyboard, scanning and the beacon for badge-to-badge transfer.
sidebar:
  order: 8
---

The badge has a single Bluetooth Low Energy (BLE) controller that several
features share: the **BLE keyboard** (auto-type), badge-to-badge **transfer**
(the beacon, used by [vCard exchange](/guide/vcard/)), the **BLE serial**
console and **client devices** such as an external keyboard. They all run on top of the same controller, so turning Bluetooth on or
off affects all of them at once.

You reach everything from **Settings → Bluetooth**. The menu has these rows,
in this order:

1. **Bluetooth: on** / **Bluetooth: off**: the Bluetooth switch.
2. **Make visible**: makes the badge discoverable so a host can pair, see below.
3. **Paired devices**: the bonded hosts; select one to forget it.
4. **Connect device**: pair a device the badge uses, such as a keyboard, see
   [Client devices](#client-devices-connect-device).
5. **Connected devices**: the paired client devices.
6. **BLE serial: on** / **BLE serial: off**: the BLE serial console switch.
7. **Beacon**: the beacon for badge-to-badge transfer.
8. **BLE Keyboard**, while the BLE keyboard module runs (see
   [Auto-type](/guide/auto-type/)), and **External keyboard layout**, while
   the keyboard client module runs.
9. **Scan Devices**: a scan for nearby Bluetooth devices.
10. **Details**: address, connection and advertised name.
11. **Forget all bonds**: deletes every bond after a confirmation.

## Turning Bluetooth on and off

The first item in the Bluetooth menu toggles the controller. When it is on the
row shows a `*` marker and reads **Bluetooth: on**; when off it reads
**Bluetooth: off**. The **Bluetooth** entry in Settings shows the same `*`.
While Bluetooth is off, the **Paired devices**, **Connect device**,
**Connected devices**, **Scan Devices** and **Forget all bonds** rows are
disabled.

The status bar shows the Bluetooth rune, struck through while Bluetooth is
off. On the [unlocked screen](/guide/lock-and-pin/#the-unlocked-screen) the
rune can be selected: <kbd>Y</kbd> on it opens a menu with
**Bluetooth: on** / **Bluetooth: off**, **Make visible** and
**Paired devices**, which act as the same rows here. The beacon icon next to
it opens the beacon menu in the same way.

Some features turn Bluetooth on by themselves when you start them:

- Entering **Make visible** enables the controller if it was off.
- Switching **BLE serial** on enables the controller if it was off.
- Enabling the **beacon** (for badge-to-badge transfer) enables the controller
  if it was off.

## Pairing a host

A computer or phone pairs only while the badge is in pairing mode. Outside it
the badge refuses the pairing of a device that connects, without a prompt.
While Bluetooth is on, the badge is always discoverable and connectable: it
advertises its name, so it appears in the Bluetooth settings of a computer or
phone (on a Mac under **Nearby Devices**).

- **Pairing mode.** Select **Make visible** to open pairing mode, then start
  the pairing on the host. This is the way for the BLE serial console. The
  BLE keyboard opens pairing mode as well while it presents the badge as a
  keyboard (`BLEHID START` or its menu), until a new host is paired or the
  badge locks. The screen
  shows the badge's advertised name; while the BLE keyboard module runs, it
  makes the badge advertise as a keyboard at the fast rate, so the host finds
  it quickly. Speech output with `KBD` presents the badge as a keyboard on its
  own only while no host is bonded (see
  [Accessibility](/power/accessibility/)). While the screen is
  open the badge stays awake; after 5 minutes without a key press it locks like
  any other screen, which also ends pairing mode. The screen shows
  **Waiting for device...** until a host connects, then **Connected**. Press
  <kbd>N</kbd> to leave pairing mode.

The beacon is on from the factory, so the advertised name is the beacon name,
**Badge** until you enter your own (see
[the beacon](#the-beacon-badge-to-badge-transfer)). Switching the beacon off
keeps that name until the next restart; a badge that starts with the beacon
off advertises as **CDC Badge**. The lock screen name is never advertised.

Whoever starts it, every pairing waits for your confirmation on the badge, as
described below; the badge never accepts a pairing on its own. The prompt
names what the pairing grants: **Device: keyboard and console access** for a
computer or phone, **Badge: transfer only** for another badge. Reject a prompt
that shows the first line while you exchange data with a badge. When the badge
cannot show the prompt (another pairing prompt is open, or a PIN entry), it
rejects the pairing.

On an unlocked badge, accepting a pairing prompt needs no PIN. On a locked
badge the prompt still appears over the lock screen, as for a WebAuthn request;
<kbd>Y</kbd> then opens the PIN entry, and the pairing is accepted only after
the PIN is correct and while the host still waits for it.

### Confirming the code (numeric comparison)

Pairing uses **numeric comparison** with a host that has a display. When the
host requests it, the badge shows a six-digit confirmation code and asks
**Same code on the other device?** Check that it matches the code shown on the
host, and never type this code anywhere. Then:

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
soon as encryption comes up, and the pairing is reported as failed. The badge
stores a bond only for a pairing you accepted: a refused or unconfirmed one
neither adds, replaces nor deletes a bond or a known badge.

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
without an encrypted, MITM-authenticated link is disconnected after 40 seconds,
whatever it reads or writes in that time. It stays connected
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
the oldest bond. Other badges paired in a transfer are kept apart as
[known badges](#known-badges) and do not count here.

To remove a single bond, select it and confirm **Forget this device?**. To wipe
every bond at once, use **Forget all bonds** from the Bluetooth menu and confirm.
Both need Bluetooth to be on. A forgotten device that is connected is
disconnected at once.

A bonded device cannot pair again while the badge keeps its bond: the badge
ignores the request. If a host lost its pairing (for example after you removed
the badge on the host), forget the device on the badge first, then pair anew.
The same applies to a device that pairs under the address of another bonded
device, a known badge or a client device: that pairing fails.

A client device never counts as a host, also when it connects to the badge by
itself: it receives no keystrokes, console output or 2FA answers. To use the
same device as a host, forget it under **Connected devices** first.

## Client devices (Connect device)

**Make visible** and **Connect device** pair in opposite directions:

| | Make visible | Connect device |
|---|---|---|
| Who uses whom | A computer or phone uses the badge (BLE keyboard for auto-type, BLE serial) | The badge uses the device (an external keyboard) |
| Badge role | Peripheral: the badge advertises, the host connects | Central: the badge scans and connects |
| Listed under | **Paired devices** | **Paired devices** and **Connected devices** |

Both kinds of bond are host bonds: a client device counts against the
5 bonded devices and shows under **Paired devices** too. Each device class has
a driver in a module; the first class is the keyboard (module `mod_blekbd`, on
by default).

### Pairing a keyboard

1. Put the keyboard into pairing mode (often a long press of a Bluetooth or
   connect key).
2. Select **Settings → Bluetooth → Connect device**. The badge scans for
   8 seconds and lists the devices a driver handles, strongest signal first.
   Each row shows the signal bars, the class (**Keyboard**), the name and
   the RSSI. A device shows up when it advertises the keyboard appearance,
   or the HID service without any appearance.
3. Select the keyboard. The badge connects and starts pairing. A keyboard
   pairs with **passkey entry**: the badge shows a six-digit code. Type the
   code on the keyboard and press <kbd>Enter</kbd> there, then press
   <kbd>Y</kbd> on the badge. The badge refuses every other pairing method
   for a keyboard, numeric comparison included. The <kbd>Y</kbd> of
   the badge keypad is always needed: the keyboard itself cannot accept the
   pairing.
4. The badge sets the keyboard up and shows **Device paired**. From now on
   it reconnects the keyboard by itself while the badge is awake.

<kbd>N</kbd> on the **Connecting...** screen, or a held <kbd>N</kbd>,
cancels. A pairing that the badge cannot finish (no keyboard report, link
lost) deletes the new bond again and shows **Pairing failed**.

Only one client device is connected at a time: **Connect device** refuses
with **Disconnect the other device first** while one is connected. The badge
keeps at most **4** client devices; forget one to pair a fifth.

### Connected devices

**Connected devices** lists the paired client devices as *class: name*; the
connected one is marked with `*`. A device whose bond is gone (forgotten
under **Paired devices**, **Forget all bonds** or replaced by a newer bond)
shows **Not paired** as its status and is not reconnected. Select a device for
its actions:

- The first row is its status: **Connected** with the driver's state (for a
  keyboard **Ready (boot)** or **Ready (report)** and the layout),
  **Not connected** or **Not paired**.
- **Disconnect** ends the link and stops reconnecting; **Connect** reconnects
  it again (**Connects when in range**). The choice survives a restart.
- **Forget** disconnects the device and deletes its bond.

A device whose bond is gone must be forgotten and paired again. So must a
keyboard that was paired with another computer meanwhile and lost the
badge's bond.

### Keyboard layouts

**Settings → Bluetooth → External keyboard layout** chooses how the badge
reads the keys. It is its own setting, apart from the layout of the computer
the badge types into, with the same list: **Automatic** (the default: the
keyboard map of the UI language, US without one), **US** or any keyboard map
the badge has (German, Spanish, French, Italian, Polish, see
[Keyboard maps](/power/languages/#keyboard-maps)). A map gives the character
of every key: the German one the umlauts, `ß`, the QWERTZ order and the
<kbd>AltGr</kbd> characters (`@`, `€`, `{`, `[`, `]`, `}`, `\`, `~`, `|`,
`µ`, `²`, `³`), and a comma on the keypad decimal key.
<kbd>Ctrl</kbd>+<kbd>Alt</kbd> counts as <kbd>AltGr</kbd>. The accent keys
(`^`, `´`, `` ` ``) type the sign itself and do not combine with the next
letter. Characters without a
glyph in the badge font (for example `€`) are stored correctly and shown as
`?`. Caps Lock works; its keyboard light does not.

How the keys work in menus and text fields is described under
[Keypad & input methods](/start/keypad-navigation/#external-keyboard).

### Limits

- Bluetooth LE only. Classic Bluetooth (BR/EDR) keyboards do not work.
- The keyboard must pair with LE Secure Connections and a code (passkey or
  numeric comparison). Keyboards that pair without a code ("Just Works") or
  only with legacy pairing are refused.
- Keyboards that report every key as a bit (NKRO) work only if they also
  offer the boot keyboard report, which most do.
- No key repeat: holding a key types it once.
- While the badge tries to reconnect a paired keyboard, it pauses its
  advertising for about 2.5 seconds of every 6, so a host or badge that
  connects to it may take a few seconds longer. Use **Disconnect** for a
  keyboard that stays away for long.
- The keyboard uses one of the badge's two connection slots: a badge
  transfer still works with the keyboard connected, a connected host and a
  keyboard together leave none for a transfer.
- When strangers hold both slots, a connect of the badge (keyboard, transfer,
  **Connect device**) drops the oldest link that is neither encrypted nor
  bonded and carries no accepted transfer. The automatic reconnect of a
  keyboard spares links younger than 10 seconds and, for up to a minute, offers
  that wait for you. A link from the address of a paired device counts as bonded
  only for its first 20 seconds, then it must be encrypted: an address can be
  copied.
- Light sleep drops the link, see
  [Power, battery & sleep](/guide/power-sleep/#external-keyboard).

## Scanning for nearby devices (Scan Devices)

**Scan Devices** runs an 8-second BLE scan and lists what it finds, sorted by
signal strength (strongest first). Each row shows a signal-bar icon, the device
name and its RSSI in dBm of the last packet the scan received. While the scan
runs the badge shows **Scanning...** and stays responsive; <kbd>Y</kbd> or
<kbd>N</kbd> on that message cancels the scan.

Devices that do not advertise a name initially show their MAC address. While the
results are on screen the badge tries, one device at a time, to connect and read
each unnamed device's GATT *Device Name*, then updates the row in place. This is
read-only: it does not pair with or bond to the scanned devices, and a pairing
such a device starts is refused.

## The beacon (badge-to-badge transfer)

The badge-to-badge transfer **beacon** has its own submenu, **Settings →
Bluetooth → Beacon**. The beacon has two independent parts: sending makes the
badge visible to other badges, searching looks for other badges in the
background. Both can be on or off in any combination.

While **Send beacon** is on, the badge advertises the message-transfer service
so other badges can find it and send it a contact card or other typed payload.
The beacon keeps advertising while you scan and resumes automatically after a
transfer, so the badge stays discoverable without a manual reset. While nothing
else uses Bluetooth the beacon advertises at a slow rate to save power, and at a
fast rate while you scan or transfer (see
[Bluetooth advertising](/guide/power-sleep/#bluetooth-advertising)).

The beacon submenu has five items:

- **Send beacon** toggle: shows **Send beacon: on** (with a `*` when actively
  advertising) or **Send beacon: off**. The beacon is on from the factory.
- **Background search** toggle: shows **Background search: on** or
  **Background search: off**; see [Beacon search](#beacon-search) below. It
  is off until you switch it on, and off again after a factory reset.
- **Beacon name**: the name other badges see. It is **Badge** on every badge
  until you enter your own; the badge name from the lock screen is never
  advertised. An empty entry restores **Badge**. Every scanner in range can
  read this name together with the badge's fixed Bluetooth address, so enter
  only a name you want to share. <kbd>Y</kbd> on the beacon step of the
  [setup after the first PIN](/start/first-boot/#setup-after-the-first-pin)
  turns **Send beacon** on and, if a name was entered in that setup, makes it
  the beacon name.
- **Beacon scan**: a read-only scan that continuously lists other badges
  advertising the transfer service, with their current signal strength. It runs
  as a multi-role scan: the badge keeps advertising its own beacon while
  scanning, so two badges with the scan open still discover each other. The list
  updates live as badges come and go: a badge appears when its beacon is heard,
  also when it switches its beacon back on, and leaves the list 12 seconds after
  its last beacon packet, for example when it moves away or switches its beacon
  off. A new beacon name and a signal change of a few dBm show at the next
  update. The list shows **Searching for badges...** while none are in range.
- **Known badges**: the badges your badge has paired with in a transfer, see
  [Known badges](#known-badges) below.

Switching on either toggle while Bluetooth is off switches Bluetooth on. If
Bluetooth does not start, the badge shows **Bluetooth failed, restart**; the
toggle stays on and takes effect after the restart. While
either one is on, the status bar shows the beacon icon (a dot between two pairs
of arcs) next to the WiFi icon.

### Beacon search

While **Background search** is on, the badge looks for other badges that send
their beacon, also while it is locked and in light sleep:

- Every 30 seconds it scans for about 5 seconds. The scans start at the full
  and the half minute of the badge clock, so badges with a set clock search at
  the same moments. The badge's own beacon keeps advertising during the scan.
- A scan is skipped while a transfer runs, while a computer, phone or other
  device is connected over Bluetooth, and while another scan runs (**Beacon
  scan**, **Scan devices** or a plugin). Opening a scan of your own during a
  background scan ends the background scan, so your scan starts as usual.
- A badge counts as new when the badge has not seen it in the last 60 minutes;
  badges are told apart by their fixed Bluetooth address. For every new badge
  the screen shows **Beacon found nearby:** with its beacon name for 30
  seconds, also over the lock screen, and the frontlight blinks three times. A [known badge](#known-badges) shows
  the name your badge stored for it instead; the search does not connect, so
  this name rests on the Bluetooth address alone. <kbd>Y</kbd>, <kbd>N</kbd> or holding
  <kbd>N</kbd> closes it earlier. Several new badges show one after another;
  the alert waits while a question or another message is on screen.
- At most four alerts wait at a time; further new badges are counted but not
  shown. The badge remembers up to 64 badges; when that is full, the badge
  seen longest ago is forgotten and counts as new when it appears again.
- The status bar shows the number of badges seen in the last 60 minutes next
  to the beacon icon; with none seen it shows the icon alone.
- Switching the search off stops it at once and forgets the badges seen.
- A badge that connects during the window, for example a
  [known badge](#sending-to-a-sleeping-known-badge) that sends, keeps the
  badge awake until its transfer ends.

A badge finds another one only while the other one sends its beacon. How fast
that happens:

- If the other badge is awake, within about 30 seconds: it advertises all the
  time, and the searching badge scans every 30 seconds, also from light sleep.
- In light sleep the radio is off. A sleeping badge with **Search for
  beacons** on switches it on only for its own scan, about 5 seconds every 30
  seconds, and advertises at the fast rate during that scan when **Send
  beacon** is on. A sleeping badge with only **Send beacon** on cannot be
  found until it wakes.
- Two sleeping badges that both send and search see each other only when their
  scans overlap. With the clock set on both badges this is the case at every
  scan, so they find each other within about 30 seconds. Without a set clock
  their scans fall at unrelated moments, and it can take many minutes until
  they overlap or one badge wakes.

The search costs some power and changes how the badge sleeps; see
[Beacon search](/guide/power-sleep/#beacon-search).

### Known badges

The first transfer between two badges confirms the numeric-comparison code
on both. Once that transfer succeeds, both badges remember each other as a
**known badge**, with the key of that pairing and the beacon name the other
badge had at that time. A later transfer between them pairs no more and shows
no code: the link is encrypted with the stored key, which proves it is the
same badge. The consent prompt then reads **From (paired):** with the stored
name, and **Current name:** with the beacon name of the offer below it when
that name changed. The send picker lists a known badge under its stored name
too. A badge that is not known keeps **From (unverified):**.
The consent prompt itself stays, unless the session trust below skips it.

Known badges are not hosts: they never appear under **Paired devices**,
never replace one of the 5 bonds there, and never receive keyboard, BLE serial
or other data the badge sends only to a paired host. The badge keeps up to
**32** known badges; a further one replaces the badge whose last transfer is
the oldest. They survive a restart and are erased by a factory reset or the
duress PIN, like the bonds of paired devices.

**Settings → Bluetooth → Beacon → Known badges** lists them, most recent
first, with the stored name and the date of the last transfer (`-` when the
badge clock was not set at that time). Select a badge and confirm **Forget
this badge?** to forget it, or select **Forget all badges** at the end of the
list and confirm. A forgotten badge that is connected is disconnected. This
also works while Bluetooth is off.

#### Sending to a sleeping known badge

The send picker lists the badges in range first. After them it lists the
known badges your badge has seen in the last 60 minutes (in a scan, by the
background search or in a transfer) that are out of range now, marked
**asleep**. Known badges not seen for 60 minutes stay under **Known badges**
but are not offered.

Picking an asleep badge, or a plugin sending to the address of a known badge,
waits up to 35 seconds for that badge to advertise; the progress screen shows
**Waiting for badge...**, and <kbd>N</kbd> or holding <kbd>N</kbd> cancels.
As soon as the badge advertises, the transfer runs as usual with the stored
key.

A sleeping badge can only be reached when it has both **Send beacon** and
**Background search** on: then it wakes every 30 seconds for its search
window and advertises during it (see [Beacon search](#beacon-search)). A
badge that connects in that window keeps the sleeping badge awake until the
transfer ends; then it goes back to sleep. The consent prompt of a sleeping
badge appears over its lock screen, and accepting needs its PIN. The 35
seconds cover one search period, so the wait reaches the window whether or
not the clocks of the two badges are set.

When only one of two badges still knows the other (for example after a
**Forget** on one side), the next transfer from the badge that still knows the
other fails; the transfer after it pairs anew with the code. A transfer from
the badge that forgot pairs anew with the code straight away. The old key and
name stay stored until a transfer over the new pairing succeeds, so a stranger
that copies a badge's address cannot make your badge forget it.

Some transfers, such as a back-and-forth messenger, remember the other badge
for the current session: your badge then accepts that badge's transfers
without the consent prompt, as long as they come over a link encrypted with
its stored key as a [known badge](#known-badges). An offer that only carries
the same address gets the prompt. The trust covers every type that badge sends, not only
messenger messages: vCards, OpenPGP keys and key certifications from it arrive
without the prompt too. Your badge skips its prompt only for badges it has sent to
itself; another badge cannot switch the prompt off, and a locked badge always
asks. This trust lasts only until the badge reboots.

When two badges send to each other at the same moment, one transfer goes
first: the badge that yields shows **The other sends first**, then the
other badge's offer appears on it as usual. Send again once that transfer is
done.

While a transfer runs, a host cannot pair with the badge: the badge rejects
the pairing. Pair it after the transfer.

See [vCard exchange](/guide/vcard/) for the full send/receive flow, and the
developer page [cdc_msg message-transfer protocol](/dev/proto/message-transfer/)
for the wire details.

## Details

**Details** shows a read-only summary: whether Bluetooth is ON or OFF, the
badge's MAC address, whether a device is connected (with the connected RSSI in
dBm), and the badge's advertised name.

## Features that use Bluetooth

- **External keyboard** as input device: pair via **Connect device**, see
  [Client devices](#client-devices-connect-device).
- **BLE keyboard** for [auto-type](/guide/auto-type/): pair via **Make visible**.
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
  comparison); for phones see [BLE serial from a phone](/guide/ble-serial-phone/). An unpaired connection
  receives no console output and its writes are rejected. The console belongs
  to one connection: the first paired device that subscribes to the console
  output and then types. Input from every other connection is dropped, and
  output goes to that device only. When it disconnects, its typed input and its
  session are discarded; after a reconnect, send `AUTH` again. Other Bluetooth
  connections coming and going (a keyboard host, a vCard transfer) do not
  affect the console. The serial `AUTH` session is per transport:
  authenticating over USB does not authenticate the BLE console, and the PIN
  typed after `AUTH` is echoed as `*`.
