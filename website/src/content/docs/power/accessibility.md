---
title: Accessibility
description: Speech output that describes every screen as text for a screen reader on a computer or phone, switched in the serial shell, and the numbers mode of the lists.
sidebar:
  order: 6
---

The badge can describe every screen as text for a screen reader. This
**speech output** sends one description per screen change as lines of text to
a computer or phone, and the screen reader there speaks them. The badge has no
audio of its own. The display stays on, and the keys stay the same.

A second setting, the [numbers mode](#list-navigation-numbers) of the lists,
picks list entries by their number instead of scrolling. Both work on their
own and together.

## Switching it on and off

Only the [serial shell](/power/serial-console/) switches the speech output. No
menu does, and the [settings backup](/guide/backup-restore/) does not hold it.
A factory reset turns it off. Every command needs `AUTH <pin>` first.

On a badge without a PIN a bare `AUTH` over USB opens a session. It takes
`A11Y`, so the live output speaks the badge while you set the PIN with its keys,
but it refuses `A11Y ON`. Setting the PIN ends that session: log in with
`AUTH <pin>`, then send `A11Y ON`.

| Command | Effect |
| --- | --- |
| `A11Y` | Switches the live output of this console on or off. Every announcement is printed above the prompt, the current screen at once when it turns on. It is not stored and ends with the session of the console: logout, timeout, locking or disconnect. |
| `A11Y SHOW` | Prints the full description of the current screen once, also while the speech output is off. |
| `A11Y ON [USB] [BLE] [KBD]` | Switches the speech output on for the listed transports and stores the setting. Without a list it uses the stored transports, the first time `KBD`. |
| `A11Y OFF` | Switches the speech output off. The transports stay stored. |
| `A11Y INFO` | Shows the speech output and its transports with any pause, the live output of this console, the Bluetooth link, the keyboard, the list navigation and the [status line](#the-status-line). |
| `LISTNAV [SCROLL\|NUMBERS]` | Sets the [list navigation](#list-navigation-numbers). Without an argument it prints it. |

```
> A11Y ON USB KBD
OK: speech output on: USB KBD
> A11Y INFO
Speech output: on (USB KBD)
Live output on this console: off
Bluetooth: on, advertising, bonded host not connected
Keyboard: not connected (BLE)
List navigation: numbers
Status: Time 14:05, date 2026-12-22, battery 80%, charging
```

`A11Y ON BLE` prints `NOTE: BLE serial is off, the BLE transport needs it on`
while the BLE serial console is off. The `Bluetooth` line appears only while a
transport needs Bluetooth.

## Transports

| Transport | Where the text goes |
| --- | --- |
| `USB` | The USB serial console. No `AUTH` is needed to receive it. |
| `BLE` | The BLE serial console (Nordic UART Service), only to a bonded host connected over an encrypted link. The BLE serial console must be on (**Settings → Bluetooth → BLE serial**, or `MODULE ENABLE mod_ble_serial`). |
| `KBD` | Typed as keyboard input into the focused text field of the host. The badge types with the USB keyboard while its module runs, otherwise with the BLE keyboard. |

On `USB` and `BLE` every announcement line starts with a carriage return and
the ANSI sequence `ESC [K`, which erases the prompt. The badge then draws the
prompt and any typed input again below the announcement. Log lines are kept off
these transports while the speech output uses them. Text is UTF-8 in the UI
language.

`KBD` never presses <kbd>Enter</kbd>, <kbd>Tab</kbd>, <kbd>Esc</kbd> or any
other control key. The lines of an announcement are typed as one line, each
line followed by `. `, and every control character in the text is typed as a
space. So typed text never sends a message, submits a form or runs a command
on the host. A new announcement stops one that is still being typed. When you
start an auto-type yourself (**Type** in the
[password vault](/guide/password-vault/) or the 2FA menu), the speech output
stops typing and stays paused on `KBD` until you hold <kbd>5</kbd>, which
repeats the screen and resumes typing; `USB` and `BLE` go on. `A11Y INFO` shows
the pause. A character that the host keyboard layout has no key for, and that
the Unicode method cannot type either, is typed as its code, such as `U+20AC`.
Set the [keyboard layout](#keyboard-layouts) of the host first.

### Setting up the BLE keyboard in the shell

The BLE keyboard can be paired without looking at the menus:

1. Connect the badge over USB and send `AUTH <pin>`.
2. Send `A11Y`. The live output on this console then speaks the pairing
   prompt.
3. Send `BLEHID START`. The badge advertises as a keyboard.
4. Pair the badge in the Bluetooth settings of the host. The badge asks a
   question with the passkey spelled digit by digit. Compare it with the host
   and press <kbd>Y</kbd> on the badge. Only the badge key confirms a pairing.
5. Send `BLEHID STATUS` to check the connection, and `BLEHID LAYOUT DE` (or
   `AUTO`, `US`, another map code) if the host uses another layout.
6. Send `A11Y ON KBD`.

`BLEHID STOP` stops advertising and the connection, `BLEHID DISCONNECT`
disconnects the host. The full command list is in the
[serial command reference](/dev/proto/serial-commands/).

### Host setups

| Screen reader | System | Recommended setup |
| --- | --- | --- |
| NVDA | Windows | `USB` in a console serial client that runs in Windows Terminal, or `KBD` into Notepad. Keyboard settings: speak typed words (<kbd>NVDA</kbd>+<kbd>3</kbd>), optionally speak typed characters (<kbd>NVDA</kbd>+<kbd>2</kbd>). Speech settings: punctuation/symbol level "all" (<kbd>NVDA</kbd>+<kbd>P</kbd>). |
| JAWS | Windows | `KBD` into Notepad, or `USB` in a console serial client. Typing echo words or characters and words (<kbd>Insert</kbd>+<kbd>2</kbd>). Punctuation level "all" in the Settings Center. |
| Narrator | Windows | `KBD` into Notepad. Narrator settings: hear words you type, optionally hear characters you type. Raise the verbosity level until punctuation is read. |
| VoiceOver | macOS | `USB` in Terminal with `screen /dev/cu.usbmodem* 115200`, or `KBD` into TextEdit. VoiceOver Utility, Verbosity: punctuation "All", typing echo characters and words. |
| VoiceOver | iOS, iPadOS | `KBD` over the BLE keyboard into Notes. VoiceOver settings: Verbosity, Punctuation "All"; Typing, Typing Feedback for hardware keyboards: characters and words. |
| TalkBack | Android | `KBD` over the BLE keyboard into a notes app. TalkBack settings: keyboard echo on, punctuation spoken. |
| Orca | Linux | `USB` in a terminal with `picocom -b 115200 /dev/ttyACM0` or `tio /dev/ttyACM0`, or `KBD` into a text editor. Orca preferences: Echo by word, optionally key echo and echo by character; Speech, punctuation level "All". |

Three settings matter on every host:

- **Typed words or characters.** With `KBD` the screen reader speaks the text
  as the typing echo. Word echo reads lines fluently; character echo reads
  every character as it arrives.
- **Punctuation level "all".** A spelled symbol arrives as the word "symbol"
  and the character, for example `symbol !`. Only the punctuation level "all"
  speaks the character.
- **Keyboard echo for hardware keyboards.** Phones speak only what a hardware
  keyboard types when this echo is on.

For `BLE`, a phone connects with a Nordic UART app such as nRF Toolbox, see
[BLE serial from a phone](/guide/ble-serial-phone/).

## What the badge announces

| Event | Announcement |
| --- | --- |
| A new screen opens | The full description: title, kind ("List, 9 entries", "Text input", "PIN entry"), content, value and the keys. |
| A screen shows again, because a menu or a message over it closed | The short form: title, kind with count, the selected entry, the value and the first text line. |
| A key changes the screen | Only what changed: the selected entry with its position, a value, a digit count. |
| The screen changes by itself | Nothing. Clock, countdowns and the battery stay silent. A new TOTP code and events of a plugin are announced. |
| Hold <kbd>5</kbd> | The full description again and the [status line](#the-status-line), unless the screen uses that key itself. |

A message (toast) starts with `Notice:`, a question that waits for
<kbd>Y</kbd> or <kbd>N</kbd> with `Question:`. Everything a plugin shows or
announces starts with `Plugin` and the name of the plugin, for example
`Plugin Snake: Game over`, so plugin text never passes for a message of the
badge. A plugin cannot change or remove this prefix. The keys of the footer go out
last, in the full description only, as `Keys: Y OK, N Back`. A list goes out
complete, every entry numbered, so the screen reader can move through it
without paging on the badge. For example, the main menu in numbers mode:

```
Main Menu
List, 9 entries
1 2FA, selected
2 WebAuthn
3 Passwords
4 GPG
...
Keys: 1-9 No., 0 Page, Y OK, N Back
```

After a key, the list says only the new entry: `Passwords, 3 of 9` while
scrolling, `3, Passwords` in numbers mode.

### Functional, not complete

The description holds what you need to operate the screen: titles, text, list
entries, values, questions, messages and keys. It leaves out decoration:
frames, rules, animations, the plugin frame and icons without a meaning. It
also leaves out the status bar with clock, battery and connections. On the
unlocked screen, a focused status icon names its state.

### The status line

Hold <kbd>5</kbd> to hear the screen again followed by the status line: time
and date, the battery level and whether it charges.
`A11Y INFO` prints the same line.

```
Time 14:05, date 2026-12-22, battery 80%, charging
```

Without a set clock the line starts with `Clock not set`, without a battery it
ends with `no battery`.

Icons and markers that show a state are spoken after the entry, for example
`Bluetooth, active` or `Inbox, unread`:

| Shown | Spoken |
| --- | --- |
| Error, heart, alert glyph | error, favorite, warning |
| `*` | active (on, connected or chosen); nothing when the label already ends in "on" or "off" |
| Crossed-out icon | disabled |
| `[x]`, `[ ]` | checked, unchecked |
| `[ON]`, `[OFF]`, `[SUSP]`, `[--]`, `[FAIL]` | on, off, suspended, inactive, error |
| Check mark | installed |
| Count bubble | count and the number |

## Codes and passwords

The speech output spells secrets character by character, so that a screen
reader never reads `481293` as a number or a password as a word. This applies
to TOTP and HOTP codes, revealed passwords, BLE passkeys, GPG fingerprints and
the secret and password steps of the 2FA and password wizards, on every
transport and in `A11Y SHOW`.

- Each character is its own unit, separated by a comma.
- Each group stands on its own line, as on the display: a code in two halves
  (3 and 3 digits for six), a password in groups of 4. In a terminal you can go
  back one line and hear a group again.
- An upper-case letter comes with its case word (`capital P`), a lower-case
  letter and a digit alone.
- Any other character comes as `symbol` and the character (`symbol !`). The
  screen reader names it at the punctuation level "all".
- A space reads `space`, a line break `line break`.
- A fingerprint is read in hex mode: its letters `A` to `F` come without a case
  word.

```
4, 8, 1
2, 9, 3
```

```
Password
capital P, a, 5, symbol !
space, x
```

The words follow the UI language, for example `groß P`, `Symbol !` and
`Leerzeichen` in German. PIN digits are never sent: the PIN entry says only
the number of digits (`4 digits`), a hidden password only its number of
characters.

## List navigation: numbers

The entry **List navigation: scroll** in **Settings** switches to
**List navigation: numbers** with <kbd>Y</kbd>, and back; `LISTNAV NUMBERS` and
`LISTNAV SCROLL` do the same in the shell. The change applies at once to every list and context menu,
plugin lists included. It is stored and part of the settings backup.

In numbers mode each row shows its number in front of the label, on the display
and in the speech output. The number is the position in the whole list, from 1,
so it stays the same while the list scrolls. A short press acts when the key is
released.

| Key | Action |
| --- | --- |
| <kbd>1</kbd> to <kbd>9</kbd> | Start or continue a number. The selection jumps to that entry at once: <kbd>1</kbd> selects entry 1, then <kbd>2</kbd> selects entry 12. |
| <kbd>0</kbd> after a digit | Adds the digit: <kbd>1</kbd> <kbd>0</kbd> selects entry 10. |
| <kbd>0</kbd> with no number typed | Next page of 4 rows; after the last page back to the first. |
| Hold <kbd>0</kbd> | Previous page; before the first page the last one. |
| <kbd>Y</kbd> | Opens the selected entry and ends the number. |
| <kbd>N</kbd> | With a number typed: clears it, the selection stays. Otherwise back. |
| Hold <kbd>3</kbd> | Opens the context menu. A short <kbd>3</kbd> is a digit. |
| Hold <kbd>1</kbd>, <kbd>2</kbd>, <kbd>4</kbd>, <kbd>6</kbd> to <kbd>9</kbd> | The same as the short press. |
| Hold <kbd>5</kbd> | Repeats the screen. |

<kbd>2</kbd> and <kbd>8</kbd> are digits in this mode and do not scroll. On an
[external keyboard](/start/keypad-navigation/#external-keyboard) the digit keys are digits and the
up and down arrows move the selection by one entry, with wrap-around; an arrow
also ends a typed number.

A typed number has no timeout. It ends only:

- by itself, once no longer number fits the list. In a list of 25 entries
  <kbd>3</kbd> ends at once, <kbd>2</kbd> waits for a second digit (20 to 25).
  In a list of at most 9 entries every digit ends at once, so <kbd>0</kbd>
  always pages;
- with <kbd>Y</kbd> or <kbd>N</kbd>.

The footer shows the number being typed (`No. 2_`). A number without an entry
shows and announces `No entry 13`; the typed number stays as it was before
that digit. Each selected entry is announced with its number, `12, Bluetooth`,
also when the digit selects the entry that was already selected.

## Keyboard layouts

`KBD` types like the [auto-type](/guide/auto-type/#keyboard-layout) keyboards
and uses the same host keyboard layout. One setting serves the BLE and the USB
keyboard: **Keyboard layout** in **Settings → Bluetooth → BLE Keyboard** and in
**Settings → USB → USB Keyboard**, or `BLEHID LAYOUT` and `USBHID LAYOUT` in the
shell.

- **Automatic**, the default, follows the UI language: the keyboard map of that
  language, US QWERTY without one.
- **US** or a map such as **Deutsch (DE)** overrides it and stays when the UI
  language changes.
- **Download more** downloads a language with its keyboard map without
  switching the UI language. The new map then shows up in the list.

The keyboard maps ship with the language files: the web flasher, the language
download and `upload.py --lang-overlay` install them together. US QWERTY is
built in, and the German map is compiled into the firmware. See
[Keyboard maps](/power/languages/#keyboard-maps).

The layout of an external keyboard connected to the badge is a separate
setting: **Settings → Bluetooth → External keyboard layout**, or
`BLEKBD LAYOUT`.

## Bluetooth while speech output uses it

The speech output uses Bluetooth with the `BLE` transport, and with `KBD` while
no USB keyboard runs. Then:

- Bluetooth stays on. While the badge is awake and the bonded host is not
  connected, the badge advertises for it.
- At startup, after every full wake from light sleep and after every
  disconnect, the badge switches Bluetooth on again and, for `KBD`, advertises
  for the keyboard host again. The host reconnects without any action on the
  badge.
- As long as no host is bonded, this advertising presents the badge as a
  keyboard, so the first host can pair. Once a host is bonded, it no longer
  does: bonded hosts and phones reconnect, but a new computer finds no
  keyboard. To pair another host, send `BLEHID START` or use
  **Start Advertising** or **Make visible** in the menus.
- `BLE OFF` is refused with
  `ERROR: speech output uses Bluetooth, A11Y OFF first`. Stopping the BLE
  serial or the BLE keyboard module in the menus is refused with
  `Used by speech output: A11Y OFF first`. Send `A11Y OFF` first.
- **Emergency off.** The Bluetooth switch in **Settings → Bluetooth** asks
  whether to switch Bluetooth off anyway. <kbd>Y</kbd> switches it off and
  pauses the `BLE` and `KBD` transports until the next restart; `USB` goes on
  and the stored setting stays. `A11Y INFO` shows the pause. While paused,
  the badge does not switch Bluetooth on again.
- Sleep is unchanged. Light sleep switches the radio off and drops the link,
  and auto-lock and deep sleep work as usual.

## Limits

- **Graphics without alt text.** An image, a QR code or a drawing says only
  the text drawn on it, and nothing when it has none.
- **Plugins without descriptions.** Every plugin view is described by its
  standard view or by the text it draws. A plugin that shows information only
  as graphics needs its own description (see
  [Speech output description](/dev/host-api/#speech-output-description)).
- **Keyboard maps.** Typing with US and German is tested on devices. The
  Spanish, French, Italian and Polish maps are built from the xkb layout data
  and checked against it only. The Mac layouts of these languages put some
  symbols on other keys.

## Security

- **The stream carries what the screen shows.** That includes secrets: TOTP
  codes, revealed passwords, passkeys and fingerprints, spelled. Treat the
  receiving host like the display. PIN digits are never sent.
- **`KBD` types into whatever field has focus on the host:** a chat window, a
  browser address bar, a terminal, also on a computer the badge is plugged into
  over USB while the USB keyboard runs. It never presses <kbd>Enter</kbd> or any
  other control key, so the text is not sent or run, but it stays in that
  field. Keep a text field of your own focused while `KBD` is on. After your own
  auto-type `KBD` pauses until you hold <kbd>5</kbd>.
- **Plugin text is marked.** Every announcement of a plugin starts with
  `Plugin` and its name; text without that prefix comes from the badge.
- **`USB` goes to any computer the badge is plugged into** while it is on,
  without `AUTH`. Send `A11Y OFF` before you plug the badge into a computer
  you do not trust, for example to sign in with FIDO2.
- **`BLE` goes only to a bonded host** connected over an encrypted link.
- **The live output (`A11Y`) needs an `AUTH` session** and ends with it.

See also [Beta status & caveats](/security/caveats/#speech-output).
