---
title: Serial command reference
description: Complete, source-verified reference of every serial command registered by the firmware, grouped by module, with arguments and AUTH gating.
sidebar:
  order: 14
---

This is the complete reference of serial commands actually registered in the
firmware, verified against the command-registration code. For connecting and the
authentication model, see the [serial console](/power/serial-console/) page.

## How commands are registered

Each command is registered through `getCommandRegistry().registerCommand(...)`
with a `Command` descriptor (`components/serial_cmd/include/serial_cmd/ICommandRegistry.h`).
Grouped commands carry a `SubCommand` table and dispatch with
`dispatchSubCommand()` (`components/serial_cmd/include/serial_cmd/SubCommand.h`).

The descriptor's `requiresAuth` boolean is the source of truth for the "AUTH"
column below. Two rules combine at dispatch time
(`components/serial_cmd/src/CommandRegistry.cpp`):

1. With `FEATURE_SECURE_SERIAL` enabled (the default), every command except
   `PING` and `AUTH` requires a prior `AUTH <pin>` regardless of its flag. A
   badge without a PIN (before the first-start setup) has no PIN to send: there
   a bare `AUTH` over USB opens the USB session, for example to install plugins
   or languages before the badges are handed out. The BLE console gets no such
   session. `AUTH <pin>` on such a badge is refused without touching any
   session or counter. Once a PIN is set, that session ends before the next
   command.
2. The per-command `requiresAuth` flag gates the command even when secure serial
   is disabled.

Auth is checked at the **group level**: every subcommand of an AUTH-gated group
needs authentication, including read-only ones.

The session is **per transport**: USB CDC (with UART0 when the
[UART0 console](/dev/build-system/#uart0-console) is on) and the BLE serial console
each have their own `AUTH` state and timeout. Locking the badge and a new badge
PIN end both sessions; only the session that ran `PIN CHANGE` stays open. USB
suspend, disconnect and closing the serial port (DTR goes from set to clear) end
the USB session. The BLE console is
bound to one connection, the first that writes to the NUS RX characteristic while
subscribed to TX over an encrypted, MITM-authenticated link to a bonded peer;
RX bytes of other connections are dropped, TX goes to that connection only, and
its disconnect ends the BLE session. Every end of a session through these events
also discards the partial command line, the multiline paste and the armed binary
upload of that transport; `LOGOUT`, a wrong PIN, a new PIN and the timeout end the paste and
the upload as well. Echo and command output are
returned only to the transport the command came from, and the argument of
`AUTH` is echoed as `*` (also after leading blanks). USB CDC, UART0 and the BLE
console each assemble their own command line with their own escape-sequence and
UTF-8 state, so bytes of one transport never change or discard the line of
another, and the badge reads the transports in turn, one byte each. A multiline
paste and a binary upload take input only from the transport that started them;
the other transports keep running commands meanwhile.

A command line holds at most 255 characters. A longer line never runs: the
shell discards it with `ERROR: line too long`. During a multiline paste such a
line also ends the paste with `ERROR: paste aborted`, nothing of it is stored.
<kbd>Ctrl</kbd>+<kbd>C</kbd>
and <kbd>Ctrl</kbd>+<kbd>U</kbd> wipe the pending line. `TOTP ADD`, `CHALRESP` and
`WIFI CONNECT` reject an argument longer than its field instead of shortening it. Payloads that exceed one line
(`ATTEST IMPORT`, `GPG RECV_IMPORT`, `GPG MYCERT_IMPORT`, `VCARD SET`, `VCARD ADD`) use a
multiline paste that ends with `---` on its own line or is cancelled with `ABORT`.
After the last line, `ABORT`, a paste that is too large or an overlong line the
shell drops everything the transport still sends until it was quiet for 500 ms,
so the rest of a pasted text never runs as commands. Only then the prompt
returns, after `ERROR: rest of the paste discarded` if text was dropped; a tool
waits for that prompt before it sends the next command.
Each pasted line keeps the session alive. A paste that receives no line for
30 seconds ends with `ERROR: paste timed out`; the lines after it are commands
again.

While the badge PIN is blocked, every command except `PING` is answered with the
reason: `ERROR: PIN locked. Wait <n> seconds.` while the recovery timer runs,
`ERROR: PIN data lost. Factory reset on the badge required.` when the PIN record
is lost, and `ERROR: Secure element error. Try again.` when the secure element
cannot be read.

The command history (<kbd>Up</kbd> / <kbd>Down</kbd>) belongs to the session: each
transport has its own, lines are stored and recalled only while that transport is
authenticated, and every end of the session (`LOGOUT`, timeout, lock, disconnect)
wipes it. Lines of commands
whose arguments carry a secret are never stored: `AUTH`, `PIN`, `PASTE`, `WIFI`,
`BACKUP`, `TOTP`, `PASSWORD` and, in the agent build, `DBG`. A module marks such a
command with `secretArgs` in its `Command` registration.

### Confirmation on the badge

`BOOTLOADER`, `TR01 RMEM_READ`, `GPG RECV_CROSS_SIGN` and `PIV PIN BADGE` or `PIV PIN OWN` ask on the badge before
they act. The shell prints `Confirm on the badge: press Y within 30 s`, the badge
shows the question, and the shell reads no input until <kbd>Y</kbd> or
<kbd>N</kbd> is pressed. After <kbd>N</kbd>, 30 seconds without a key or the end
of the session the command ends with `ERROR: Not confirmed on the badge`. While
the badge shows a PIN entry the command ends at once with
`ERROR: Badge busy, close the PIN entry or prompt it shows first`. A tool waits
for the prompt with a timeout above 30 seconds. In the agent debug build the
shell reads `DBG` lines during the wait.

## Global commands

### System

| Command | Arguments | AUTH | Description |
|---------|-----------|------|-------------|
| `HELP` | - | No | List the registered commands, including subcommands; without an authenticated session only the commands that run without one |
| `PING` | - | No | Liveness check; replies `PONG` (works even during PIN lockout) |
| `VERSION` | - | No | Firmware version, plugin host API level, build profile, TROPIC01 firmware versions read at boot (`TR01 FW: riscv=<x.y.z> spect=<x.y.z>`, followed by `update_recommended` when the RISC-V firmware is older than 2.2.0; `TR01 FW: unknown` when the read failed), data level (`Data level: stored=<n> min=<n>`; `stored=none` while the full wipe has not completed), the last system lockdown (`Last lockdown: <reason> (<detail>)`, stored in NVS by the lockdown and kept until the next NVS wipe; `none` if there was none), and the last stored firmware-check result |
| `STATUS` | - | No | Free heap, min free heap, uptime |
| `MEM` | - | No | Heap / internal DRAM / DMA / PSRAM usage |
| `MEMINFO` | - | No | Detailed per-region heap and FreeRTOS task watermarks |
| `CPU` | - | No | Measure aggregate CPU load over ~250 ms |
| `ERROR_LOG` | `[CLEAR]` | No | Dump the error log; `CLEAR` resets it |
| `REBOOT` | - | Yes | Restart the device |
| `BOOTLOADER` | - | Yes | Reboot into USB download (flash) mode, after a [confirmation on the badge](#confirmation-on-the-badge); the agent debug build does not ask |
| `SHIPMODE` | - | Yes | Enter ship mode: draw the ship-mode notice on the display, then disconnect the battery for storage/shipping |
| `PASTE` | `<text>` | Yes | Append text into the active on-device T9 input view; a password field shows it masked |

### Authentication

Registered only when `FEATURE_SECURE_SERIAL` is enabled (the default).

| Command | Arguments | AUTH | Description |
|---------|-----------|------|-------------|
| `AUTH` | `[<pin>]` | No | Authenticate with the badge PIN (remote attempt counter); no argument logs out, or opens a USB session on a badge without a PIN. The [duress PIN](/security/duress/) starts the full wipe |
| `LOGOUT` | - | No | End the authenticated session |

### Time

| Command | Arguments | AUTH | Description |
|---------|-----------|------|-------------|
| `GET_TIME` | - | No | Print current local time |
| `GET_DATE` | - | No | Print current local date |
| `SET_TIME` | `HH:MM:SS` | No | Set the time of day; on an unset clock the clock stays unset until a date is set |
| `SET_DATE` | `DD.MM.YYYY` or `<unix_seconds>` | No | Set the date, or full clock from a Unix timestamp, and mark the clock as set; a date that does not exist or lies before the firmware build date is refused |
| `TZ` | `[offset]` or `DST [ON\|OFF]` | Yes | Without an argument print the timezone offset in hours from UTC (`+2`, `-5`, `+0`). With one set it like **Settings → Timezone**: whole hours from `-12` to `+14`, sign optional; applied to the clock at once and stored in NVS (`rtc`/`tz_offset`). Replies `OK: Timezone set to <offset>` or `ERROR: Invalid offset. Use -12 to +14 hours`. The offset is standard time; `TZ DST` prints daylight saving time (`on`/`off`), `TZ DST ON` or `TZ DST OFF` switches it like the question after the **Settings → Timezone** slider: while on, local time is one hour ahead of the offset; stored in NVS (`rtc`/`dst`). Replies `OK: Daylight saving time on`/`off` |

### Display

| Command | Arguments | AUTH | Description |
|---------|-----------|------|-------------|
| `SET_NAME` | `<text>` | No | Set the lock-screen display name |
| `SET_INFO` | `<text>` | No | Set info line 1 |
| `SET_INFO2` | `<text>` | No | Set info line 2 |
| `BRIGHTNESS` | `[percent]` | Yes | Without an argument print the backlight level (`40%`). With one set it like **Settings → Brightness**: `0` to `100`, applied at once and stored in NVS; a value above `0` switches the light on |
| `AUTOSLEEP` | `[minutes]` | Yes | Without an argument print the lock-screen sleep interval (`5 min`, a stored interval below one minute as `1 min`). With one set it like **Settings → Sleep Interval**: `0` (no timer wakeup) to `60`, stored in NVS |

### NVS (`NVS`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `LIST` | `[namespace]` | List entries, optionally filtered by namespace |
| `READ` | `<ns> <key>` | Read and print a key's value |
| `DEL` | `<ns> [key]` | Delete a key, or the whole namespace if key omitted; refused for the namespaces that hold security state: `boot_profile` (wipe markers), `pin`, `openpgp`, `fido2`, `mod_2fa`, `mod_piv_pin`, `keystore` and `mgmt` |
| `CLEAR` | `YES` | Erase every namespace except those `DEL` refuses (confirmation token `YES` required); PINs, card states and secure element data stay |

### PIN management (`PIN`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `STATUS` | - | Show keypad retries / lockout / set state and remote retries / blocked state |
| `CHANGE` | `<currentPin> <newPin>` | Change the badge PIN (4-8 digits; the current PIN uses a remote attempt) |
| `DURESS` | `<currentPin> <pin>` | Arm the self-destruct PIN (wipes the badge when entered); the current badge PIN counts as a remote attempt |
| `DURESS_CLEAR` | - | Disarm the self-destruct PIN |

### TROPIC01 secure element (`TR01`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `STATUS` | - | Show secure-element session status |
| `INFO` | - | Show chip ID and firmware versions |
| `SESSION` | - | Start or restart the SE session |
| `SLOTS` | - | Summarise ECC and R-Memory slot usage |
| `RMEM_READ` | `<slot>` | Read and hex-dump an R-Memory slot, after a [confirmation on the badge](#confirmation-on-the-badge) that names the slot. A slot can hold a private key |
| `ECC_DEL` | `<slot>` | Delete an ECC key slot; refused for slot 0 (attestation key, signs the OpenPGP card state) |
| `RMEM_DEL` | `<slot>` | Erase an R-Memory slot; refused for slot 0 (device secret of the PINs), 5 (PIV state) and 500 (write journal) |
| `RESYNC` | - | Resync the SE session and cache |
| `CACHE_REBUILD` | - | Rebuild the slot cache from the chip |
| `CLEANUP` | - | Erase records whose header names a module that does not own the slot, then rebuild the cache |
| `WIPE` | `CONFIRM` | Full factory reset, the same as the duress PIN: SE data, NVS, key store, FAT volume and core dump, then restart (confirmation token required) |

### WiFi (`WIFI`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `SCAN` | - | Scan for networks (deduplicated, sorted by RSSI); an access point and a station connection stay up, a radio turned on for the scan is turned off again |
| `STATUS` | - | Show radio state, last failure reason, the access point (in AP modes) and saved configuration |
| `ON` | `[sta\|ap\|sta_ap]` | Enable the radio (default STA); with a saved network, start connecting and return without waiting. `ap` and `sta_ap` start an access point and print its SSID, security and password |
| `OFF` | - | Disable the radio |
| `CONNECT` | `<ssid> <password>` | Start connecting with new credentials, which are saved once the connection works. A failed attempt keeps the network saved before; with none saved, the new one is saved unless the password was rejected. Prints the address if already connected, else `OK: connecting, see WIFI STATUS` |
| `TIMEOUT` | `[ms]` | Get or set the connect timeout (3000-60000 ms) |
| `IP` | `[DHCP \| STATIC <ip> <gateway> <netmask>]` | Without an argument print `DHCP` or `STATIC <ip> <gateway> <netmask>` of the saved network. With one change it like the IP step of **Settings → WiFi → WiFi Setup**, then start connecting like `CONNECT`; `ERROR` without a saved network or for an address that is not a dotted IPv4 address |
| `SECURITY` | `[OPEN\|WEP\|WPA\|WPA2\|WPA3]` | Without an argument print the security of the saved network. With one change it like the encryption step of the setup, then start connecting like `CONNECT`. `OPEN` drops the stored password; the other types need one, so set the network with `CONNECT` first, which uses `WPA2` (or `OPEN` without a password) |
| `FORGET` | - | Turn the radio off and erase the saved WiFi configuration, including the station configuration of the WiFi driver (NVS namespaces `wifi` and `nvs.net80211`); `ERROR` if an erase fails |

The access point of `ap` and `sta_ap` has the SSID `CDC-Badge`, without any
device identifier, and uses WPA2-PSK with a 12-character password drawn at
random each time an AP mode is enabled. The badge is `192.168.4.1` on that
network and hands out addresses by DHCP to at most 4 stations. `WIFI STATUS`
shows the password again and the number of connected stations; `WIFI OFF` ends
the access point.

Security names in `SCAN` and `STATUS`: `OPEN`, `WEP`, `WPA`, `WPA2`, `WPA3`,
`WPA/WPA2`, `WPA2/WPA3`, `WAPI`, `OWE`, `DPP`, and for enterprise networks
`WPA-E`, `WPA2-E`, `WPA3-E`, `WPA2/WPA3-E`.

SSIDs come from the air. In the output of `SCAN`, `STATUS` and `ON` every control
character (C0, DEL, C1) and every byte that is not valid UTF-8 is shown as `?`.

### Alarms (`ALARM`, AUTH-gated)

The same alarms and rules as **Main Menu → Alarms** (see [Alarms](/guide/alarms/)).

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `LIST` | - | List every alarm of the user and of plugins, one reply line each |
| `ADD` | `<HH:MM> [<repeat> [<label>]]` | Add an enabled alarm of the user at local time `HH:MM`; replies `OK <id>` |
| `DEL` | `<id>` | Delete an alarm, also one of a plugin; a ringing alarm stops at once |
| `CLEAR` | - | Delete every alarm of the user and of plugins, the same as **Delete all** in the menu; a ringing alarm stops at once; replies `OK <count>` |
| `ON` | `<id>` | Enable an alarm |
| `OFF` | `<id>` | Disable an alarm; drops a pending snooze, a ringing alarm stops at once |
| `SNOOZE` | - | Snooze the ringing alarm, the same as <kbd>N</kbd> on the alarm screen |
| `STOP` | - | Stop the ringing alarm, the same as <kbd>Y</kbd> on the alarm screen |

`HH:MM` has two digits each, hour `00`-`23`, minute `00`-`59`. `<repeat>` is
`once` (the default: the next occurrence of the time, today or tomorrow),
`daily`, `weekdays` (Monday to Friday), `weekend`, or a comma list of the days
`Mo`, `Tu`, `We`, `Th`, `Fr`, `Sa`, `Su` with each day at most once; all words
are case-insensitive. The label is the rest of the line after `<repeat>`, at
most 32 characters, so a label needs `<repeat>` before it.

The replies use the framing of [plugin command replies](#plugin-command-replies):
`LIST` sends one line per alarm starting with `| `, and every subcommand ends
with one status line, `OK` (`OK <id>` for `ADD`, `OK <count>` with the number
deleted for `CLEAR`) or `ERR <reason>`.

```text
| <id> <HH:MM> <repeat> <on|off> <owner> <next> [<label>]
```

- `<repeat>` is written as above, a day list from Monday on; a list that
  matches `daily`, `weekdays` or `weekend` is written as that word.
- `<owner>` is `system` for an alarm of the user, `plugin:<id>` for one of a
  plugin.
- `<next>` is the next ring in local time, `YYYY-MM-DDTHH:MM`, or `-` for a
  disabled alarm or while the clock is not set.
- `<label>` is UTF-8 and may contain blanks; it is absent without a label.

| Status | Meaning |
|--------|---------|
| `ERR bad_time` | `HH:MM` missing or out of range |
| `ERR bad_days` | `<repeat>` is not one of the forms above |
| `ERR label_too_long` | Label longer than 32 characters |
| `ERR bad_id` | `<id>` is not a decimal number |
| `ERR not_found` | No alarm with that id |
| `ERR clock_not_set` | `ADD` or `ON` while the clock is not set |
| `ERR full` | All 64 alarms of the shared pool exist |
| `ERR passed` | `ON` for a one-shot alarm whose time has passed |
| `ERR not_ringing` | `SNOOZE` or `STOP` while no alarm rings |
| `ERR no_mem` | No PSRAM for the copy of the list |

A change from the console shows no message on the badge. An alarm list open on
the badge shows the change once it is shown again.

### Module control (`MODULE`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `LIST` | - | List modules with state and slot errors |
| `ENABLE` | `<name>` | Enable a module (persistent) |
| `DISABLE` | `<name>` | Disable a module (persistent) |

### USB services (`USBSVC`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `LIST` | - | List USB services with state and endpoint cost. `piv`, `oath`, `otp`, `openpgp`, `hsmauth` and `fido` (FIDO over the smart card) are the card applications inside `ccid`; `ykman config usb` [switches them](/dev/proto/yubico-management/#changing-the-configuration) too |
| `ENABLE` | `<id>` | Enable a USB service (persistent) |
| `DISABLE` | `<id> [CONFIRM]` | Disable a USB service (persistent); `cdc` needs `CONFIRM` |
| `UNLOCK_LIMIT` | `[minutes]` | Without an argument print the time limit of the USB keep-unlocked mode (`60 min`, `0 min` for no limit). With one store it like **Settings → USB → USB Unlock Limit**: `0` (no limit) to `480`; it applies from the next start of the mode |

### Bluetooth (`BLE`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `STATUS` | - | Show whether the radio is on, its address, whether a host is connected, the connections in use (`Links`, with both in use the badge stops advertising) and whether it advertises; `Failed: restart the badge` when Bluetooth could not be stopped |
| `ON` | - | Turn Bluetooth on, like the switch of **Settings → Bluetooth** |
| `OFF` | - | Turn Bluetooth off; a BLE console session ends with it. Refused with `ERROR: speech output uses Bluetooth, A11Y OFF first` while the [speech output](/power/accessibility/#bluetooth-while-speech-output-uses-it) uses Bluetooth |

Turning the BLE serial console on or off is `MODULE ENABLE mod_ble_serial` or
`MODULE DISABLE mod_ble_serial`; the module needs Bluetooth on (`BLE ON`).

### Beacon (`BEACON`, AUTH-gated)

The switches and the name of **Settings → Bluetooth → Beacon**.

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `STATUS` | - | Show the send switch, whether the beacon is on air (`Active`), the background search switch, the name and how the last transfer sent by this badge ended (`Sent: failed while <step>: <reason>`) |
| `ON` | - | Send the beacon; turns Bluetooth on. `ERROR: Bluetooth did not start, restart the badge` if that fails; the switch stays on |
| `OFF` | - | Stop sending the beacon |
| `SEARCH` | `ON\|OFF` | Switch the background search for known badges |
| `NAME` | `[<name>]` | Set the beacon name, at most 31 bytes as UTF-8; without a name the default name applies again |

### Favorites (`FAV`, AUTH-gated)

The four slots of the unlocked screen, as **Settings → Favorites** edits them.
Slots count from `1` to `4`. `<id>` is a stable menu action id (`bt.power`,
`settings.wifi`, `plugin:<plugin id>`, see
[Menu actions and favorites](/dev/ui-framework/#menu-actions-and-favorites));
`<icon>` is an icon name (`sun`, `glyph:03`), case-sensitive.

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `LIST` | - | One line per slot: `<slot> <id> <icon>`, `<icon>` is `-` while the slot shows the icon of its action; an empty slot is `<slot> -` |
| `IDS` | - | One line per action of this badge (built-in actions, entries of started modules, installed plugins): `<id> <icon> <name>`; `<icon>` is the icon of the action, `own` for the icon of a plugin, `-` for none (`SET` then needs `<icon>`) |
| `SET` | `<slot> <id> [icon]` | Put an action into a slot; the action must exist on this badge, and one without an icon of its own needs `<icon>` |
| `ICON` | `<slot> <icon>` | Change the icon of a filled slot |
| `MOVE` | `<slot> LEFT\|RIGHT` | Swap a filled slot with its neighbor |
| `DEL` | `<slot>` | Empty a slot |

The unlocked screen shows a change at once, also while it is on screen.

### Agent debug (`DBG`, AUTH-gated, agent build only)

Present only in firmware built with the `cdc_badge_agent` environment and
accepted from USB CDC only. Every reply is one line of JSON ending in a CRC32
field. The charger is only read, never written. While the main loop stalls
for 3 s, the firmware sends one `main_stall` line without a request. See [Agent debug interface](/dev/agent-debug/) for
the protocol.

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `HELLO` | - | Protocol version, capabilities, framebuffer format, reset reason, boot counter |
| `SCREEN` | - | Last panel frame as base64 1-bit bitmap with CRC32 |
| `VIEW` | - | View stack and description of the top view or modal |
| `KEY` | `<key>[+<key>][:L\|:ms]` | Inject a key press, long press or chord |
| `KEYS` | `<step> [<step>...]` | Play up to 64 key specifications and waits `~<ms>` with badge-side timing |
| `SYNC` | - | Report whether the UI has settled |
| `STATE` | - | View stack, PIN, heap, uptime, reset state and main loop period |
| `EVENTS` | - | Event ring from RTC memory: boot, sleep, wake, charger, lockdown and main loop stall events |
| `CRASH` | - | Reset reason and summary of the core dump stored in flash |
| `LOG` | `[count]` | Newest entries of the warning and error log |
| `CHARGER` | `[FAULT]` | BQ25895 registers REG00 to REG14, raw and decoded; `FAULT` also reads REG0C, which clears latched faults |
| `CHARGER` | `WATCH <s>` | Record charger changes into the event ring every `s` seconds (5 to 3600, 0 stops) |
| `CHARGER` | `HOLDCFG <s>` | Pause the periodic charger configuration service for up to 120 s (0 resumes) |
| `SLEEP` | `<seconds> [FORCE]` | One lock-screen light sleep with a timer wakeup after 5 to 300 s; refused while the charger input current limit is above 500 mA unless `FORCE` is given |
| `TASKS` | - | Task list with stack low-water marks |
| `MEM` | - | Heap regions |
| `SPANS` | - | Timing probes: count, last and longest duration |
| `BLE` | - | BLE radio state, connections with link security and subscriptions |
| `SE` | `[first [count]]` | Used R-Memory slots of a range with their length (never content), used ECC slots |
| `USB` | - | USB services, endpoint usage and replug state |
| `PLUGINS` | - | Installed plugins with run state and the foreground plugin |
| `BOOTFAIL` | `PANIC\|HANG\|OFF` | Test of the crash-loop escape: every following boot panics or hangs before the main loop until the escape enters the ROM download mode; `OFF` disarms |

The agent build also contains a crash-loop escape that needs no command: after
3 consecutive boots that do not reach the main loop it restarts into the ROM
download mode, see [Crash-loop escape](/dev/agent-debug/#crash-loop-escape).

## Module commands

These commands are registered by their respective modules and are present only
while the module runs: it is built in (`main/CMakeLists.txt` MODULES list),
enabled and started. A module registers its commands when it starts and removes
them when it stops, so after `MODULE DISABLE <name>` they answer
`ERROR: Unknown command` and are missing from `HELP`, and `MODULE ENABLE <name>`
brings them back.

### GPG card (`GPG`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `STATUS` | - | Show keys, fingerprints and counters |
| `GENERATE` | `<curve> <user_id>` | Generate SIG+DEC+AUT keys (curve `1`=Ed25519, `2`=P-256) |
| `EXPORT` | - | Print the own OpenPGP public key (armored, with certifications) |
| `RESET` | `[token]` | Two-step destructive reset of all GPG keys |
| `RECV_LIST` | - | List public keys received from peers (with their list index) |
| `RECV_INFO` | `<index>` | Show a received peer key's details |
| `RECV_DELETE` | `<index> [fingerprint]` | Delete a received peer key. With the fingerprint, or at least its first 16 hex digits (spaces allowed), the command refuses with `ERROR: fingerprint does not match the key at this index` when another key is at the index. Prints user ID and fingerprint of the key |
| `RECV_IMPORT` | - | Import a peer public-key wire payload into the received store (paste hex, end with `---` or `ABORT`) |
| `RECV_CROSS_SIGN` | `<index> [fingerprint]` | Cross-sign a received peer key with the badge SIG key, after a [confirmation on the badge](#confirmation-on-the-badge) that shows user ID and fingerprint. The fingerprint works as for `RECV_DELETE`; refused while the touch policy of the SIG key is not Off |
| `RECV_EXPORT` | `<index>` | Export a received peer key as an ASCII-armored OpenPGP block (encryptable; adds our cross-signature once cross-signed) |
| `MYCERT_LIST` | - | List third-party certifications collected on the own key |
| `MYCERT_DELETE` | `<index>` | Delete a stored certification on the own key |
| `MYCERT_IMPORT` | - | Import a certification-return payload onto the own key (paste hex, end with `---` or `ABORT`) |
| `UIF` | `[<key> <mode> [CONFIRM]]` | Without arguments list the touch policy of `SIG`, `DEC`, `AUT` and `ATT` (attestation). With them set it like **GPG → Settings → Touch policy**; `<mode>` is `OFF`, `CACHED`, `ON`, `CACHED_FIXED` or `FIXED`. A mode that asks less often than the current one is refused, it needs the confirmation on the badge. A permanent mode (`CACHED_FIXED`, `FIXED`) needs `CONFIRM` and stays until `GPG RESET` |
| `RSA_SELFTEST` | `[bits]` | Agent debug build (`cdc_badge_agent`) only: run the software-RSA self-test (gen/sign/verify/decrypt), default `2048` |

### PIV card (`PIV`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `TOUCH` | `[<key> OFF\|CACHED\|ALWAYS]` | Without arguments list each PIV key that exists as `<key> <policy>` (`9A ALWAYS`). With them raise its touch policy like **Settings → PIV touch**: only a stricter policy is accepted (`OFF` < `CACHED` < `ALWAYS`), and only a PIV reset lowers it again |
| `PIN` | `[BADGE\|OWN]` | Without arguments show which PIN opens PIV. With one switch it like **Settings → PIV PIN** after a confirmation on the badge: `BADGE` is the badge PIN (default), `OWN` an own PIN (`123456`) with PUK (`12345678`), needed for `ykman piv access set-retries`, `change-puk` and `unblock-pin` |

### Keyboards (`USBHID`, `BLEHID`, `BLEKBD`, AUTH-gated)

| Command | Subcommand | Arguments | Description |
|---------|------------|-----------|-------------|
| `USBHID` | `UNICODE` | `[ASCII\|WINDOWS\|LINUX\|MACOS]` | Unicode input method of the USB keyboard (module `mod_usbhid`, **Settings → USB → USB Keyboard**); without an argument print it |
| `USBHID` | `LAYOUT` | `[AUTO\|US\|<code>]` | Host keyboard layout, the same setting as `BLEHID LAYOUT` |
| `BLEHID` | `STATUS` | - | State of the badge as Bluetooth keyboard of a host, its Unicode input method and the host keyboard layout, as **Settings → Bluetooth → BLE Keyboard → Status** shows them |
| `BLEHID` | `START` | - | Start advertising like the BLE Keyboard menu; a host that pairs is confirmed with Y on the badge |
| `BLEHID` | `STOP` | - | Stop advertising and the connection like the BLE Keyboard menu |
| `BLEHID` | `DISCONNECT` | - | Disconnect the host like the BLE Keyboard menu; `ERROR: no host connected` without one |
| `BLEHID` | `UNICODE` | `[ASCII\|WINDOWS\|LINUX\|MACOS]` | Unicode input method of the badge as Bluetooth keyboard of a host (module `mod_blehid`, **Settings → Bluetooth → BLE Keyboard**); without an argument print it |
| `BLEHID` | `LAYOUT` | `[AUTO\|US\|<code>]` | Keyboard layout of the host the badge types into, one setting for the BLE and the USB keyboard (**Keyboard layout** in both keyboard menus). `AUTO` (the default) uses the keyboard map of the UI language, US without one; `<code>` is a keyboard map the badge has (`kbd_<code>.json`, see [Languages](/power/languages/#keyboard-maps)). Prints `<choice> -> <layout in use>`, with ` (map missing)` while a chosen map is missing and typing uses US; with an argument `OK: keyboard layout ...`, or the usage with the choices the badge has |
| `BLEKBD` | `LAYOUT` | `[AUTO\|US\|<code>]` | Layout of external Bluetooth keyboards (module `mod_blekbd`, **Settings → Bluetooth → External keyboard layout**), a setting of its own with the choices and output of `BLEHID LAYOUT` |

Each setting is stored in NVS and applies at once.

### Speech output (`A11Y`, AUTH-gated)

| Command | Arguments | Description |
|---------|-----------|-------------|
| `A11Y` | - | Switch the live output of this console on or off (not stored): every announcement is printed above its prompt, the current view at once when it turns on. It ends with the console's session. Replies `OK: live output on`/`off` |
| `A11Y SHOW` | - | Print the description of the current view once |
| `A11Y ON` | `[USB] [BLE] [KBD]` | Refused with `ERROR: Set a badge PIN, then log in with AUTH <pin>` in the session a bare `AUTH` opens on a badge without a PIN. Speech output on the listed transports, stored in NVS (`a11y`/`a11y_out`, written on a change only): USB CDC and the BLE console get the announcements above the prompt, without log lines; KBD types them through the keyboard (the USB keyboard while it runs, else the BLE keyboard) as one line per announcement, each line followed by `. `, with every control character typed as a space and no control key. Without a list the stored transports, else KBD |
| `A11Y OFF` | - | Speech output off; the transports stay stored |
| `A11Y INFO` | - | Speech output and its transports, the pauses (BLE and KBD after the Bluetooth emergency off until restart, KBD after an auto-type until hold 5), live output of this console, the Bluetooth state while a stored transport needs Bluetooth (on or off, advertising, bonded host connected, BLE serial for `BLE`), keyboard connected (USB or BLE), list navigation, status line (time, date, battery, charging) |
| `LISTNAV` | `[SCROLL\|NUMBERS]` (any case) | List navigation of lists and context menus, stored in NVS (`a11y`/`list_nav`, written on a change only) and applied at once; without an argument print it. Replies `OK: list navigation <mode>` |

Only the shell switches the speech output; no menu does, and the settings backup does not hold it. A factory reset turns it off. See [Accessibility](/power/accessibility/).


### FIDO2 attestation (`ATTEST`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `EXPORT` | - | Print the attestation public key (P-256, uncompressed, hex) for CA signing |
| `IMPORT` | - | Import a CA-signed attestation certificate (paste hex DER, end with `---` or `ABORT`) |
| `CLEAR` | - | Remove the imported certificate, revert to self-signed |
| `RPID` | `[<rp-id> ...\|NONE]` | Show, replace or remove the RP IDs that may get an enterprise attestation, 255 characters in all; every change switches enterprise attestation off |

See the [attestation page](/security/attestation/) for the full import flow.

### 2FA / OATH (`TOTP` and `CHALRESP`, AUTH-gated)

| Command | Subcommand | Arguments | Description |
|---------|------------|-----------|-------------|
| `TOTP` | `LIST` | - | List all 2FA entries |
| `TOTP` | `ADD` | `<type:totp\|hotp\|cr> <name> <secret> [issuer] [digits] [period] [algo:sha1\|sha256\|sha512] [counter]` | Add a TOTP, HOTP or CR entry; numbers are plain decimal, other words are rejected |
| `TOTP` | `DEL` | `<index>` | Delete an entry by index |
| `TOTP` | `GET` | `<index>` | Generate a code by index |
| `CHALRESP` | - | `<name> <hex-challenge>` | Compute the HMAC challenge-response (SHA-1 or SHA-256, per entry) for a CR entry |

### Password vault (`PASSWORD`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `LIST` | - | List password entries (sorted by title) |
| `GET` | `<slot>` | Show one entry by slot |
| `ADD` | `<slot\|x> <title> [--user <v>] [--password <v> \| --generate] [--url <v>] [--totp <n>] [--notes <text>]` | Add an entry; `x` takes the next free slot, a given slot is overwritten. `--generate` creates a random 16-character password, `--totp` links TOTP slot 0 to 254, `--notes` takes the rest of the line; `\ ` for spaces in the other values |
| `EDIT` | `<slot> <title\|username\|password\|url\|totp\|notes> [value]` | Edit one field of an existing entry; without a value the field is cleared |
| `DEL` | `<slot>` | Delete an entry by slot |

### vCard (`VCARD`, open)

This is the one module group that is **not** AUTH-gated by its own flag (it still
requires a prior `AUTH` when secure serial is enabled).

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `SET` | `[id]` | Set own vCard, or overwrite received vCard `<id>` (multiline paste, terminate with `---` or `ABORT`) |
| `ADD` | - | Add a received vCard (multiline paste, terminate with `---` or `ABORT`) |
| `GET` | `[id]` | Show own vCard, or received vCard `<id>` |
| `LIST` | - | List received vCards as `<id>  <name>` |
| `DELETE` | `[id]` | Delete own vCard, or received vCard `<id>` |

### Encrypted backup (`BACKUP`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `EXPORT` | `<passphrase>` | Write an encrypted backup to the plugins FAT partition |
| `IMPORT` | `<passphrase>` | Restore from the on-device backup |
| `DELETE` | - | Delete the on-device backup |

### Plugin FAT shell (`VFAT`, AUTH-gated)

Operates on the plugins FAT partition with a stateful working directory (reset to
root when the badge locks). A path that starts with `/` starts at the partition
root, any other path at the working directory.

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `LIST` | - | List the current directory |
| `PWD` | - | Print the working directory |
| `CD` | `<path>` | Change directory (`..` = up) |
| `GET` | `<file>` | Print a file's contents in full, then `OK <size> <crc32_hex>` |
| `PUT` | `<file> <text>` | Write text (`\n` becomes a newline) |
| `RECEIVE` | `<file> <size> <crc>` | Stream a binary file into the current directory |
| `DELETE` | `<file>` | Delete a file |
| `MKDIR` | `<name>` | Create a directory |
| `RMDIR` | `<name>` | Remove an empty directory |
| `FREE` | - | Show partition usage |

### Plugin manager (`PLUGIN`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `LIST` | - | List installed plugins (JSON) |
| `INFO` | `<id>` | Show manifest details for one plugin |
| `START` | `<id>` | Start a plugin |
| `STOP` | - | Stop the currently active plugin |
| `CMD` | `<id> <args>` | Forward a command string to a plugin and print its reply, see [Plugin command replies](#plugin-command-replies) |
| `DISABLE` | `<id>` | Disable a plugin, unload it from RAM and withdraw its permission approval |
| `ENABLE` | `<id>` | Enable a disabled plugin; its next start needs the permission page on the badge |
| `DELETE` | `<id>` | Uninstall a plugin: its files, stored data and permission approval. `ERR delete_failed` while a USB host holds the volume or when a file remains |
| `UPLOAD` | `<id> <size> <crc32_hex>` | Upload a `.wasm` payload (binary stream) |
| `UPLOAD_AOT` | `<id> <size> <crc32_hex>` | Upload an `.aot` payload (binary stream) |
| `UPLOAD_META` | `<id> <size> <crc32_hex>` | Upload a `.meta` payload (binary stream) |
| `UPLOAD_LANG` | `<id> <size> <crc32_hex>` | Upload a `.lang` payload (binary stream); loaded plugins read it at once |
| `ABORT` | - | Abort an active upload session; during a running upload send it from another transport with its own session |
| `DEBUG` | - | Toggle verbose plugin / host-API logging |
| `SHOP_SOURCE` | `[<https_url>\|default]` | Without argument: show the plugin shop source and its catalog URL. With an `https://` base URL: use that shop (`ERR invalid_source` otherwise). `default`: back to the default shop. Replies `OK` or `ERR nvs`; a source other than the default adds a `WARNING:` line and the badge shows a warning toast to install only from trusted sources |
| `SHOP_LIST` | - | Load the shop catalog over WiFi and list it as JSON, one entry per line: `id`, `name`, `version`, `installed` (version or `null`), `state` (`new`, `installed`, `update`), `description` |
| `SHOP_INSTALL` | `<id>` | Install or update plugin `<id>` from the shop over WiFi, see [Plugin shop](#plugin-shop) |

#### Plugin shop

The `SHOP_*` subcommands work like **Plugins → Download plugins** (see
[Installing plugins](/power/plugins/install/#on-badge-plugin-shop-wifi)). WiFi
must be connected already. `SHOP_LIST` and `SHOP_INSTALL` hold the console until
the transfer ended, while keys, screen and auto-lock go on; a network wait lasts
at most 10 seconds, a file at most 3 minutes. When the session ends meanwhile,
by a lock for example, `SHOP_INSTALL` installs nothing if it had not reached
`caps:` yet and the command ends with `ERR session_closed`. `SHOP_INSTALL` loads a fresh catalog, prints
`PROGRESS <file> <received>/<size>` per quarter of each file, `caps: <names>`
with the capabilities the downloaded manifest requests, and ends with
`OK installed <id> <version>` or `ERR <reason>`:

```text
> PLUGIN SHOP_INSTALL snake
PROGRESS meta 0/1234
PROGRESS meta 1234/1234
caps: -
PROGRESS wasm 0/40210
...
OK installed snake 0.1.0
```

Reasons: `busy` (another shop job runs), `no_wifi`, `msc_active`, `no_mem`,
`network [HTTP <status>]`, `catalog_invalid`, `not_in_catalog`, `no_space`,
`size_mismatch`, `hash_mismatch`, `manifest_invalid`,
`manifest_rejected <detail>`, `api_level <detail>` (the catalog entry or the
manifest needs a newer host API level, before any plugin file is downloaded
when the catalog says so; detail `plugin needs host API <level>, firmware
provides <level>`), `write_failed`. A failed install deletes its
partial files and leaves the installed plugin untouched.

### i18n overlay (`LANG`, AUTH-gated)

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `INFO` | - | Show the active language and available overlays |
| `SET` | `<code>` | Switch the UI language like **Settings → Language**: `en` or a code `INFO` lists; stored in NVS. Every open view that shows text closes, so it is refused with `ERR confirmation_open` while a confirmation is open. Replies `OK`, `ERR unknown_language` or `ERR failed` |
| `RELOAD` | - | Rescan and reload overlays from `/vfat/system/i18n/`. A reload closes every open view that shows text, so while a confirmation is open (a FIDO2, PIV or OATH prompt, a pairing or transfer prompt, a Y/N dialog) it waits until the confirmation closed and answers `OK deferred` |
| `SOURCE` | `[<https_url>\|default]` | Without an argument prints `source: <url>` (with ` (default)` for the default `https://krim404.github.io/cdc-badge-os/i18n/<firmware version>/`) and `catalog: <url>/catalog.json`. With a URL sets the catalog source (same rules as `PLUGIN SHOP_SOURCE`; NVS `lang_dl`/`source`, written only on change, absent while it is the default), `default` returns to the default. Replies `OK`, `ERR invalid_source` or `ERR nvs` |
| `CATALOG` | - | Loads the language catalog over HTTPS (WiFi must be connected) and prints it as a JSON array, one entry per line: `{"code":"fr","name":"Français","size":41234,"installed":false}`. `installed` is true for a language the badge has (a file or built in) |
| `DOWNLOAD` | `<code>` | Installs language `<code>` from the catalog and switches to it like `SET`. Downloads the file unless the badge has the catalog's file (same size and SHA-256) or, without a file, the language is built in; prints `PROGRESS lang <received>/<size>` per 25 %. Also installs the language's keyboard map when the catalog lists one. Removes the files of the language downloaded before. Replies `OK <code>`, `OK deferred` (the switch waits for an open confirmation) or `ERR <token>` as `PLUGIN SHOP_INSTALL`, plus `ERR missing_code`, `ERR invalid_code`, `ERR reload_failed` |

## Upload streaming protocol

The `PLUGIN UPLOAD*` family and `VFAT RECEIVE` switch the console into a raw
byte-streaming mode via a byte interceptor: the badge replies `READY`, then
consumes exactly `<size>` raw bytes, computes a CRC-32 and verifies it against
the announced `<crc32_hex>` before committing the file. While streaming, normal
line parsing of that transport is fully bypassed: every byte it sends is payload.
The upload ends after 15 seconds without a byte with
`ERR upload_timeout <received>/<size>`; a late rest of the payload is dropped
like the rest of a paste, and the prompt returns after 500 ms of quiet. It also
ends with `PLUGIN ABORT` sent from another transport (USB CDC or the BLE console) that has its own session.
`UPLOAD_META` also parses the manifest and runs the load-time capability
checks before it commits the file: it answers `ERR manifest_invalid` when the
manifest does not parse or names another plugin id, and
`ERR manifest_rejected <detail>` when a check fails, for example a reserved
BLE service UUID.

## Plugin command replies

`PLUGIN CMD <id> <args>` loads the plugin headless if it is not loaded (no
view: the screen and the running plugin stay as they are). A plugin loaded for
the command is unloaded again afterwards, unless it called
`host_set_resident(true)` and declares the `background` or `autoload`
capability: then it stays loaded in the background and finishes the work it
queued (for example a print job). Once it calls `host_set_resident(false)`, the
badge unloads it after that plugin call returns, unless it was started on the
badge in between.

The command passes `<args>` to the plugin's `plugin_on_cmd` export and prints
the reply the plugin built with `host_cmd_reply`, then one status line:

```text
> PLUGIN CMD <id> <args>
< | <reply line>            zero or more
< <status> [truncated]      exactly one, always last
```

- Every reply line starts with `| ` (vertical bar, space); strip these two
  characters to get the line. No reply line starts with `OK` or `ERR`, so the
  first line that does is the status line. Lines without either prefix
  between the command and the status (log output) are not part of the reply.
- The reply is UTF-8 text. LF separates lines (`\r\n` on the wire, as every
  console line); a final LF ends the last line and starts no new one. Empty
  lines are sent as `| `. TAB is kept; every other control character (C0, DEL,
  C1) and every byte that is not valid UTF-8 arrives as `?`.
- The reply holds at most `HOST_CMD_REPLY_MAX` (4096) bytes of text. A plugin
  that writes more keeps what fits, cut at a character boundary, and the status
  line ends in ` truncated`.

| Status | Meaning |
|--------|---------|
| `OK` | The handler returned `HOST_OK` (0) |
| `ERR handler <code>` | The handler returned `<code>`, normally a negative `HOST_ERR_*` code (e.g. `-7` = `HOST_ERR_BUSY`) |
| `ERR trap` | The handler trapped; the plugin was unloaded |
| `ERR no_handler` | No loaded plugin `<id>` exports `plugin_on_cmd` |

The reply lines come in both the `OK` and the `ERR handler` / `ERR trap` case.
Before the plugin runs, the command can also end with `ERR missing_id`,
`ERR disabled <id>`, `ERR unconfirmed <id>`, `ERR start <code> <id>` or
`ERR no_mem` (no PSRAM for the reply buffer), without reply lines.

```text
> PLUGIN CMD hello_world words alpha beta
| alpha
| beta
OK
> PLUGIN CMD hello_world nope
| usage: echo <text> | words <text>
ERR handler -4
```

## Hardware access (GPIO / ADC / I2C / UART / SPI / SAO, AUTH-gated)

A native mini-module in `plugin_manager` exposes direct hardware poking over the
serial console (`components/plugin_manager/src/GpioSerialCommands.cpp`). These
commands use the same pin whitelist and hard block list as the plugin GPIO host
API (`gpio_policy::isAllowed`): firmware-internal pins (TROPIC01 SPI, display
SPI, charger, USB, PSRAM) are always blocked. There is no per-command capability
check here because the user is physically holding the badge, but the commands are
AUTH-gated like the rest of the console. Replies go to the console that sent the
command. Numbers are decimal; I2C addresses and counts, UART and SPI values
also take `0x` hex. A value with other characters or out of range is rejected
with the usage error. Bus data (I2C, UART, SPI) is hex, at most 64 bytes per
command. UART and SPI pins take `-` for an unused line. They hold their pins in
the plugin pin lock while in use: a pin a plugin holds is refused
(`ERR pin_held`), and no plugin can take one of theirs. `I2C GROVE` does the same
for the length of one command.

### `GPIO`

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `LIST` | - | List the user-accessible pins on the whitelist |
| `MODE` | `<pin> in\|out\|out_od [pull_up\|pull_down\|none]` | Configure a pin's direction and pull |
| `WRITE` | `<pin> 0\|1` | Drive an output pin |
| `READ` | `<pin>` | Read a pin level (prints `0` or `1`) |
| `RELEASE` | `<pin>` | Reset a pin to its default state |
| `PROBE` | `<pin> [ms]` | Sample the level for `ms` (1-1000, default 200) and print `level=<0\|1> high=<%> low=<%> edges=<n> min_pulse_us=<us> baud~<rate>`. The shortest pulse between two edges estimates a UART bit time; an idle UART line reads mostly high. The pin's input is enabled; its other settings stay |

`LIST` prints one line per whitelist pin: the level, input enable (`ie`), output
enable (`oe`), open drain (`od`), pull-up and pull-down, `periph` when a
peripheral signal (UART, SPI, PWM) drives the output, and `held` when a plugin
holds the pin.

### `ADC`

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `READ` | `<pin>` | One-shot ADC1 reading at 12 dB attenuation; prints `raw=<value>`. ADC1 pins only: 2, 3, 4, 5, 6, 7, 9 |

### `I2C`

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `SCAN` | `[1]` | Probe 7-bit addresses `0x08`-`0x77` on the expansion bus and list the ones that ACK. Bus `0` is reserved and rejected |
| `READ` | `<addr> <count>` | Read `count` bytes (1-64) and print them as hex; `ERR nack` when the device does not answer |
| `WRITE` | `<addr> <hex>` | Write the bytes |
| `WRREAD` | `<addr> <hex> <count>` | Write the bytes, then read `count` bytes after a repeated start, the usual register read |
| `GROVE` | `SCAN`, `READ ...`, `WRITE ...` or `WRREAD ...` | The same subcommands on the Grove port, SDA on GPIO 3 and SCL on GPIO 2, for example `I2C GROVE WRREAD 0x28 37 1` |

`SCAN` answers `ERR i2c_bus` when a line of the Grove bus stays low.

### `UART`

The shell UART is UART2, separate from the plugin UART (UART1). It stays open
between commands until `CLOSE`.

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `OPEN` | `<tx\|-> <rx\|-> <baud> [8N1]` | Open at 300-5000000 baud; the line setting is data bits 5-8, parity `N`/`E`/`O`, stop bits 1-2. TX equal to RX is a single-wire bus, open drain with the internal pull-up |
| `WRITE` | `<hex>` | Send bytes; after 1 s the rest is dropped and the answer is `ERR timeout sent=<n>` |
| `TEXT` | `<text>` | Send the rest of the line as is, without a line end, with the limit of `WRITE` |
| `READ` | `[count] [wait_ms]` | Print up to `count` (1-64, default 64) received bytes as `n=<n> \|ascii\|` and a hex line, waiting up to `wait_ms` (0-1000, default 0) for `count` bytes |
| `CLOSE` | - | Close the UART |

### `SPI`

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `XFER` | `<sclk> <mosi\|-> <miso\|-> <cs\|-> <mode> <hz> <hex>` | Open the plugin SPI bus (SPI3) for one full-duplex transfer of the bytes at mode 0-3 and 100000-20000000 Hz, print the bytes read as hex (`OK` without MISO), and free the bus. `ERR bus_held_by_plugin` while a plugin owns it |


### `SAO`

The SAO EEPROM is a 24Cxx-style device on I2C bus 1 at address `0x50` with an
8-bit (24C01/24C02 class, 256 bytes) or a 16-bit (24C32 and larger) memory
address. The shell, the SAO module and the plugin API reach it through the same
SAO module functions (`sao_eeprom_read`, `sao_eeprom_write`), which detect the
address width before each access with reads only: for a 16-byte window at
offset `o` they read once with the one address byte `o` (giving bytes `A`) and
once with the two address bytes `o`, `A[0]`. An 8-bit EEPROM takes `A[0]` as a
data byte for `o`, which already holds that value, and returns the bytes from
`o` or `o + 1` again; a 16-bit EEPROM returns the bytes at `o * 256 + A[0]`.
A window whose bytes are all equal decides nothing and the next one is tried.
An EEPROM whose first 256 bytes are all equal (blank) is addressed with 16
bits. On a blank 24C02 the first `EEPROM_WRITE` therefore puts the low
offset byte and the data from offset 0 on and answers `ERR verify`; repeated,
the write lands at its offset. A range past the
EEPROM's address space answers `ERR range`. The SAO module reads the badge.team binary descriptor from
offset 0: magic `LIFE`, one length byte each for name, driver name, driver
data and the number of extra drivers, then name, driver name and driver data,
then per extra driver a name length byte, a data length byte, name and data.

| Subcommand | Arguments | Description |
|------------|-----------|-------------|
| `EEPROM_READ` | `<offset> <count>` | Read `count` bytes (1-256) and print them as hex |
| `EEPROM_WRITE` | `<offset> <hex>` | Write up to 128 bytes (hex string) page by page, read them back and answer `OK`, or `ERR verify` on a mismatch |
