---
title: Keypad & input methods
description: The 12-button keypad layout, navigation keys and every on-device input view (T9 text, slider, date, time, PIN).
sidebar:
  order: 4
---

The badge is driven entirely by a **12-button keypad**. There is no
touchscreen. This page lists the button layout, the conventions that apply
across every screen, and the specialized input views.

## Button layout

The keys are arranged in a phone-style 4×3 grid:

| | | |
|---|---|---|
| <kbd>1</kbd> | <kbd>2</kbd> | <kbd>3</kbd> |
| <kbd>4</kbd> | <kbd>5</kbd> | <kbd>6</kbd> |
| <kbd>7</kbd> | <kbd>8</kbd> | <kbd>9</kbd> |
| <kbd>N</kbd> | <kbd>0</kbd> | <kbd>Y</kbd> |

The two special keys sit in the bottom row:

- <kbd>Y</kbd> = **confirm / OK / save / select**
- <kbd>N</kbd> = **cancel / back / backspace**

**Hold <kbd>N</kbd>** to cancel, on every screen: it closes the open popup or
dialog, or cancels the current screen, input or wizard as its own cancel
would (an open FIDO2 request is denied, a transfer or pairing request is
declined, an input is left without saving). No screen and no plugin can give
the held <kbd>N</kbd> another meaning. A short <kbd>N</kbd> acts when the key
is released, so holding <kbd>N</kbd> cancels exactly one level and never also
counts as a short press. On a ringing [alarm](/guide/alarms/) it
stops the alarm. On the unlocked screen it closes an open context menu, else
it locks the badge; on the lock screen it does nothing. A
warning without a time limit (for example "Slot map invalid") closes with
<kbd>Y</kbd>, <kbd>N</kbd> or the held <kbd>N</kbd>. The message about a
finished host operation is a notice, not a dialog: no key closes it, and the
held <kbd>N</kbd> cancels the screen below it.

## Navigation conventions

These meanings are shared across the standard list and menu screens:

| Key | Action |
|-----|--------|
| <kbd>2</kbd> | Move selection up |
| <kbd>8</kbd> | Move selection down |
| <kbd>Y</kbd> | Select / open the highlighted item |
| <kbd>N</kbd> | Go back (leave the current screen) |
| <kbd>3</kbd> | Open the context menu, where one is offered |

In lists, holding <kbd>2</kbd> jumps to the first item and holding <kbd>8</kbd>
jumps to the last item.

With **List navigation: numbers** in **Settings**, lists and context menus
pick their entries by number instead: the digits select, <kbd>0</kbd> pages
and holding <kbd>3</kbd> opens the context menu (see
[List navigation: numbers](/power/accessibility/#list-navigation-numbers)).

### Context menu

The context menu (opened with <kbd>3</kbd>) is a small popup. Move with
<kbd>2</kbd>/<kbd>8</kbd>, hold <kbd>2</kbd>/<kbd>8</kbd> to jump to the first
or last entry, choose with <kbd>Y</kbd>, and dismiss with <kbd>N</kbd>. It
closes itself automatically after 60 seconds of inactivity.

### Unlocked screen

The [unlocked screen](/guide/lock-and-pin/#the-unlocked-screen) has two rows
to move in: the status icons at the top and the tiles below.

| Key | Action |
|-----|--------|
| <kbd>4</kbd> / <kbd>6</kbd> | Move the focus left / right within the row; it stops at the ends |
| <kbd>2</kbd> / <kbd>8</kbd> | Move to the status icons / the tiles; each row keeps its own focus |
| <kbd>5</kbd> | Open the context menu of a status icon, the Light tile or the Alarm tile; run a favorite; on an empty or `?` favorite, open **Settings → Favorites** at that slot |
| <kbd>3</kbd> | On a favorite, filled or empty: open **Settings → Favorites** at that slot, to change, move or remove it |
| <kbd>Y</kbd> | Open the main menu |
| <kbd>N</kbd> | Lock the badge |

Its context menus work like every [context menu](#context-menu):
<kbd>Y</kbd> runs the entry and closes the menu, <kbd>N</kbd> closes it;
<kbd>5</kbd> does nothing there.

### Choosing a favorite

While **Settings → Favorites** waits for you to pick an entry, every list
footer reads `[long Y] as favorite`. Hold <kbd>Y</kbd> on a menu entry or a
plugin to make it the favorite. <kbd>N</kbd> and holding <kbd>N</kbd> go back
one level as everywhere; in the main menu they leave the picking without a
change (see [Favorites](/guide/settings/#favorites)). Outside this, holding <kbd>Y</kbd>
in a menu does nothing.

## External keyboard

A Bluetooth LE keyboard paired under **Settings → Bluetooth → Connect
device** (see [Client devices](/guide/bluetooth/#client-devices-connect-device))
works next to the keypad. In screens without text input its keys stand for
keypad keys:

| Keyboard | Keypad | Action |
|----------|--------|--------|
| <kbd>↑</kbd> <kbd>↓</kbd> | <kbd>2</kbd> <kbd>8</kbd> | Move selection up / down |
| <kbd>←</kbd> <kbd>→</kbd> | <kbd>4</kbd> <kbd>6</kbd> | Left / right (sliders, fields) |
| <kbd>Enter</kbd> | <kbd>Y</kbd> | Confirm / select |
| <kbd>Esc</kbd>, <kbd>Backspace</kbd> | <kbd>N</kbd> | Back |
| Hold <kbd>Esc</kbd> (0.8 s) | Hold <kbd>N</kbd> | System cancel |
| <kbd>0</kbd> to <kbd>9</kbd> (top row or keypad) | <kbd>0</kbd> to <kbd>9</kbd> | Digits, for example the PIN |

The keyboard follows the keypad's rules: keys typed while a message
(feedback toast) waits are dropped, a dialog that just appeared ignores the
keys typed before it, and a held <kbd>Esc</kbd> acts on release.

- **Confirmations need the badge.** A confirmation (pairing, FIDO2 presence,
  transfer consent and every other Y/N prompt) takes <kbd>Y</kbd> only from
  the badge keypad; <kbd>Enter</kbd> does nothing there. <kbd>Esc</kbd>
  declines as <kbd>N</kbd> does.
- **PIN entry** takes digits and <kbd>Enter</kbd> from the keyboard like the
  keypad. The PIN, its retry counter and lockout stay the same.
- **No long presses but Esc.** Only <kbd>Esc</kbd> knows a held press;
  <kbd>Enter</kbd> is always a short <kbd>Y</kbd> and a held digit is a short
  digit. Whatever needs a held key other than <kbd>N</kbd> stays on the
  keypad: picking a favorite (hold <kbd>Y</kbd>), showing a password (hold
  <kbd>Y</kbd>) and jumping to the first or last entry (hold <kbd>2</kbd> or
  <kbd>8</kbd>).
- On the **unlocked screen** the arrows move the focus, <kbd>5</kbd> opens a
  context menu or runs a favorite, <kbd>3</kbd> edits a favorite,
  <kbd>Enter</kbd> opens the main menu and <kbd>Esc</kbd> locks, exactly like <kbd>Y</kbd> and <kbd>N</kbd>.
- Keys of the keyboard keep the badge awake like keypad keys, but cannot wake
  it from light sleep.
- Function keys, <kbd>Tab</kbd> and key combinations with <kbd>Ctrl</kbd>,
  <kbd>Alt</kbd> (without <kbd>AltGr</kbd>) or the system key type nothing.

### Text fields with a keyboard

While a keyboard is connected, every text field (the T9 text entry of the
badge, its modules and plugins) becomes a full-screen editor:

- The text fills the screen below the title, wraps at word boundaries and
  scrolls vertically; `^` and `v` at the right edge show that more text is
  above or below.
- A free cursor: the arrow keys move it, <kbd>Home</kbd> and <kbd>End</kbd>
  jump to the start and end of the line. Characters are inserted at the
  cursor, <kbd>Backspace</kbd> deletes before it, <kbd>Delete</kbd> after it.
- <kbd>Enter</kbd> saves, <kbd>Esc</kbd> cancels without saving.
  <kbd>Shift</kbd>+<kbd>Enter</kbd> adds a line break only in fields that
  allow one; elsewhere it does nothing.
- The footer shows the bytes used and the limit (`len/max`) and the keys:
  `[Y]Save [N]Delete Enter/Esc`, the keypad keys first. A character that
  does not fit, or that the field refuses, shows **Full** and is not
  inserted.
- Password fields show `*` for every character; holding <kbd>Y</kbd> on the
  keypad shows or hides the text as before.
- The keypad keeps working: <kbd>Y</kbd> saves, <kbd>N</kbd> deletes before
  the cursor, the digit keys type multi-tap at the end of the text.

When the keyboard disconnects during an edit, the field turns back into the
T9 line with the text kept; typing continues at the end.

## Display refresh (anti-ghosting)

To spare the e-paper panel, the badge avoids the flashing full refresh wherever
possible: navigation uses quiet partial updates, and the firmware inserts a
stronger cleaning refresh automatically every so often. Faint shadows of
previous screens ("ghosting") can therefore build up temporarily.

**Hold <kbd>5</kbd>** on any screen that does not use the key itself to trigger
a manual full refresh and wipe the panel clean.

## Anti-block instant lock

If a screen ever becomes stuck, **hold <kbd>N</kbd> and <kbd>Y</kbd> together**.
This reserved rescue chord forces the badge back to a clean locked state: it
denies an open FIDO2 request, dismisses every open dialog and view, returns to
the lock screen and unloads every plugin without running its exit code, all
without a hardware reset. A plugin that is busy in a network or
other blocking call is stopped as soon as that call returns, at the latest when
its network deadline expires.

Press both keys at the same moment. <kbd>N</kbd> or <kbd>Y</kbd> reaches the
screen only after a short delay (about 60 ms) while the keypad waits for the
other key of the chord; a key pressed clearly earlier acts as a normal key
press first. Releasing both keys ends the chord, and it can be repeated at
once. Keys still held after the chord do nothing until all keys are released.

The chord does nothing on the lock screen while the
[key lock](/guide/lock-and-pin/#key-lock) is on; turn that off first.

## Input views

Several screens replace the standard navigation with a dedicated input method.

### T9 text entry

Text is entered phone-style using multi-tap on the number keys.

- <kbd>0</kbd> to <kbd>9</kbd> cycle through the characters assigned to each key.
  Press the same key repeatedly to step through its characters; pause, or press
  a different key, to commit the current character and start the next.
- A character is committed automatically after a **2-second** pause.
- Long-press <kbd>0</kbd> to <kbd>9</kbd> to insert that literal digit.
- <kbd>N</kbd> deletes the last character; long-press <kbd>N</kbd> cancels.
- <kbd>Y</kbd> confirms the text.

Key-to-character mapping (lowercase first, then uppercase, then the digit;
accented variants follow on some keys):

| Key | Characters |
|-----|------------|
| <kbd>0</kbd> | space, `0` |
| <kbd>1</kbd> | `.` `@` `?` `!` `,` and other punctuation, then `1` |
| <kbd>2</kbd> | a b c A B C 2 |
| <kbd>3</kbd> | d e f D E F 3 |
| <kbd>4</kbd> | g h i G H I 4 |
| <kbd>5</kbd> | j k l J K L 5 |
| <kbd>6</kbd> | m n o M N O 6 |
| <kbd>7</kbd> | p q r s P Q R S 7 |
| <kbd>8</kbd> | t u v T U V 8 |
| <kbd>9</kbd> | w x y z W X Y Z 9 |

### Slider

Used for numeric settings such as brightness.

- <kbd>4</kbd> decreases the value, <kbd>6</kbd> increases it.
- Holding <kbd>4</kbd> or <kbd>6</kbd> repeats the change automatically.
- <kbd>Y</kbd> saves, <kbd>N</kbd> cancels.

### Date input

Edits a date as three fields, **Day → Month → Year**.

- <kbd>0</kbd> to <kbd>9</kbd> type digits into the active field. After the second
  digit of day or month, focus advances to the next field automatically.
- Hold <kbd>4</kbd> to go back to the previous field, hold <kbd>6</kbd> to move
  to the next one; typing then replaces that field.
- <kbd>N</kbd> clears the active field, or cancels when it is already empty.
- <kbd>Y</kbd> confirms. Values are clamped to a valid range (year 2000 to 2099,
  month 1 to 12, day 1 to 31); a date that does not exist (such as 30 February)
  is refused with "Invalid date" and the editor stays open for a correction.

### Time input

Edits a time as two fields, **Hour → Minute**.

- <kbd>0</kbd> to <kbd>9</kbd> type digits; after the second hour digit, focus
  advances to the minute field.
- Hold <kbd>4</kbd> or <kbd>6</kbd> to move between hour and minute.
- <kbd>N</kbd> clears the active field, or cancels when empty.
- <kbd>Y</kbd> confirms. Hours are limited to 0 to 23 and minutes to 0 to 59.

### Masked PIN entry

Used for unlocking and PIN verification. Entered digits appear as filled dots;
remaining positions are empty dots.

- <kbd>0</kbd> to <kbd>9</kbd> add a digit.
- <kbd>N</kbd> deletes the last digit, or cancels when none is entered.
- <kbd>Y</kbd> confirms and verifies the PIN.
- On the unlock PIN entry with a computer connected over USB, holding
  <kbd>Y</kbd> confirms the PIN and starts
  [Keep USB unlocked](/guide/lock-and-pin/#keep-usb-unlocked).

See [Lock screen & PIN](/guide/lock-and-pin/) for PIN length limits and lockout
behaviour.
