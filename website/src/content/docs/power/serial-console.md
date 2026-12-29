---
title: Serial console
description: Connect to the badge over USB CDC, understand the AUTH login model, and use the always-available diagnostic commands.
sidebar:
  order: 5
---

The badge exposes a line-oriented command console over its USB CDC serial port.
It is the primary way to inspect device state, manage stored secrets, drive the
plugin and file-system shells, and reflash the firmware without touching the
hardware buttons.

This page covers connecting, the authentication model, and a practical
orientation. For the full per-command table see the
[serial command reference](/dev/proto/serial-commands/).

## Connecting

1. Plug the badge into a USB port. It enumerates as a USB CDC device.
2. Open the port at **115200 baud** with any serial terminal.
3. On connect the badge prints a banner:

```
=== CDC Badge OS Serial Console ===
Login with: AUTH <pin>
Type 'HELP' for available commands.
```

The `Login with: AUTH <pin>` line only appears in builds where secure serial is
enabled (on in the shipped builds, see below). Press Enter or type `HELP` to confirm the
console is live.

On macOS the badge appears as `/dev/cu.usbmodem*`; on Linux as `/dev/ttyACM*`.
You can drive the console non-interactively, for example:

```bash
echo "PING" > /dev/ttyACM0   # expect: PONG
```

### Line editing

The console supports basic line editing:

| Key | Action |
|-----|--------|
| <kbd>Up</kbd> / <kbd>Down</kbd> | Walk the command history of this session (last 10 lines, see below) |
| <kbd>Backspace</kbd> | Delete the previous character |
| <kbd>Ctrl</kbd>+<kbd>C</kbd> | Cancel the current line |
| <kbd>Ctrl</kbd>+<kbd>U</kbd> | Clear the current line |

UTF-8 input (for example umlauts in a display name) is accepted and converted to
the badge's internal CP437 encoding as you type; a character without a CP437
glyph is dropped. Commands that store or forward UTF-8 text convert the line
back to UTF-8: `VCARD SET`, `VCARD ADD`, `GPG GENERATE`, `PASSWORD`, `TOTP`, `CHALRESP`,
`WIFI CONNECT`, `ALARM`, `BACKUP`, `PASTE`, `PLUGIN CMD` and the vFAT file
commands.

## The AUTH model

Whether a command needs authentication depends on a build flag and a per-command
flag.

### Secure serial (on by default)

`FEATURE_SECURE_SERIAL` follows the Kconfig option `CONFIG_SECURE_SERIAL`, which
defaults to on and is set in the shipped build profiles (see
[ADR-0012](/dev/adr/0012-build-profiles-and-defaults/)). With it on, every
command except `PING` and `AUTH` is rejected until you authenticate:

```
> STATUS
ERROR: Not authenticated. Use AUTH <pin> to login.
> AUTH 123456
OK: Authenticated
> STATUS
=== System Status ===
...
```

`AUTH <pin>` uses the badge PIN (the same PIN as the lock screen). After a
successful login the session stays authenticated until it is idle for
**5 minutes**, after which it times out and you must log in again. Each accepted
command resets the idle timer.

- `AUTH` with no argument logs you out (or prints usage if you were not logged
  in).
- `LOGOUT` ends the session explicitly.
- A wrong PIN drops any active session, so the next command runs unprivileged
  instead of inheriting the old one.
- Locking the badge (any return to the lock screen, also by auto-lock) ends the
  sessions of USB and the BLE console, also while
  [Keep USB unlocked](/guide/lock-and-pin/#keep-usb-unlocked) is active.
- A new badge PIN ends every session; only the one that ran `PIN CHANGE` stays
  open.
- Closing the serial port, pulling the USB cable, a USB suspend by the host
  (for example when the computer sleeps) or another computer or virtual machine
  taking over the badge ends the USB session, so the next
  program that opens the port has to log in. The BLE console belongs to the device
  that first typed into it; when that device disconnects, the BLE console
  session ends. Other Bluetooth connections do not affect it.
- Each of these ends also discards a half-typed line, an open multiline paste and
  an unfinished file upload of that console.
- The command history belongs to the session. USB and the BLE console each keep
  their own, it is filled and recalled only while that console is logged in, and
  every end of the session (logout, a wrong PIN, the timeout, locking,
  disconnecting) wipes it. Lines that carry a PIN, passphrase or other secret
  (`AUTH`, `PIN`, `PASTE`, `WIFI`, `BACKUP`, `TOTP`, `PASSWORD`) are never stored.

:::caution[Remote PIN attempts]
`AUTH` and `PIN CHANGE` count on the remote badge PIN counter, which PIV and the
browser's FIDO2 PIN share; the keypad has its own counter (see
[Keypad and remote attempts](/security/pin-lockout/#keypad-and-remote-attempts)).
After three wrong remote PINs `AUTH` answers
`ERROR: Remote PIN entry blocked. Enter the PIN on the badge keypad to allow it again.`
until the PIN is entered correctly on the keypad. While the badge is in a keypad
PIN lockout, only `PING` is accepted; every other command (including `AUTH`) is
refused with the reason (the seconds left, or a lost PIN record that needs a
factory reset on the badge) until the lockout expires.
:::

`INFO`/`DEBUG` log lines are also shown only on a console that is logged in: USB
and BLE each follow their own session. Nothing below `WARN` appears before the
first login, boot messages included. Errors and warnings reach every console so
problems stay visible. UART0 carries no console unless a development build
turns on the [UART0 console](/dev/build-system/#uart0-console).

### Per-command authentication

Some commands carry their own `requiresAuth` flag, so they need a logged-in
session **even in builds where secure serial is disabled**. These are the
commands that mutate persistent state or touch secret material, for example
`REBOOT`, `BOOTLOADER`, `TZ`, the whole `NVS`, `PIN`, `TR01`, `WIFI`,
`ALARM`, `MODULE`, `BACKUP`, `GPG`, `TOTP`, `PASSWORD`, `VFAT`, `PLUGIN` and
`LANG` groups.

The auth check is applied at the group level. That means even a read-only
subcommand such as `NVS LIST` or `TR01 STATUS` requires authentication, because
its parent command is gated. The only consistently open commands are the
diagnostics listed below plus the time/display setters.

Commands that do **not** require authentication: `HELP`, `PING`, `STATUS`,
`MEM`, `MEMINFO`, `CPU`, `ERROR_LOG`, `GET_TIME`, `GET_DATE`, `SET_TIME`,
`SET_DATE`, `SET_NAME`, `SET_INFO`, `SET_INFO2`, and the `VCARD` group. In a
build with secure serial enabled these still require a prior `AUTH`, except
`PING`.

## Discovering commands

`HELP` prints every registered command grouped by module, including the
subcommands of grouped commands such as `NVS`, `TR01` or `PLUGIN`. Before
`AUTH` it lists only the commands that run without a session:

```
> HELP
=== Available Commands ===

[system]
  HELP                 Show available commands
  PING                 Check if device is responsive
  ...
```

Grouped commands use `<GROUP> <SUBCOMMAND> [args]` syntax. Typing the bare group
name, `<GROUP> HELP`, or `<GROUP> ?` prints just that group's subcommand list:

```
> NVS
Usage: NVS <subcommand> [args]
Subcommands:
  LIST [namespace]           List entries (optional namespace filter)
  READ <ns> <key>            Read key value
  ...
```

## A practical orientation

A few things you will reach for often:

- **Liveness check:** `PING` returns `PONG`. It is the one command that always
  works, even during a PIN lockout.
- **System state:** `STATUS` shows free heap and uptime. `MEM` and `MEMINFO`
  give heap/PSRAM detail; `CPU` measures aggregate load over about 250 ms.
- **Reflash without the FLASH button:** the web flasher does it with the badge PIN. By hand,
  authenticate, send `BOOTLOADER` and
  press <kbd>Y</kbd> on the badge. It reboots into USB download mode so you can
  flash. After flashing, the chip reboots back into the
  new firmware automatically. See [First flash](/start/first-flash/) for the full
  procedure.
- **Restart:** `REBOOT` restarts the device (requires auth).
- **Clock:** `SET_TIME HH:MM:SS` and `SET_DATE DD.MM.YYYY` set the clock;
  `SET_DATE` also accepts a Unix timestamp, for example
  `echo "SET_DATE $(date +%s)" > /dev/ttyACM0`.
- **Inspect storage:** `NVS LIST` walks the non-volatile key/value store;
  `TR01 SLOTS` summarises secure-element slot usage.
- **Speech output:** `A11Y` prints a text description of every screen on
  this console for a screen reader; `A11Y ON` sends it over USB, BLE or as
  keyboard input. Only the shell switches it, see
  [Accessibility](/power/accessibility/).
- **Danger zone:** destructive commands require an explicit confirmation token,
  for example `NVS CLEAR YES` and `TR01 WIPE CONFIRM` (the full factory reset).
  The `PIN DURESS` command arms a self-destruct PIN. Treat these with care.

## Binary uploads

A few commands (the `PLUGIN UPLOAD*` family and `VFAT RECEIVE`) switch the
console into a raw byte-streaming mode: the badge replies `READY`, then consumes
exactly the announced number of bytes from the serial stream and verifies a
CRC-32 before committing the file. While streaming, normal line parsing of that
console is bypassed; the other console keeps working. Use the supplied tooling
(for example `tools/upload.py`) rather than pasting binary by hand.

## Next steps

- [Serial command reference](/dev/proto/serial-commands/) - the complete,
  source-verified command table.
- [First flash](/start/first-flash/) - reflash via the `BOOTLOADER` command.
- [Accessibility](/power/accessibility/) - the `A11Y` speech output and the
  `LISTNAV` list navigation.
