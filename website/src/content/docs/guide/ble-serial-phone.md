---
title: BLE serial from a phone
description: Using the BLE serial console from an Android phone or an iPhone, the apps that work with it, their settings, pairing and a first test.
sidebar:
  order: 8
---

The BLE serial console is the badge's command shell over Bluetooth Low
Energy. It uses the Nordic UART Service (NUS):

| | UUID | Properties |
|---|---|---|
| Service | `6E400001-B5A3-F393-E0A9-E50E24DCCA9E` | |
| RX, the phone writes | `6E400002-B5A3-F393-E0A9-E50E24DCCA9E` | Write, Write Without Response |
| TX, the badge sends | `6E400003-B5A3-F393-E0A9-E50E24DCCA9E` | Notify |

The badge has Bluetooth Low Energy only. Classic Bluetooth serial (SPP) is not
available, so the classic mode of a terminal app does not find the badge, and
an iPhone needs an app with Bluetooth LE support.

What the console expects:

- **A paired link.** The console answers only a phone that is paired with the
  badge (LE Secure Connections, numeric comparison confirmed on the badge) and
  connected over an encrypted link. The badge rejects a write with response
  from an unpaired phone, and the phone then asks to pair. A write without
  response from an unpaired phone is dropped without an answer, so it never
  leads to a pairing. The badge accepts the pairing only in pairing mode:
  open **Settings ▸ Bluetooth ▸ Make visible** on the badge before the first
  connection and keep that screen open until the phone is paired.
- **A line end.** A command runs when its line ends with CR or LF. CR+LF works
  too and shows one extra prompt.
- **No local echo.** The badge echoes every character it receives; the
  argument of `AUTH` comes back as `*`. Output lines end with CR+LF, the prompt
  is `> `, text is UTF-8.
- **`AUTH` first.** Every command except `PING` and `AUTH` needs `AUTH <pin>`
  with the badge PIN first. Locking the badge, a disconnect or the session
  timeout ends the session; send `AUTH` again after it.

## Prepare the badge

1. Unlock the badge.
2. Select **Settings → Bluetooth → Bluetooth: on**.
3. Select **Settings → Bluetooth → BLE serial** so that it reads
   **BLE serial: on**. It is off by default and stays on after a restart.
   Switching it while Bluetooth is on restarts Bluetooth, so devices that
   are connected disconnect for a moment.
4. Look up the name the phone shows under **Settings → Bluetooth → Details**
   (advertised name). It is the beacon name, **Badge** by default, or
   **CDC Badge** when the badge started with the beacon off.
5. Stay in a menu while you use the console. On the lock screen without USB
   power the badge enters light sleep after 2 minutes, which switches the
   radio off and drops the link. After 5 minutes without a key press the badge
   locks, which ends the console session.

The badge is discoverable whenever Bluetooth is on and one of its two
connection slots is free; **Make visible** is not needed. When the phone asks
to pair, the badge shows a six-digit code: check that it matches the code on
the phone and press <kbd>Y</kbd> on the badge within 30 seconds. On a locked
badge <kbd>Y</kbd> opens the PIN entry first.

## Apps

| Phone | App | Works |
|---|---|---|
| Android 6.0 or later | **nRF Toolbox** by Nordic Semiconductor | yes |
| iPhone with iOS 18 or later | **nRF Toolbox** by Nordic Semiconductor | yes, with an "Enter" preset |

Terminal apps that send with "write without response", for example
**Serial Bluetooth Terminal** or **Bluefruit Connect**, connect but get no
answer, see [Apps without an answer](#apps-without-an-answer).

## Android: nRF Toolbox

1. Prepare the badge as above.
2. Install **nRF Toolbox** from Google Play and open it. Allow the
   **Nearby devices** (Bluetooth) permission.
3. Scan and tap the badge's name. The app connects and shows the services it
   found; open **UART**. No UUID, write type, MTU or character set needs to be
   set: the app finds the Nordic UART Service by itself, writes with
   response and negotiates the packet size.
4. Tap **Text to send**, type `PING`, press <kbd>Enter</kbd> on the phone
   keyboard so that the text ends with a new line, then tap the send arrow.
   The new line is sent as LF. Text without a new line does not run: the badge
   keeps it and adds the next text to the same line.
5. The first time, with **Make visible** open on the badge, Android shows a
   pairing request with a six-digit code and the badge shows the same code. Tap **Pair** on the phone and press
   <kbd>Y</kbd> on the badge. If no request appears, pair under Android
   **Settings → Connected devices → Pair new device** instead, then connect
   again in nRF Toolbox.
6. The first line can be lost while the phone pairs. If the output shows
   nothing, send `PING` with the new line again.
7. Expected output: the echo `PING`, then `PONG` and the prompt `> `. The
   echo can arrive as one log entry per character.
8. Log in: type `AUTH` and your PIN, for example `AUTH 123456`, press
   <kbd>Enter</kbd>, tap send. The badge answers `OK: Authenticated`. `HELP`
   then lists the commands.

## iPhone: nRF Toolbox

The message field of the iPhone app sends text without a line end. A preset
that sends a blank and CR ends the line; the badge ignores the blank.

1. Prepare the badge as above.
2. Install **nRF Toolbox** from the App Store, open it and allow Bluetooth.
3. Open the scanner and tap the badge's name, then open the **UART** view of
   the device.
4. Create the presets: in **Presets**, start editing and select an empty
   command. In **Edit Command**, set **Command** to a single space and
   **End of Line** to **CR**, pick any symbol and confirm with the check
   mark. This is the **Enter** preset. Create a second one with **Command**
   `PING` and **End of Line** **CR**. No UUID, write type or packet size needs
   to be set.
5. Tap the `PING` preset. With **Make visible** open on the badge, iOS shows
   a Bluetooth pairing request with a six-digit code and the badge shows the
   same code. Tap **Pair** on the
   iPhone and press <kbd>Y</kbd> on the badge.
6. Tap the `PING` preset again. Expected output: `PING`, `PONG` and `>`. The
   app shows each message from the badge separately and trims blanks, so the
   echo can arrive as one message per character.
7. For any other command, type it into **Write new message here**, tap
   **Send**, then tap the **Enter** preset. Log in this way with `AUTH` and
   your PIN; the badge answers `OK: Authenticated`.

Never store the PIN in a preset: presets are saved in the app and in exported
preset files.

## Troubleshooting

| What happens | What to do |
|---|---|
| The badge is not in the list | Check **Bluetooth: on**. Wake the badge with a key. Disconnect another device: with two connections the badge stops advertising. |
| Connected, but no answer and the link drops after about 40 seconds | The link is not paired. Use an app from the table above, or pair the phone first. |
| The pairing fails at once | The badge still has a bond for this phone, for example after you removed the badge on the phone. Forget the phone under **Settings → Bluetooth → Paired devices**, then pair again. A pairing also fails while another pairing prompt, a PIN entry or a badge transfer is open. |
| `ERROR: Authentication required. Use AUTH <pin> first.` | Send `AUTH <pin>`. |
| Commands stop working after a while | The badge locked or the session timed out. Unlock the badge and send `AUTH` again. |
| The UART view or its service is missing after BLE serial was switched on | Forget the phone on the badge and the badge on the phone, then pair again. |
| A long output is cut | The badge drops the rest of an output when the link is too slow. Run the command again. |

## Apps without an answer

Serial Bluetooth Terminal, Bluefruit Connect and other terminal apps that
send with "write without response" find the badge and connect, but the badge
drops what they send while the link is not encrypted, and such a write gives
the phone no reason to start a pairing. Pairing in the Android settings first
does not help reliably, because Android does not always encrypt the link when
the app connects. Use nRF Toolbox instead.
