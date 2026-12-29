---
title: Settings
description: The badge Settings menu with WiFi, Bluetooth, USB, brightness, language, list navigation, keyboard layouts, date, time, timezone, sleep interval, badge text, PIN, favorites and the Expert menu.
sidebar:
  order: 3
---

The Settings menu collects the badge's configuration. Open it from
**Main Menu → Settings**.

The menu starts with the same thirteen items, in this order:

1. WiFi
2. Bluetooth
3. USB
4. Brightness
5. Language
6. List navigation
7. Set Date
8. Set Time
9. Timezone
10. Sleep Interval
11. Badge Text
12. Change PIN
13. Favorites

Below them, every running module that has settings adds its own entry, for
example **PIV touch** and **PIV PIN** while the PIV module runs (the touch policy
of each PIV key, which can only be made stricter, see
[Encrypt files with age and SOPS](/guide/age-sops/), and the choice between the
badge PIN and an own PIN with PUK, see [PIV smart card](/dev/proto/piv/#pin)). The entries follow the
module state each time the menu opens. The last item is always
**Expert**, the menu for advanced and risky maintenance (see
[Expert menu](/power/expert-menu/)).

## Where things are

Every function has one place in the menus:

| Menu | Holds |
|------|-------|
| **Main Menu** | The apps of the modules (for example 2FA, Passwords, WebAuthn, GPG, Files), **Plugins**, **Alarms**, **Tools**, **Settings** |
| **Tools** | Apps and actions of the modules: **vCards**, **Browser**, **SAO** |
| **Settings** | Configuration, as listed above |
| **Settings → Expert** | Advanced and risky maintenance: hardware info, firmware check, modules, backup, duress PIN, the NVS browser, system files, TR01 cache, ship mode, bootloader |

The lock screen has its own shortcuts on purpose, usable without unlocking:

- <kbd>3</kbd> opens the lock screen menu with **Light** (the backlight) and,
  while the vCard module runs, **My vCard** as a QR code (also under
  **Tools → vCards**), plus the lock screen actions of running plugins.
- Holding <kbd>N</kbd> enters deep sleep (see
  [Power, battery & sleep](/guide/power-sleep/)).

## WiFi

Opens the WiFi menu: connect or disconnect, the setup wizard, the connection
details and **Sync Time**. See [Wi-Fi & time](/guide/wifi-time/). The
[setup after the first PIN](/start/first-boot/#setup-after-the-first-pin)
offers the same setup wizard.

## Bluetooth

Opens the Bluetooth menu with everything that uses Bluetooth: the Bluetooth
switch, pairing, paired devices, the BLE serial console, the BLE keyboard, the
beacon for badge-to-badge transfer, the device scan and the details. The entry
shows `*` while Bluetooth is on. See [Bluetooth](/guide/bluetooth/).

## USB

Opens the USB menu:

- **USB Services**: switches each USB service (serial console, smart card,
  keyboard, storage and the others) on or off and shows the endpoint budget.
  **PIV**, **OATH**, **Yubico OTP**, **OpenPGP**, **YubiHSM Auth** and **FIDO smart card** switch single applications of the smart
  card off for computers; their keys and codes stay on the badge. A computer
  can switch them too, after you confirm it on the badge
  ([`ykman config`](/guide/ykman/#what-works)).
  When a change first needs a replug of the badge, an alert says so; it stays
  until <kbd>Y</kbd>, <kbd>N</kbd> or holding <kbd>N</kbd> closes it. The
  [setup after the first PIN](/start/first-boot/#setup-after-the-first-pin)
  opens this list as its USB step.
- **USB Unlock Limit**: see [below](#usb-unlock-limit).
- One entry per running USB module that has settings: **USB Keyboard**
  (see [Auto-type](/guide/auto-type/)), **USB OTP (CR)** (see
  [Two-factor codes](/guide/two-factor/)) and **USB Storage**. These modules
  are off by default; switch them on under **USB Services** or
  **Expert → Modules**.

Each item is described below, including the type of control it opens and the
range of values you can pick.

## Brightness

Opens a slider that controls the display backlight.

- **Range:** 0 to 100, shown with a `%` unit.
- The change is previewed live as you move the slider, and is saved when you
  confirm.

| Key | Action |
|-----|--------|
| <kbd>4</kbd> | Decrease |
| <kbd>6</kbd> | Increase |
| <kbd>Y</kbd> | Save |
| <kbd>N</kbd> | Cancel |

## Language

Opens a list of the available interface languages.

- The list always starts with **English**, followed by **Deutsch**; both are
  built into the firmware.
- Each additional language is read from a translation file (`lang_<code>.json`)
  packaged on the badge. Every such file appears as one entry, labelled with the
  language's own name (for example "Français"). Español, Français, Italiano and Polski
  appear after you run **Install languages** in the web flasher, or once you
  pick them under **Download languages**.
- The last entry, **Download languages** (also <kbd>3</kbd> anywhere in the
  list), loads the language catalog of this firmware version over WiFi; see
  [Download languages](#download-languages).

Selecting a language applies it immediately and remembers your choice across
restarts. Up to 16 languages can be listed. The
[setup after the first PIN](/start/first-boot/#setup-after-the-first-pin)
starts with this list.

### Download languages

Brings WiFi up on demand (the [WiFi setup flow](/guide/wifi-time/) opens when
no network is stored), loads the catalog and lists its languages by their own
name and code. A check mark marks a language the badge has.

- <kbd>Y</kbd> on a language downloads it, checks its size and SHA-256
  against the catalog, stores it as `lang_<code>.json` and switches to it in
  one step. A language the badge already has with the catalog's file (or a
  built-in one) is switched to without a download. The switch closes the
  open menus like any language change.
- <kbd>Y</kbd> on the first row (**Source**) opens a menu: **Change source**
  (an `https://` base URL), **Default source** or **Reload**.

The badge keeps one downloaded language: switching to another language from
the catalog removes the file of the one downloaded before. Files written over
USB (web flasher, `tools/upload.py --lang-overlay`) stay. The catalog source
and the download are described under
[Languages](/power/languages/#downloading-languages-on-the-badge).

## List navigation

Switches how lists and context menus are operated. The entry names the mode in
use; <kbd>Y</kbd> switches to the other one.

- **List navigation: scroll** (default): <kbd>2</kbd> and <kbd>8</kbd> move
  the selection, <kbd>3</kbd> opens the context menu.
- **List navigation: numbers**: every row shows its number, the digits select
  an entry by its number, <kbd>0</kbd> pages and holding <kbd>3</kbd> opens
  the context menu. The full key table is under
  [List navigation: numbers](/power/accessibility/#list-navigation-numbers).

The change applies at once to every open list, plugin lists included. It is
stored and part of the settings backup. The serial shell sets it with
`LISTNAV SCROLL` or `LISTNAV NUMBERS` after `AUTH`.

## Keyboard layouts

The badge has two keyboard layout settings. Each lists **Automatic** (the
default, follows the UI language), **US**, every keyboard map the badge has
and **Download more**, which installs a language with its keyboard map
without switching the UI language.

- **Keyboard layout** in **Settings → Bluetooth → BLE Keyboard** and in
  **Settings → USB → USB Keyboard** is one setting: the layout of the computer
  the badge types into, for auto-type and the speech output. See
  [Auto-type](/guide/auto-type/#keyboard-layout).
- **Settings → Bluetooth → External keyboard layout** is the layout of a
  keyboard connected to the badge. See
  [Bluetooth](/guide/bluetooth/#keyboard-layouts).

Both choices are stored and part of the settings backup. A restored choice of
a keyboard map the badge does not have counts as not restored and leaves the
setting as it was.

## Timezone

Opens a slider that sets the timezone offset (standard time) used for the
clock, then asks about daylight saving time.

- **Range:** -12 h to +14 h, shown with an `h` unit.
- After <kbd>Y</kbd> on the slider the badge asks **Daylight saving time
  (+1 h)?**: <kbd>Y</kbd> switches it on, <kbd>N</kbd> off. While it is on,
  the clock runs one hour ahead of the offset, so central Europe in summer is
  `+1 h` with daylight saving time on. The switch is not changed
  automatically; set it at the start and end of summer time.
- <kbd>N</kbd> on the slider changes neither the offset nor daylight saving
  time.
- Saving updates the lock-screen clock right away.
- The [serial console](/power/serial-console/) shows the offset with `TZ` and
  sets it with `TZ <offset>`, for example `TZ +2` or `TZ -5`, after `AUTH`.
  `TZ DST` shows daylight saving time, `TZ DST ON` and `TZ DST OFF` switch it.
- The [setup after the first PIN](/start/first-boot/#setup-after-the-first-pin)
  runs the same slider and question.

The slider uses the same keys as Brightness (<kbd>4</kbd>/<kbd>6</kbd> to
adjust, <kbd>Y</kbd> to save, <kbd>N</kbd> to cancel).

## Sleep Interval

Opens a slider that sets the light-sleep timer interval used on the lock screen.

- **Range:** 0 to 60, in minutes (`min`).
- A value of **0** is shown as **Never**: the badge then does not wake on a
  timer and stays asleep until a key press, USB or an alarm. The setting
  survives a restart.
- A backup may hold any interval from 10 seconds to 24 hours; the slider shows
  it rounded up to whole minutes.
- An interval of one minute or more wakes the badge just after a minute
  starts, so the clock changes on time.

:::note
This is the interval at which the badge briefly wakes during light sleep (for
example to refresh the clock), not the idle delay before light sleep starts.
See [Power, battery & sleep](/guide/power-sleep/) for how light
sleep and the idle delay work.
:::

## Badge Text

Starts a short wizard that edits the three text lines shown on the lock screen,
one after another:

1. **Name**
2. **Info**
3. **Info 2**

Each line is typed with the on-screen T9 keyboard and can be up to 64
characters. The
[setup after the first PIN](/start/first-boot/#setup-after-the-first-pin)
asks for the name line only. The values are stored on the badge and persist across restarts.
A [lock screen picture](/guide/lock-and-pin/#lock-screen-picture) replaces
the three lines while it is present.

## Set Date

Opens a date editor with separate day, month and year fields. Confirming
applies the date to the badge's system clock and marks the clock as set. A date
that does not exist (such as 30 February) is refused with an error message and
the editor stays open; a date before the build date of the firmware is refused
with an error message after the editor closed.

| Key | Action |
|-----|--------|
| <kbd>0</kbd> to <kbd>9</kbd> | Enter digits (focus advances to the next field automatically) |
| Hold <kbd>4</kbd> / <kbd>6</kbd> | Previous / next field |
| <kbd>N</kbd> | Clear current field (or cancel if empty) |
| <kbd>Y</kbd> | Confirm |

## Set Time

Opens a time editor with separate hour and minute fields. Confirming applies the
time to the badge's system clock. The keys are the same as for Set Date.

While the clock is not set (after a power loss), Set Time changes only the time
of day and the clock still counts as not set: TOTP codes, certificate checks and
plugins that need the time wait until a date is known. Set the date as well, or
sync over the network.

:::tip
To set the clock automatically over the network instead of by hand, use
**Settings → WiFi → Sync Time**. See [Wi-Fi & time](/guide/wifi-time/).
:::

## Change PIN

Opens the PIN-change wizard.

- The badge PIN is between **4 and 8** digits.

For details on locking, unlocking and PIN behaviour, see
[Lock screen & PIN](/guide/lock-and-pin/).

## Favorites

Edits the four [favorite slots](/guide/lock-and-pin/#favorites) of the
unlocked screen. The list shows each slot with its icon and name, or
**(empty)**; a slot whose action is gone shows `?` and the stored id. <kbd>3</kbd>
on any favorite of the unlocked screen, or <kbd>Y</kbd> on an empty or `?`
one, opens this list at that slot.

<kbd>Y</kbd> on a slot opens its menu:

- **Assign**: choose the entry for the slot, see below.
- **Change icon**: opens the icon picker.
- **Move left** / **Move right**: swaps the slot with its neighbour (not
  offered at the ends).
- **Remove**: empties the slot after **Remove favorite?** is confirmed.

An empty slot offers only **Assign**.

**Assign** opens the main menu in a pick mode. Every list footer then reads
`[long Y] as favorite`. Browse the menus as usual, including **Plugins**, and
hold <kbd>Y</kbd> on the entry you want. An entry without an icon of its own
continues to the icon picker. The badge confirms with **Saved** and shows the
slot list again. Picking needs the badge keypad: an external keyboard has no
held <kbd>Enter</kbd>. <kbd>N</kbd> or holding <kbd>N</kbd> goes back one menu
level as usual; in the main menu it leaves the pick mode without a change and
returns to the slot list. Outside this pick mode, holding
<kbd>Y</kbd> in a menu does nothing.

The **icon picker** shows the built-in 16x16 icons first, then the glyphs of
the badge font, 14 x 5 per page; the footer names the selected icon.

| Key | Action |
|-----|--------|
| <kbd>2</kbd> / <kbd>4</kbd> / <kbd>6</kbd> / <kbd>8</kbd> | Move the selection |
| <kbd>Y</kbd> | Choose the icon |
| <kbd>N</kbd> | Cancel |

Each favorite is stored on the badge as the id of its action and the chosen
icon, and persists across restarts. A favorite keeps its id when its action
disappears, for example when its plugin is uninstalled, and works again once
the action is back.

## USB Unlock Limit

Under **Settings → USB**. Opens a slider that sets how long [Keep USB unlocked](/guide/lock-and-pin/#keep-usb-unlocked)
stays active after you start it.

- **Range:** 0 to 480, in minutes (`min`), in steps of 15. The preset is 60.
- A value of **0** is shown as **No limit**: the mode then ends only on USB
  disconnect or suspend, a manual lock or a restart.
- The new limit applies the next time you start the mode. The value is stored
  on the badge, persists across restarts and is part of the settings backup
  (see [Backup & restore](/guide/backup-restore/)).

The slider uses the same keys as Brightness.
