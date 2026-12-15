---
title: First boot, PIN setup & unlocking
description: The lock screen, unlocking with the PIN, the unlocked screen, the status icons and the clock, date and battery display.
sidebar:
  order: 3
---

When the badge powers on it shows the **lock screen**. This is the home screen
of the device: it stays here until you unlock it, and you always return here
when you lock the badge. Once unlocked, the badge shows the
[unlocked screen](#the-unlocked-screen), its counterpart, between the lock
screen and the main menu.

## Setting the first PIN

The badge has no default PIN. A new badge, and every badge after a full wipe,
boots to the lock screen without a PIN; its footer reads "Any key: set PIN".
The first unlock request (any key except <kbd>3</kbd>) opens **Set PIN**, a
two-step wizard:

1. **New PIN**: type a PIN of 4 to 8 digits and press <kbd>Y</kbd>.
2. **Confirm PIN**: type it again and press <kbd>Y</kbd>.

The badge stores the PIN, shows "PIN set" and opens the unlocked screen. From then on
the lock screen asks for this PIN. <kbd>N</kbd> on the empty first step cancels
and returns to the lock screen. Change the PIN later from
**Settings → Change PIN** (see [Lock screen & PIN](/guide/lock-and-pin/)).

## Unlocking

From the lock screen, **press any key** to start unlocking. Any key except
<kbd>3</kbd> opens the PIN entry screen; <kbd>3</kbd> opens the lock-screen
menu instead (see below).

On the PIN entry screen:

- <kbd>0</kbd> to <kbd>9</kbd> enter PIN digits (shown as masked dots).
- <kbd>N</kbd> deletes the last digit, or cancels when no digit is entered.
- <kbd>Y</kbd> confirms and checks the PIN.

A correct PIN takes you to the unlocked screen. The PIN must be at least the minimum
length before <kbd>Y</kbd> will accept it. Length limits, wrong-PIN behaviour
and lockout are described on the [Lock screen & PIN](/guide/lock-and-pin/) page.

## The unlocked screen

After a correct PIN the badge shows the unlocked screen. It has the same
clock, date and battery as the lock screen and shows:

- the status icons for USB, Bluetooth, the beacon, WiFi and the battery, each
  selectable, struck through while its function is off;
- a small **open padlock** at the top left, which opens in a short
  [animation](/guide/lock-and-pin/#padlock-animation) after the PIN;
- **UNLOCKED** in large letters;
- the time left until the [automatic lock](/guide/lock-and-pin/#automatic-locking),
  in whole minutes rounded up: `Locks in 4 min`, and `Locks in < 1 min` in the
  last minute. While a plugin keeps the badge awake it reads `Auto-lock off`.
  The line changes only when the minute changes. While
  [Keep USB unlocked](/guide/lock-and-pin/#keep-usb-unlocked) is active, the
  same line adds `USB applets unlocked`: the countdown still applies to the
  badge, and after the automatic lock the USB applets (OpenPGP, PIV, OATH, OTP
  challenge-response, FIDO2 without the badge PIN) keep answering as unlocked;
- a row of tiles: **Light** (the frontlight), **Alarm** (the next alarm) and
  four [favorites](/guide/lock-and-pin/#favorites), shortcuts to menu entries
  and plugins;
- a footer bar that names the focused item and the keys.

<kbd>4</kbd>/<kbd>6</kbd> move the focus within a row, <kbd>2</kbd>/<kbd>8</kbd>
switch between the status icons and the tiles, and <kbd>5</kbd> opens the
context menu of a status icon or tile, or runs a favorite. <kbd>Y</kbd> opens
the main menu. <kbd>N</kbd> locks the badge and returns to the lock screen;
holding <kbd>N</kbd> does the same. Leaving the main menu with <kbd>N</kbd>
returns to the unlocked screen, not to the lock screen. Key presses restart the
auto-lock time as on every other screen. The full description is under
[The unlocked screen](/guide/lock-and-pin/#the-unlocked-screen).

## Reading the lock screen

The lock screen shows several elements:

- **Clock** (top left), in `HH:MM` format. It reads `--:--` until the clock is
  set, and updates once per minute.
- **Date** (below the clock), in `DD.MM.YYYY` format.
- **Battery indicator** (top right): a battery icon whose fill reflects the
  charge level. A small lightning bolt is drawn over it while charging, and a
  diagonal strike-through is shown when no battery is connected.
- **Status icons** (left of the battery): see the table below.
- **Name and info lines** (center): your configured badge name and two free
  text lines (editable via **Settings → Badge text**).
- **Footer hint** (bottom): a reminder that any key unlocks and <kbd>3</kbd>
  opens the menu.

## Lock-screen status icons

The icons drawn left of the battery, each verified against the rendering code:

| Icon | Meaning |
|------|---------|
| Padlock | Badge is locked |
| WiFi (stacked arcs) | WiFi is connected; struck through while it is not |
| Dot between two pairs of arcs (next to the WiFi icon) | **Send beacon** or **Background search** is on (see [the beacon](/guide/bluetooth/#the-beacon-badge-to-badge-transfer)); while the search is on, a number next to it counts the badges found in the last 60 minutes |
| Bluetooth rune | Bluetooth is enabled; struck through while it is off |
| USB trident | USB is connected |
| Open padlock (next to the USB trident) | [Keep USB unlocked](/guide/lock-and-pin/#keep-usb-unlocked) is active: the USB applets answer as unlocked |
| Sun | Backlight is on |
| `zzZ` | Deep sleep state |
| `z` | Light sleep state |
| Coffee cup | Sleep is inhibited (a plugin is keeping the badge awake) |
| Play triangle in a frame | A plugin is running in the background |

The charging bolt and the no-battery strike-through are drawn on the battery
icon itself rather than as separate status icons.

## The lock-screen menu

Pressing <kbd>3</kbd> on the lock screen opens a small **Actions** menu instead
of starting the unlock flow. It always offers a backlight toggle (**Light**),
plus any extra entries contributed by installed modules and plugins. WiFi is
switched on or off only on the unlocked badge. Navigate it with <kbd>2</kbd>/<kbd>8</kbd>, choose with
<kbd>Y</kbd> and close with <kbd>N</kbd>.

## Sleeping the badge

Holding <kbd>N</kbd> on the lock screen for 5 seconds puts the badge into deep
sleep. The screen shows a short "Deep Sleep" message, then powers down. Release
the key during the message window; waking the badge restarts it and returns to
the lock screen.

## Next steps

- [Keypad & input methods](/start/keypad-navigation/): the full button layout
  and every input view.
- [Lock screen & PIN](/guide/lock-and-pin/): changing the PIN, lockout and
  auto-lock behaviour.
