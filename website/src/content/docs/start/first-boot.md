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

## Setup after the first PIN

Right after the first PIN, the badge asks **Start setup?** once. <kbd>N</kbd>
skips the whole setup; <kbd>Y</kbd> walks through the steps below. Either
answer is remembered, so the question does not come again until a full wipe
or factory reset (NVS `onboarding`/`offered`). Every step except the beacon
question can be skipped with <kbd>N</kbd>, which keeps the current value. Holding <kbd>N</kbd> on one of
the setup questions ends the setup, as does the automatic lock.

1. **Language**: the language list of
   [Settings → Language](/guide/settings/). The footer shows
   **[3] More languages**: <kbd>3</kbd> opens
   [Download languages](/guide/settings/#download-languages), which brings
   WiFi up, lists the catalog and downloads and switches to the language you
   pick; the setup then goes on with the next step.
2. **Name**: the name line of the lock screen, typed with T9 (as in
   **Settings → Badge text**).
3. **Time zone**: the offset slider, then **Daylight saving time (+1 h)?**
   (<kbd>Y</kbd> on, <kbd>N</kbd> off), as in
   [Settings → Timezone](/guide/settings/).
4. **WiFi**: <kbd>Y</kbd> opens the [WiFi setup flow](/guide/wifi-time/)
   (scan, pick, password, IP mode) and connects. Once connected, the badge
   sets the clock over NTP. WiFi goes off again at the end of the step; it
   connects only when a feature needs it. Without a connection (skipped,
   cancelled or failed) the date and the time editors of **Settings** follow
   to set the clock by hand; <kbd>N</kbd> skips each.
5. **Beacon**: <kbd>Y</kbd> turns on
   [Send beacon](/guide/bluetooth/#the-beacon-badge-to-badge-transfer) and,
   if you entered a name in step 2, makes it the beacon name; <kbd>N</kbd>
   turns it off. This step has no skip.
6. **USB services**: the list of
   [Settings → USB → USB services](/guide/settings/), with the endpoint
   budget. A service that does not fit is refused until you switch another
   one off. **Continue** below the services ends the step; <kbd>N</kbd>
   skips it like every other step.
7. **Welcome**: a QR code to this guide. Any key ends the setup and shows the
   unlocked screen.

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
  [animation](/guide/lock-and-pin/#padlock-animation) after the PIN. Its body
  tells the [kind of firmware](/guide/lock-and-pin/#what-the-padlock-tells): a
  plain keyhole is the release build;
- **UNLOCKED** in large letters;
- the time left until the [automatic lock](/guide/lock-and-pin/#automatic-locking),
  in whole minutes rounded up: `Locks in 4 min`, and `Locks in < 1 min` in the
  last minute. While a plugin keeps the badge awake it reads `Auto-lock off`.
  The line changes only when the minute changes. While
  [Keep USB unlocked](/guide/lock-and-pin/#keep-usb-unlocked) is active, the
  same line adds `USB applets unlocked`: the countdown still applies to the
  badge, and after the automatic lock the USB applets (OpenPGP, PIV, OATH, OTP
  challenge-response, FIDO2 without the badge PIN) keep answering as unlocked;
- the **Main Menu** button;
- a row of tiles: **Light** (the frontlight), **Alarm** (the next alarm) and
  four [favorites](/guide/lock-and-pin/#favorites), shortcuts to menu entries
  and plugins;
- a footer bar that names the focused item and the keys.

<kbd>4</kbd>/<kbd>6</kbd> move the focus within a row, <kbd>2</kbd>/<kbd>8</kbd>
switch between the status icons, the button and the tiles, and <kbd>Y</kbd>
opens what the focus is on. After every unlock that is the main menu. <kbd>3</kbd>
on a favorite opens the editor to change, move or remove it. <kbd>N</kbd> locks the badge and returns to the lock screen;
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
