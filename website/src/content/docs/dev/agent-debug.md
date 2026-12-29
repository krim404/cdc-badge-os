---
title: Agent debug interface
description: The DBG serial command of the cdc_badge_agent firmware lets a host program read the screen, press keys, type text and query UI, crash, charger, sleep, timing, BLE, secure element, USB and plugin state over USB without a human at the badge.
sidebar:
  order: 5.5
---

The agent debug interface lets a program drive a badge over USB CDC: it reads the screen as a bitmap and as structured JSON, presses keys, and learns when the UI has finished reacting. It exists for automated testing on a development board.

## Purpose

A test that needs a person to press keys and read the e-paper cannot run unattended. The `DBG` serial command replaces both: `DBG KEY` injects key presses into the keypad driver, `DBG SCREEN` and `DBG VIEW` report what the panel shows, `DBG SYNC` tells when it is safe to read, and `DBG STATE` reports view stack, PIN and memory state. `DBG EVENTS`, `DBG CRASH` and `DBG LOG` explain a reset or crash after the port came back, `DBG CHARGER` reads the BQ25895 registers, `DBG SLEEP` runs a bounded light sleep with USB attached, `DBG DEEPSLEEP` enters deep sleep at once, and `DBG TASKS` and `DBG MEM` report tasks and heap. `DBG KEYS` plays a key sequence with the timing kept on the badge, which makes T9 text entry reliable. `DBG SPANS` reports timing probes, and a watcher task reports a stalled main loop. `DBG BLE`, `DBG SE`, `DBG USB` and `DBG PLUGINS` report radio, secure element, USB and plugin state, `DBG FTM` runs WiFi FTM ranging between two badges, `DBG TOASTS` traces every feedback report from its source to the panel, and `DBG EPD` traces the resolved mode of every panel refresh. A build that crashes or hangs before its main loop restarts itself into the ROM download mode after a few attempts, so it can be reflashed without a key press ([Crash-loop escape](#crash-loop-escape)); `DBG BOOTFAIL` provokes such boots for a test.

## Building the agent firmware (`cdc_badge_agent`)

The interface is compiled only into the PlatformIO environment `cdc_badge_agent`, which extends `cdc_badge_usb`:

```bash
pio run -e cdc_badge_agent
pio run -e cdc_badge_agent -t upload
```

The environment sets `-D FEATURE_AGENT_DEBUG=1` and the CMake variable `CDC_AGENT_DEBUG=ON`; both are required. `FEATURE_AGENT_DEBUG` requires `DEBUG_MODE`. `FEATURE_AGENT_DEBUG` also requires `FEATURE_SECURE_SERIAL`; the build stops with an `#error` otherwise. The environment reads `sdkconfig.cdc_badge_usb` directly (`board_build.esp-idf.sdkconfig_path`), so both environments share one configuration file and the same build profile byte: switching between them does not trigger the factory reset that a profile change causes.

The default firmware contains none of this code. There `DBG HELLO` answers `ERROR: Unknown command 'DBG'`.

## Security note

The agent debug interface lets an authenticated USB session read the screen and press keys, including on the lock screen. Combined with an inherited session it allows PIN guessing at the pace of the keypad lockout schedule. It is compiled only into the `cdc_badge_agent` environment and must never be flashed on a badge that leaves the developer's hands. Use a test PIN, keep BLE serial off during runs, and flash the normal firmware afterwards.

Further properties to keep in mind:

- UART0 carries nothing unless the [UART0 console](/dev/build-system/#uart0-console) is switched on in the shared `sdkconfig.cdc_badge_usb`. With it on, reply lines are not copied to UART0, but the echoed request is, like all console echo. While a reply line is printed, log lines of other tasks also miss their UART0 copy.
- `DBG VIEW` reports the clear text of every `T9InputView`, as the screen shows it. This includes a WiFi passphrase while it is typed. Only PIN entry and masked password views are reduced to a length.
- The console echoes each request, so injected PIN digits appear as `DBG KEY 1` on every console transport.
- `DBG` lines are not stored in the command history.
- A plugin with the `usb_cdc` capability writes into the same byte stream and can forge reply lines.
- On a badge without a PIN (not provisioned, for example after the full wipe) `DBG` and `BOOTLOADER` need no `AUTH`, see [First start after a wipe](#first-start-after-a-wipe). Such a badge holds no secrets. Once a PIN is set, both need `AUTH` again. The normal builds have no such exception.
- The crash-loop escape enters the ROM download mode without authentication. This opens no new path: in this build profile the download mode is reachable with the buttons and with `BOOTLOADER`, which does not ask on the badge here, anyway.
- `TR01 RMEM_READ` takes only the physical <kbd>Y</kbd> key: while its prompt is open, `DBG KEY` answers `busy` and a `DBG KEYS` sequence pauses. Every other prompt takes injected keys.

### Battery safety

The firmware limit for the 1200 mAh cell is 1024 mA. The BQ25895 defaults to a fast charge current of 2048 mA, which it returns to after a power-on reset, a register reset or an expiry of its I2C watchdog. The firmware therefore configures the charger at the start of `app_main`, before NVS and the full wipe: watchdog off, charge current 1024 mA, ILIM pin limit (1.61 A input on this board) enabled, no input source detection, no HVDCP and no MaxCharge. The input current limit follows the USB state as described under [Charging](/guide/power-sleep/#charging): 500 mA once a USB host has enumerated the badge, 1500 mA from a source that has not enumerated it within 10 s. The chip keeps this configuration across an ESP32 reset, a light sleep and a stalled main loop. An esp_timer service compares it every 10 s, independent of the main loop, and writes back every register that differs; the wakeup from light sleep and a watchdog fault seen in REG0C do the same. A fallback to the chip defaults therefore lasts at most 10 s while the firmware is awake. The input current limit survives a watchdog expiry: at 500 mA it limits the current into the cell to about 0.6 A even then, at 1500 mA to about 1.8 A.

The interface never writes a charger register. `DBG CHARGER` and `DBG SLEEP` check that the configuration holds, see [Debug sleep](#debug-sleep-dbg-sleep). `DBG CHARGER HOLDCFG` pauses the 10 s configuration service for at most 120 s, see [Charger](#charger-dbg-charger); a fallback to the chip defaults then lasts until the pause ends.

## Transport and authentication

`DBG` is a regular serial command behind `AUTH`; on a badge without a PIN it runs without `AUTH`. It is served only when every byte of the request line arrived over USB CDC; a line from BLE serial, or one with any byte from UART0 (read only with the UART0 console switched on), answers `{"dbg":1,"cmd":"DBG","ok":false,"err":"not_usb"}`. It works on a locked badge. Locking the badge, a USB suspend and unplugging end the session; the client then sends `AUTH` again.

## Protocol

Request: `DBG <SUB> [args] [#<id>]`, one line, at most 255 characters. The optional `#<id>` (decimal) is returned as `"id"` so a client can match replies to requests.

Reply: exactly one line of JSON starting with `{"dbg":1,`, followed by `"id"` (if sent), `"cmd"` and `"ok"`. Echo, the prompt `> ` and log lines can precede it; a client takes only lines that start with `{"dbg":` after removing a leading prompt. A reply line is at most 8192 bytes.

The last field of every reply is `"crc"`: the zlib CRC-32, as 8 hex digits, of all text of the line before `,"crc":"`. A reply line holds the console lock while it is written, so no log line of another task lands inside it; only the TinyUSB device task, which never waits for that lock, can still write into it. The console drops the rest of an output piece when the host does not read for 20 ms; a client verifies the CRC and treats a line without a matching one as damaged.

Errors have `"ok":false` and `"err"`:

| Code | Meaning |
|------|---------|
| `bad_args` | Arguments missing or malformed, or a hold time below 50 ms |
| `unknown_sub` | Unknown subcommand |
| `not_usb` | The request line did not arrive completely over USB CDC |
| `busy` | A key injection or a `KEYS` sequence is still active, or a key is physically held; for `SLEEP`: a sleep inhibitor is active; for `TASKS`: the task list grew while it was taken, repeat the request |
| `viewstack_busy` | The view stack mutex was not free within 200 ms |
| `frame_busy` | The frame copy was not available within 200 ms |
| `no_frame` | No panel refresh has completed since boot |
| `too_large` | The reply does not fit into one line; for `SLEEP`: more than 300 s |
| `no_mem` | No memory for the reply buffer |
| `not_lockscreen` | `SLEEP` was requested while the view stack is not exactly the lock screen |
| `charger_io` | A charger register could not be read over I2C; `SLEEP` is refused then |
| `input_not_limited` | `SLEEP` without `FORCE`: the charger input current limit `iinlim_ma` is above 500 mA |
| `unsupported` | `TASKS`: the firmware configuration lacks the FreeRTOS trace facility; `SLEEP`: the sleep callbacks that arm the timer are not registered; `BLE`: no Bluetooth controller |
| `no_session` | `SE`: the secure element has no active session |

Messages printed before the command runs stay plain text, for example `ERROR: Not authenticated. Use AUTH <pin> to login.`.

Versioning: `DBG HELLO` reports `"proto":1` and `"caps"`. New subcommands extend `caps`; incompatible changes raise `proto`.

## Commands

| Subcommand | Arguments | Reply fields |
|------------|-----------|--------------|
| `HELLO` | - | `proto`, `fw`, `caps`, `fb` (`w`, `h`, `stride`, `bpp`, `msb_first`, `white`), `reset`, `boot`, `uptime_ms` |
| `SCREEN` | - | `frame`, `w`, `h`, `stride`, `enc`, `len`, `crc32`, `data` |
| `VIEW` | - | `depth`, `stack`, `modals`, `exclusive`, `top` |
| `KEY` | `<key>[+<key>][:L\|:ms]` | `keys`, `hold_ms`, `release_ms` |
| `KEYS` | `<step> [<step>...]` | `steps` |
| `KBD` | `ON`, `OFF`, `TEXT <text>` or `KEY <name>[+SHIFT]` | `connected`; for `TEXT` also `queued` |
| `SYNC` | - | `settled`, `frame`, `inject`, `keys_left`, `keys_pending`, `view_dirty`, `padlock_anim`, `render_pending`, `refreshing`, `quiet_ms` |
| `ONBOARDING` | - | none; starts the [setup after the first PIN](/start/first-boot/#setup-after-the-first-pin) at its "Start setup?" prompt with the next UI pass, over the lock screen or the unlocked screen, whatever the offered flag, and leaves that flag unchanged. Error `not_home` while another view or a modal is shown. The real first-PIN offer depends on NVS `onboarding`/`offered` (u8); `NVS DEL onboarding offered` makes the next first PIN offer it again |
| `STATE` | - | `depth`, `stack`, `modals`, `exclusive`, `pin` (`retries` keypad, `remote_retries`, `set`, OpenPGP `openpgp_pw1_retries` and `openpgp_pw3_retries`), `backlight` (`on`: the logical frontlight state, `duty`: the LEDC duty last written, 0 = dark), `heap_free`, `heap_min`, `psram_free`, `uptime_ms`, `reset`, `boot`, `loop_ms`, `loop_max_ms` |
| `EVENTS` | - | `boot`, `total`, `events` (each `t`, `boot`, `type`, `a8`, `a`, `b`; a `CHARGER` event also `ichg_ma`, `iinlim_ma`, `en_ilim`) |
| `CRASH` | - | `reset`, `boot`, `fw_elf_sha`, `present`, `check`, `summary`; with a summary: `task`, `dump_elf_sha`, `pc`, `exc_cause`, `exc_vaddr`, `bt_corrupted`, `bt`, `reason` |
| `LOG` | `[count]` | `count`, `entries` (each `t`, `level`, `msg`) |
| `CHARGER` | - or `FAULT` | `regs` and the decoded fields, see below; `watch_s`, `hold_s` |
| `CHARGER` | `WATCH <s>` | `watch_s` |
| `CHARGER` | `HOLDCFG <s>` | `hold_s` |
| `SLEEP` | `<seconds> [FORCE]` | `sleep_s`, `forced` |
| `DEEPSLEEP` | `[seconds]` (0 to 86400, `0` as none) | `timer_s`; only on the lock screen; the badge then enters deep sleep the way a long press on N does (deep-sleep screen, key and alarm wakeup) and, given seconds, the timer wakes it as well |
| `STRACE` | - | `boot`, `total`, `backstop_arms`, `backstop_armed`, `slow_clk`, `rc_fast_in_sleep`, `rc_fast_kept_by_init`, `trace` (each `[uptime_ms, boot, stage, arg]`) |
| `BACKSTOP` | `<seconds>` (5 to 600) or `OFF` | `armed` |
| `TASKS` | - | `tasks` (each `name`, `prio`, `stack_min_free`, `state`) |
| `MEM` | - | `regions` (each `name`, `free`, `allocated`, `largest`, `min_free`) |
| `BOOTFAIL` | `PANIC`, `HANG` or `OFF` | `armed`, `max_failed_boots`, `deadline_ms` |
| `SPANS` | - | `spans` (each `name`, `count`, `last_us`, `max_us`), `dropped` |
| `CRYPTO` | - | `pbkdf2_us`, `sign_us`, `verify_us`, `ecdh_us`, `p384_sign_us`, `p384_ecdh_us`, `x25519_us`, `ed25519_sign_us`, `rsa2048_import_us`, `rsa2048_private_us`, `failed` (names of the failed checks), `checks`, `failures`, `stack_min_free` |
| `BLE` | - | `enabled`, `advertising`, `adv_fast_reasons`, `adv_interval_us` (`[min, max]`), `scan_devices`, `scan_badges`, `bonds`, `known_badges`, `connections` (each `handle`, `role`, `mtu`, `encrypted`, `authenticated`, `bonded`, `key_size`, `badge_pairing`, `subs`) |
| `SE` | `[first [count]]` | `slot_size`, `first`, `count`, `rmem` (each `slot` and `len`, or `err`), `ecc` |
| `USB` | - | `services` (each `id`, `state`, `in_eps`, `out_eps`), `in_eps`, `in_max`, `out_eps`, `out_max`, `needs_replug`, `ccid` (CCID bulk pipe state and controller registers) |
| `PLUGINS` | - | `active`, `plugins` (each `id`, `name`, `version`, `disabled`, `loaded`, `background`) |
| `TRIGGER` | - | `uart` and `gpio`, each with `owner`, `pin`, `listening`, `resting`, `waiting`, `events`, `wakes`; `uart` also `last_len` |
| `NET` | `[RESET]` | `wall_ms`, `connect_ms`, `headers_ms`, `body_ms`, `body_wait_ms`, `body_tls_ms`, `plugin_ms`, `idle_ms`, `tick_max_ms`, `requests`, `body_bytes`, `ticks`, `reads`, `read_bytes`, `tick_reads_max`, `tick_bytes_max` |
| `TOASTS` | - | `rtc_lost`, `silent`, `toasts` (each `seq`, `svc`, `op`, `res`, `rem`, `crit`, `restart`, `task`, `state`, `ref`, `report_ms`, `taken_ms`, `drawn_ms`, `shown_ms`, `done_ms`) |
| `EPD` | - | `since_full`, `settle_after`, `counts` (`full`, `fast`, `partial`, `light`), `trace` (each `[ms, requested, resolved, since_full]`) |
| `PADS` | - | `pads` (each `[gpio, level, io_mux, out_enable, out_level, out_sel]` for GPIO 8, 10 to 13, 41, 42, 45, 46), `dig_pad_hold`, `rtc_pad_hold`, `dig_iso` (raw RTC_CNTL registers) |

`KBD` stands in for an external BLE keyboard: `ON` and `OFF` set whether a keyboard counts as connected (text fields switch to the keyboard editor), `TEXT` queues one character event per character of the rest of the line, `KEY` queues `ENTER`, `ESC`, `CANCEL` (a long Escape), `BS`, `DEL`, `LEFT`, `RIGHT`, `UP`, `DOWN`, `HOME` or `END`, with `+SHIFT` for Shift held. The events take the path of real keyboard keys through the main task, see [External keyboard](/start/keypad-navigation/#external-keyboard). A real keyboard that connects or disconnects sets the connected state itself.

`stack` lists the view names from the root to the top, `modals` the modal overlays from bottom to top. `top` describes the top modal if one is shown, otherwise the top view. The badge is locked when `stack` is exactly `["LockScreenView"]`. While the PIN is blocked the shell answers every command except `PING` with a plain `ERROR: PIN locked...` line, so `DBG` is not served. `reset` is the reset reason of the current boot (`POWERON`, `SW`, `PANIC`, `TASK_WDT`, `BROWNOUT`, ...). `boot` is the boot counter from RTC memory. `loop_ms` is the duration of the last main loop period, `loop_max_ms` the longest one since boot; time spent in light sleep is not counted.

Example:

```
> DBG HELLO #1
{"dbg":1,"id":1,"cmd":"HELLO","ok":true,"proto":1,"fw":"0.9.0","caps":["screen","view","key","sync","state","events","crash","log","charger","sleep","tasks","mem","bootfail","keys","spans","stall","holdcfg","ble","se","usb","plugins","toasts","epd","strace","backstop"],"fb":{"w":296,"h":128,"stride":37,"bpp":1,"msb_first":true,"white":1},"reset":"SW","boot":12,"uptime_ms":51234,"crc":"dfd053ce"}
> DBG KEY 8 #2
{"dbg":1,"id":2,"cmd":"KEY","ok":true,"keys":"8","hold_ms":100,"release_ms":56410,"crc":"6a72fbd1"}
> DBG SYNC #3
{"dbg":1,"id":3,"cmd":"SYNC","ok":true,"settled":true,"frame":18,"inject":false,"keys_left":0,"keys_pending":false,"view_dirty":false,"padlock_anim":false,"render_pending":false,"refreshing":false,"quiet_ms":260,"crc":"436585d3"}
```

### View descriptions

Every view reports `name` and `footer`. The fields come from the same view description as the speech output (`IView::describe()`, with the amendments a plugin bound to its view); the agent build captures drawn text always, also while the speech output is off. By default a view reports `text`: the lines of text it drew in its last render, in reading order (top to bottom, left to right), joined by `\n`, without the status bar; its drawn footer is `footer`. The views below report their own fields instead: `role` (`list`, `menu`, `text`, `confirm`, `notice`, `input`, `date`, `time`, `pin`, `slider`, `custom`), `title`, `text`, `sel` and `count` (the focused entry), `items`, `value` (the value as the speech output reads it), `spelled` (the spelled values, such as a code or a revealed password, one per line; a spelled line is missing from `text`) and debug fields:

| View | Fields |
|------|--------|
| `ListView` | `title`, `count`, `sel`, `scroll`, `visible`, `items` (the rows on screen, each with `label` and optionally `icon`, the glyph in front of the label such as a checkbox state, `icon_disabled`, `alt`, what the icon says as the speech output reads it, `count`, the count bubble, and `id`, the stable menu action id of the entry such as `bt.power` or `plugin:<id>`); `text` (the empty text) when the list is empty |
| `PluginListView` | the `ListView` fields of its plugin list; an `icon` of `X` with the `alt` `disabled` marks a disabled plugin, the sun glyph with the `alt` `running in background` a running one |
| `T9InputView` | `title`, `value` (the text, or the word for empty), `len`, `max`, `pending` (a multi-tap character is still cycling), `keyboard`, `cursor`; an entry that holds a secret reports `spelled` in place of `value` |
| `PasswordT9View` | `title`, `len`, `revealed`, `value` (the character count); `spelled` (the text) only while revealed |
| `PinEntryView` | `title`, `value` (the digit count as a sentence), `text` (the status line), `digits` (count of entered digits), `min`, `max`, `attempts`, `locked_out`, `block` |
| `UnlockedView` | `title`, `text` (the auto-lock line, and the "USB applets unlocked" line while shown), `value` (the footer text of the focused item), `auto_lock` (the auto-lock line as shown), `usb_unlocked` (the "USB applets unlocked" line of the USB keep-unlocked mode is shown), `padlock_animating` (the unlock animation, padlock or custom frames, shows an intermediate frame), `focus_row` (`bar`, `menu` or `tiles`), `focus_index` (the focused item of that row, 0 on the menu button: status icons USB, Bluetooth, beacon, WiFi, battery from 0; tiles Light, Alarm, then the favorites from 0), `footer` (the right footer text), `favorites` (the action ids of the four slots, comma-separated, empty for an empty slot) and `menu` (the action ids of the shown context menu, comma-separated, empty while none is shown; the menu itself is a `ContextMenuView` modal with its own `sel`) |
| `ToastView` | `text` (`error` or `warning` first for a toast with that icon, then the message), `dismissible`, `expired` |
| `ConfirmView` | `text` (`error` or `warning` first for a dialog with that icon, then the message) |
| `MessageBox` | `text` (`error` or `warning` first for a box with that icon, then the message) |
| `OathCodeView` | the drawn `text` without the countdown and the clock note, and `spelled` (the code) |
| `InfoView` | `title`, `text` (the whole text before wrapping), `scroll` (first line shown), `lines` (wrapped lines); a view with a spelled line (password details, GPG key details) reports its text without that line, and `spelled` |
| `ContextMenuView` | `title`, `count`, `sel`, `items` (each `label`) |
| `DateInputView` | `title`, `value` (the date), `text` (the focused field), `day`, `month`, `year`, `field` (`day`, `month`, `year`) |
| `TimeInputView` | `title`, `value` (the time), `text` (the focused field), `hour`, `minute`, `field` (`hour`, `minute`) |
| `IconPickerView` | `title`, `value` (the name of the selected icon, such as `sun` or `glyph:03`), `icon_id`, `index` (position in the picker) |
| `ColorPickerView` | `value` (the color as a sentence), `r`, `g`, `b` (the chosen color after brightness), `brightness`, `x`, `y` (cursor) |
| `BlePairingPromptView` | the drawn `text` without the passkey line, and `spelled` (the passkey) |

A description never reports more than the pixels show: entered PINs and masked passwords appear as a length only, and the text of `PinEntryView` and `PasswordT9View` is never captured. All text is UTF-8.

With the speech output or the `A11Y` live output on, announcement lines appear on the shell between replies. Each starts with a carriage return and `ESC [K`; `tools/ondevice/link.py` skips such lines (`is_announcement`).

## Reset, crash and log

### Event ring (`DBG EVENTS`)

A ring of 32 events lives in RTC memory (`RTC_NOINIT_ATTR`, 536 bytes). It survives software reset, panic and watchdog reset; it does not survive power loss. At boot the header is validated (magic, version, index bounds); an invalid ring is created empty and the boot counter restarts at 1. `total` counts all events appended since the ring was created, so a client can tell how many entries were overwritten. Events are listed oldest first.

| `type` | `a8` | `a` | `b` |
|--------|------|-----|-----|
| `BOOT` | reset reason (`esp_reset_reason_t`) | uptime in ms of the last main loop pass of the previous boot | longest main loop period of the previous boot in ms |
| `SLEEP` | 1 if requested by `DBG SLEEP`, else 0 | armed wakeup timer in seconds | 0 |
| `WAKE` | wakeup cause (`esp_sleep_wakeup_cause_t`: 4 timer, 7 GPIO) | time asleep in ms | 0 |
| `CHARGER` | 0 watch, 1 before sleep, 2 after wake | `REG00 \| REG02 << 8 \| REG04 << 16 \| REG07 << 24` | `REG0B \| REG0E << 8 \| REG11 << 16 \| REG12 << 24` |
| `LOCKDOWN` | lockdown reason (`cdc::core::LockdownReason`: 1 TROPIC01 alarm, 2 TROPIC01 unreachable, 3 TROPIC01 init failed, 4 NVS unreadable, 5 boot step failed) | address of the detail string in the firmware image, 0 without detail | 0 |
| `MAIN_STALL` | locks held at detection: 1 view stack, 2 plugin call, 4 panel | time since the last main loop pass in ms | 0 |
| `MAIN_WATCHDOG` | 0 | time the main loop had not passed when the main-task watchdog restarted the badge, in ms | 0 |

`MAIN_WATCHDOG` is recorded at the boot after a restart by the [main-task watchdog](/dev/architecture/#main-task-watchdog); the `BOOT` event before it shows reset reason 4 (panic).

`BOOT`, `SLEEP` and `WAKE` are recorded without a request: for every boot and every light sleep, also the regular one without USB. At a sleep interval of 60 s the ring wraps after about 16 minutes of sleep.

`LOCKDOWN` is recorded when the badge enters the `SystemLock` lockdown (at boot once hardware and display are up, after the full wipe and after the system services, or at the top of a main loop pass), before the lockdown screen and the deep sleep without wake sources. The badge stays dark until a reset; `DBG EVENTS` after the reset shows the reason as long as the RTC memory survived (not after a power-on reset such as the reset button). Reason and detail text are also stored in NVS: `VERSION` shows them as `Last lockdown:` and every boot logs them as a warning (`DBG LOG`). The detail string is a constant of the firmware; read it from the ELF of the running build at the address in `a`, for example with `objdump -s --start-address=<a> --stop-address=<a+64>`.

The charger is read only on request. A `CHARGER` event before and after a sleep is always recorded for a sleep requested by `DBG SLEEP`. For other sleeps it is recorded only while `DBG CHARGER WATCH` is on, and then only when REG00, REG02 (without `CONV_START`), REG04, REG07 or REG0B differ from the last recorded sample. The ADC bytes REG0E, REG11 and REG12 are stored but do not trigger a record. Each `CHARGER` event carries the decoded `ichg_ma`, `iinlim_ma` and `en_ilim` next to the raw words.

The `BOOT` event carries the heartbeat of the previous boot: a main loop that stopped long before the reset shows as a last-pass uptime well below the time of the reset.

### Crash summary (`DBG CRASH`)

A panic writes an ELF core dump to the `coredump` flash partition and reboots; the panic text itself goes to UART0 only, and only with the UART0 console switched on. `DBG CRASH` checks the stored image (`esp_core_dump_image_check`) and reports the summary from `esp_core_dump_get_summary` and `esp_core_dump_get_panic_reason`: crashed task, program counter, exception cause and address, and up to 16 backtrace addresses. Addresses are numbers; resolve them with `addr2line` against the ELF of the firmware that crashed. `dump_elf_sha` and `fw_elf_sha` are the leading hex digits of the ELF SHA-256 of the dumped and of the running firmware; if they differ, the dump belongs to another build.

The command only reads. The dump stays in flash until the next crash overwrites it, so a summary can be older than the last reset: check `reset` (`PANIC`, `TASK_WDT`, `INT_WDT`) and the `BOOT` events. `check` is the name of the result of `esp_core_dump_image_check`. The three cases are:

| State | `present` | `check` |
|-------|-----------|---------|
| No dump | false | `ESP_ERR_INVALID_SIZE` (blank partition) or `ESP_ERR_NOT_FOUND` (no partition) |
| Valid dump | true | `ESP_OK` |
| Corrupt dump | true | any other value, for example `ESP_ERR_INVALID_CRC` |

ESP-IDF also returns `ESP_ERR_INVALID_SIZE` for a stored size word that is outside the partition; that damaged state reads as no dump.

### Error log (`DBG LOG`)

Returns the newest entries of the warning and error ring (`ERROR_LOG`, 50 entries in PSRAM, lost at reset), 20 by default. `count` is the number of stored entries. A request for many long entries can answer `too_large`; ask for fewer.

## Timing probes and main loop stalls

### Timing probes (`DBG SPANS`)

`CDC_DBG_SPAN(name)` (`cdc_core/DebugProbe.h`) measures the time from its declaration to the end of the enclosing scope; in the other builds it compiles to nothing. `DBG SPANS` lists every name with the number of measurements and the last and longest duration in microseconds, in the order the names first occurred. The table holds 8 names; measurements of further names are counted in `dropped`. The values are kept in RAM since boot.

| Span | Measures |
|------|----------|
| `pin_record_write` | Storing the PIN record in NVS: every PIN attempt is stored before its comparison |
| `backup_kdf` | PBKDF2 key derivation of a backup export or import |
| `epd_full`, `epd_fast`, `epd_partial` | Driving one panel refresh in that mode (`epd_partial` includes the light partial refresh) |

The main loop period is in `DBG STATE` (`loop_ms`, `loop_max_ms`).

### Main loop stalls

The task `dbg_watch` runs one priority level above the main task and checks the main loop every 10 ms. When the main loop has not completed a pass for 3 s, it sends one line to USB CDC and appends a `MAIN_STALL` event to the ring:

```
{"dbg":1,"evt":"main_stall","ms":3010,"holders":{"viewstack":"main","plugin_call":null,"panel":null},"crc":"..."}
```

`holders` names the task that holds the view stack mutex, the plugin call lock and the e-paper panel lock, or `null` for a free lock. The line has no `id` and comes once per stall; the next stall is reported after the main loop has passed again. Time before the first main loop pass and in light sleep is not watched. A long operation that blocks the main task on purpose (for example a key generation) shows as a stall as well.

## BLE, secure element, USB and plugins

All four commands only read.

`DBG BLE` reports whether the radio is enabled and advertising, the advertising interval class (`adv_fast_reasons`, the `FAST_ADV_*` bits of `IBluetoothController`: 1 transfer or scan, 2 BLE serial, 4 BLE HID; 0 means the slow interval) with its interval range in microseconds, the devices (at most 64) and the badges among them in the last scan, the number of host bonds (`-1` if the store cannot be read, `0` while the radio is off), the number of known badges and every connection: `role` (`peripheral` or `central`), the ATT `mtu`, the link security as NimBLE reports it (`encrypted`, `authenticated`, `bonded`, `key_size`), `badge_pairing` (a pairing on this link bonds into the known-badge store) and `subs`, the CCCD subscriptions with the value handle `attr` and `notify` (false for an indication-only subscription).

`DBG SE [first [count]]` reads R-Memory slots `first` to `first + count - 1` (default 0 and 32, at most 32 per request) with their full length and lists every used slot with its stored length `len`, or with `err` when the read failed. It never reports slot content. `ecc` lists the ECC key slots that hold a key; a slot whose state cannot be read counts as used. `slot_size` is the R-Memory slot size of the chip firmware. A read can complete a record that an interrupted R-Memory write left in the journal slot, as every R-Memory operation of the firmware does. Reading all 512 slots takes 16 requests (`agent.py se --all`).

`DBG USB` lists the USB services with state (`on`, `off`, `suspended`, `unavailable`) and endpoint cost, the endpoints in use against the budget and whether a replug is needed, like `USBSVC LIST`. Its `ccid` object holds the state of the CCID bulk pipe (`busy`, `rx_pending`, `msg_waiting`, `tx_response`, `tx_waiting`, transfer counters, TinyUSB `in_busy`/`out_busy`) and USB controller registers: those of the CCID endpoints (`diepempmsk`, `daintmsk`, `in_ctl`, `in_int`, `in_tsiz`, `in_txfsts`, `out_ctl`, `out_tsiz`, `in_txf`), global ones (`gintsts`, `gintmsk`, `gahbcfg`, `grstctl`, `dctl`, `dsts`, `diepmsk`, `daint`) and `epin`, one `[DIEPCTL, DIEPTSIZ, DIEPINT, DTXFSTS]` per IN endpoint, all read without locking.

`DBG PLUGINS` lists the installed plugins like `PLUGIN LIST`, with `loaded` (in RAM, foreground or background) and `background` (resident in the background slot); `active` is the id of the foreground plugin or `null`.

`DBG TRIGGER` reports the [plugin triggers](/dev/plugin-sdk/#triggers), one object each: `owner` is the id of the plugin that has it or `null`, `pin` its pin (-1 without an owner), `listening` whether the port is open, `resting` whether the limit of the locked badge is reached, `waiting` whether an event waits, `events` the events and `wakes` the wakeups by the pin since boot, `last_len` the length of the last frame with its header. It never reports content.

`DBG NET` reports the HTTP transfers of the plugins (`host_http_*`) since the last `DBG NET RESET`; `RESET` replies with the totals and then sets them to zero. `wall_ms` runs from the start of the first to the end of the last tick of the active plugin that sent a request or read a body. It splits into `connect_ms` (TCP and TLS handshake, sending the request), `headers_ms` (until the response headers are read), `body_ms` (reading the bodies), `plugin_ms` (the plugin's own code in these ticks) and `idle_ms` (between them). `body_ms` splits into `body_wait_ms`, the wait for the socket, and `body_tls_ms`, TLS and copying. `body_bytes` came from the network, `read_bytes` in `reads` calls went to the plugin, at most `tick_reads_max` calls and `tick_bytes_max` bytes in one tick; `tick_max_ms` is the longest `plugin_ms` of one tick. Requests outside a tick of the active plugin count in the phases only. It never reports addresses or content.

`DBG TOASTS` lists the last 32 feedback reports (`feedback_report.h`), oldest first. `svc`, `op` and `res` are the `feedback_service_t`, `feedback_op_t` and `feedback_result_t` values, `rem` the attempts left (-1 unknown), `crit` the priority, `restart` a report restored after a restart, `task` the reporting task. `state` is the fate: `queued`, `taken` (handed to the main task), `drawn` (in the framebuffer), `refreshed` (the panel refresh that shows it completed), `done` (shown for its full time), or `coalesced`, `summarized` (merged into report `ref`), `dropped` (an info report pushed out by newer ones) and `silent` (a repeated host operation within its session, such as a further OATH code after the first of a USB connection; never shown, `seq` 0). The `*_ms` fields are uptime milliseconds of each step, 0 when not reached. `rtc_lost` counts critical reports the reset-surviving record could not keep, `silent` all silent reports since boot. The trace holds no secrets.

`DBG EPD` reports the resolved panel refreshes per mode since boot (`counts`), the PARTIAL and FAST refreshes since the last FULL (`since_full`) and the threshold at which the lock screen settles with a FULL (`settle_after`, `FEATURE_EPD_SETTLE_AFTER_REFRESHES`). `trace` holds the last 32 refreshes, oldest first, as uptime milliseconds, the requested and the resolved mode (`full`, `fast`, `partial`, `light` for PARTIAL_LIGHT) and `since_full` before that refresh.

## LED strip on battery (`DBG STRIP`)

`DBG STRIP` records the frames that a plugin sends to its pixel strip while the badge runs on battery, where frequency scaling is active. The serial port is gone then, so the recording stays in RAM until the cable is back.

- `DBG STRIP START` arms the recording. It begins with the first frame after unplugging and sends the frames of 10 s each under the full clock (`cpu_max`, as in the normal build), under the APB lock (`apb_max`) and without a clock lock (`none`). After these 30 s the strip runs as in the normal build again. `busy` while a frame blocks the strip.
- `DBG STRIP START NOW` begins at once, also on USB, where the USB lock keeps the full clock.
- `DBG STRIP` reports `state` (`idle`, `armed`, `running`, `done`), `leds`, `rx_err` (the `esp_err_t` of the receiver setup) and one entry per variant.

An entry holds the number of `frames`, driver errors (`send_err`), frames without a read-back (`unread`, all frames of a strip above 42 RGB LEDs), frames with wrong bits (`bad`, `wrong_bits`, `first_bit`), the time from the start to the last edge plus 100 us idle time (`edge_us_*`), the mean CPU clock of a frame (`cpu_mhz_*`; the APB clock is 80 MHz from 80 MHz on and equals the CPU clock below) and in `pm_locks` the power management locks held at the first frame. The receiver uses the clock of the transmitter: `bad` shows wrong bits, stretched frames show only as a longer `edge_us`. Select an animated effect; an unchanged frame goes out only four times a second.

## WiFi FTM (`DBG FTM`)

`DBG FTM` drives WiFi FTM (IEEE 802.11mc round-trip ranging) for ranging tests between two badges, through the same `IWifiController` calls as the host API. Unlike the commands above it changes radio state.

- `DBG FTM` reports `responder` (a responder soft-AP runs), `wifi_mode` (`WifiMode`: 0 off, 1 STA, 2 AP, 3 STA_AP) and the last initiator session.
- `DBG FTM RESP <ssid>` starts the responder with the visible SSID and replies `bssid` and `channel`. With WiFi off it starts in AP mode; in STA mode it adds the AP and shares the station's channel. `DBG FTM RESP OFF` stops it and restores the previous mode. `busy` while a responder runs, `responder_failed` when the driver refused.
- `DBG FTM RUN <bssid> <channel> [frames]` runs one initiator session against `aa:bb:cc:dd:ee:ff` on `channel` with `frames` measurement frames (0, 16, 24, 32 or 64; default 0, the driver default) and waits up to 5 s for its report. With WiFi off it enables STA mode first and leaves it on. `start_failed` when the driver refused the session.

A session reply holds `status` (`idle`, `pending`, `ok`, `failed`), the driver's `wifi_ftm_status_t` as `driver_status`, the estimated one-way distance `dist_cm`, the estimated round trip `rtt_ns`, the mean `rssi` of the measurement frames, the number of `frames` and the session time `ms`. Badge to badge the driver estimate needs no calibration offset; it reads long when a body or wall is in the way.

## Crash-loop escape

A build that panics, hits a watchdog or hangs before the shell runs cannot receive `BOOTLOADER`. The agent build therefore leaves such a crash loop by itself and waits in the ROM download mode, where the host flashes a good image.

- The first statement of `app_main` counts the boot in RTC memory (`RTC_NOINIT_ATTR`, 8 bytes, separate from the event ring). The first completed main loop pass marks the boot as good and sets the count to 0. A `SystemLock` lockdown counts the same way: entered at boot or by the main loop, it records the `LOCKDOWN` event, marks the boot as good and disarms the boot deadline before the lockdown screen and the deep sleep, so a lockdown that repeats at every boot keeps its screen and never leads into the download mode.
- When 3 boots in a row did not complete a main loop pass, the next boot clears the count, sets `RTC_CNTL_FORCE_DOWNLOAD_BOOT` and restarts before anything else runs: no NVS access, no USB stack, no secure element. The badge then shows up as the ROM USB device (`303A:1001` or `303A:0009`) and stays there until it is flashed or reset. A reset without a flash boots the same image and counts from 0 again.
- A hang is ended by the RTC watchdog, which is armed at the start of `app_main` with a deadline of 180 s and disarmed by the first main loop pass. Its system reset shows as `reset` `WDT`. The deadline covers the slowest regular boot, the one with the full wipe (after a build profile change or a raised data level): it erases the NVS, key store, FAT and core-dump partitions and makes 544 unconditional secure element slot erases. A wipe that still overruns it counts as one failed boot; the wipe starts over at the next boot and erases everything again.
- A crash loop therefore reaches the download mode after 3 short crashes plus one restart, a hang after 3 times 180 s.
- After a power-on the RTC memory holds arbitrary bytes; the store is validated (magic and field ranges) and starts at 0 when invalid.
- Each boot step (`power`, `nvs`, `core`, `rtc`, `hardware`, `display`, `attestation` ... `start_app`, `usb_start`, then `ml_*` for each part of the first main loop pass) is recorded in RTC memory; the first completed pass records `loop`, a boot stopped by the low-battery check `battery_sleep`. A boot that has not reached its main loop 30 s after the start of `app_main` draws `stuck: <step>` on the boot splash from its own task, as long as the display answers. The next boot after a reset that keeps RTC memory (watchdog, deep-sleep wakeup) shows `prev: <step>` on its splash and logs it, unless the step was `loop`.

`DBG BOOTFAIL PANIC` or `DBG BOOTFAIL HANG` tests the escape without a broken build. The command arms a failure in the same RTC store; from the next boot on, every boot calls `abort()` or blocks the main task at its first main loop pass, until the escape fires and clears it together with the count. The command itself does not restart; send `REBOOT` afterwards (`agent.py bootfail PANIC` does both). `DBG BOOTFAIL OFF` disarms before the restart. A power loss also clears it.

Not covered: a crash before `app_main` (static constructors, ESP-IDF startup), and a crash or hang after the first main loop pass, where the shell is reachable and `BOOTLOADER` works. A crash or hang during the lockdown sequence itself (power path, lockdown screen) is not counted either.

## Charger (`DBG CHARGER`)

The interface only reads the BQ25895. It never writes a charger register: it does not change charge current, charge voltage, input current limit, watchdog or charge enable, and it does not start an ADC conversion.

`DBG CHARGER` reads REG00 to REG0B and REG0D to REG14. `regs` lists the 21 raw values by address; the entry of REG0C is `null`. `DBG CHARGER FAULT` additionally reads the fault register REG0C and adds `fault`. Reading REG0C clears the latched faults in the chip and hides them from the firmware, which reacts to a watchdog fault only on its own read; use `FAULT` only when the experiment allows it. A second `FAULT` read shows the present state.

| Field | Source | Decoding |
|-------|--------|----------|
| `en_hiz`, `en_ilim`, `iinlim_ma` | REG00 | bit 7, bit 6, 100 mA + bits 5:0 x 50 mA |
| `conv_start`, `conv_rate`, `ico_en`, `hvdcp_en`, `maxc_en`, `auto_dpdm_en` | REG02 | bits 7, 6, 4, 3, 2, 0 |
| `otg_config`, `chg_config`, `sys_min_mv` | REG03 | bit 5, bit 4, 3000 mV + bits 3:1 x 100 mV |
| `ichg_ma` | REG04 | bits 6:0 x 64 mA |
| `iprechg_ma`, `iterm_ma` | REG05 | 64 mA + bits 7:4 x 64 mA, 64 mA + bits 3:0 x 64 mA |
| `vreg_mv` | REG06 | 3840 mV + bits 7:2 x 16 mV |
| `en_term`, `watchdog_s`, `en_timer`, `chg_timer_h` | REG07 | bit 7; bits 5:4 as 0 (off), 40, 80, 160 s; bit 3; bits 2:1 as 5, 8, 12, 20 h |
| `vbus_stat`, `chrg_stat`, `pg`, `vsys_min_reg` | REG0B | bits 7:5 (`NONE`, `SDP`, `CDP`, `DCP`, `MAXCHARGE`, `UNKNOWN`, `NONSTD`, `OTG`), bits 4:3 (`NOT_CHARGING`, `PRE`, `FAST`, `DONE`), bit 2, bit 0 |
| `fault` (`watchdog`, `boost`, `chrg`, `bat`, `ntc`) | REG0C | bit 7, bit 6, bits 5:4, bit 3, bits 2:0; only with `FAULT` |
| `vindpm_mv` | REG0D | 2600 mV + bits 6:0 x 100 mV |
| `vdpm_active`, `idpm_active`, `idpm_lim_ma` | REG13 | bit 7, bit 6, 100 mA + bits 5:0 x 50 mA |
| `adc.batv_mv`, `adc.sysv_mv` | REG0E, REG0F | 2304 mV + bits 6:0 x 20 mV |
| `adc.tspct_milli` | REG10 | 21000 + bits 6:0 x 465, in thousandths of a percent |
| `adc.vbus_good`, `adc.vbusv_mv` | REG11 | bit 7, 2600 mV + bits 6:0 x 100 mV |
| `adc.ichgr_ma` | REG12 | bits 6:0 x 50 mA |

The ADC values are those of the last conversion the firmware started itself (it starts one whenever it reads the battery voltage); `conv_start` shows a conversion in progress. `adc.ichgr_ma` is the charge current the chip measured then, not a live reading.

`DBG CHARGER HOLDCFG <s>` pauses the periodic configuration service for `s` seconds (at most 120; 0 resumes it). During the pause the firmware does not restore a configuration that the chip lost, so `DBG CHARGER` shows the chip as it is, for example whether its I2C watchdog really stays off without the service writing it every 10 s. The other restore paths keep running: an input power change, the USB enumeration, the wakeup from light sleep, a watchdog fault seen in REG0C and the preparation of deep sleep. The pause writes no register and is kept in RAM; a reset ends it. While it runs, a fallback to the chip defaults (`ichg_ma` 2048) is not repaired and the thermal derating is not updated: run it only with the battery under supervision. The pause is logged as a warning (`DBG LOG`).

`DBG CHARGER WATCH <s>` samples the charger every `s` seconds (5 to 3600; 0 stops) from the main loop and appends a `CHARGER` event when configuration or status changed. While it is on, the charger is also sampled before and after every light sleep. The watch starts only with this authenticated command. It keeps running after `LOGOUT` and after the session timed out, and ends with `WATCH 0` or a reset; its state is kept in RAM.

Decoded values are limited the way the chip limits them: `ichg_ma` at most 5056, `vreg_mv` at most 4608, `vindpm_mv` at least 3900.

The firmware holds `watchdog_s` 0, `iinlim_ma` 500 with a USB host (1500 from a charger), `en_ilim` true, `hvdcp_en` false, `maxc_en` false, `auto_dpdm_en` false, `otg_config` false, `sys_min_mv` 3300, `ichg_ma` 1024 and `vreg_mv` 4208. The chip defaults, which return after a power-on reset or a register reset, include `watchdog_s` 40, `ichg_ma` 2048, `auto_dpdm_en` true, `hvdcp_en` true and `otg_config` true; the configuration service restores the firmware values within 10 s.

## Debug sleep (`DBG SLEEP`)

`DBG SLEEP <seconds> [FORCE]` (5 to 300) makes the firmware enter its regular lock-screen light sleep once although USB is attached and the idle timeout has not passed. It is accepted only while the view stack is exactly the lock screen and no sleep inhibitor is active. The sleep runs through the same code as the regular one: the same sleep event, the synchronous render, the same wake sources and the same wake handling.

### Charger configuration and the guard

The command checks that the charger configuration described under [Battery safety](#battery-safety) survives a light sleep with a source attached. The charger watchdog is off, so the sleep does not change the configuration.

What bounds the current into the cell besides the charge current limit is the input: the lower of the IINLIM field of REG00 and the ILIM pin limit of 1.61 A. The firmware reads the charger registers (not REG0C) before it accepts the request and answers `input_not_limited` unless `iinlim_ma` is 500 or less, and `charger_io` if the registers cannot be read. `DBG` is served only over USB CDC, so a USB host has enumerated the badge and the firmware holds IINLIM at 500 mA; `input_not_limited` therefore means that the configuration is lost. Report it as a defect instead of forcing the sleep.

`FORCE` skips the check. It is meant for a supervised bench test only. A forced request is logged as a warning (`DBG LOG`).

Procedure:

1. Run `agent.py sleep <seconds>`. It reads the charger, requests the sleep, waits for the wake, reads the charger again and then sends `REBOOT` and reads it a third time. It prints a warning whenever `ichg_ma` reads above 1024.
2. Check that every charger reading (`before`, `after_wake`, `after_reboot`) shows `ichg_ma` 1024 and `iinlim_ma` 500.

`agent.py sleep --no-reboot` leaves the badge as it woke up.

### Behaviour

- A timer wakeup is always armed, with the requested duration, so the sleep ends after at most 300 s. After the wake the timer is set back to the configured light-sleep interval.
- The first wakeup ends the sleep, whatever its cause and whatever the charger reports about USB power: the timer, a key, or the charger interrupt line, for example on a charge status change (the sleep then ends early).
- The reply `{"ok":true,"sleep_s":...,"forced":...}` is sent before the sleep. The USB port stops answering and can disappear; after the wake the firmware always re-enumerates USB. The serial session times out 5 minutes after the login, and the time asleep counts, so after a long sleep the next command is rejected as not authenticated and the client sends `AUTH` again.
- `SLEEP`, `WAKE` and a `CHARGER` sample before and after (with `ichg_ma`, `iinlim_ma`, `en_ilim`) are written to the event ring without any further command, so the result can be read later with `DBG EVENTS`. REG0C is not read; a fallback to the chip defaults shows as `ichg_ma` 2048.
- If the sleep is not entered in the same main loop pass, or a sleep inhibitor became active in the meantime, the request is dropped; then no `SLEEP` event appears.
- If the cable is pulled during the sleep, the badge wakes on the lock screen as well and enters its regular sleep once the idle timeout has passed.

### Sleep trace and backstop (`DBG STRACE`, `DBG BACKSTOP`)

Every step of the lock-screen sleep, the regular one and the debug one, is recorded in RTC memory (`cdc_core/SleepTrace.h`). The trace survives every reset except power-on (the RESET button is one); it keeps the last 48 steps, oldest first, each as `[uptime_ms, boot, stage, arg]`, where `boot` counts the boots since the trace was created. Stages in their order, with `arg`:

| Stage | `arg` |
|-------|-------|
| `LOOP_ENTER` | 1 for a debug sleep |
| `ICON_RENDERED` | - (the sleep icon is on the panel) |
| `TIMER_ARMED` | configured light-sleep interval in seconds |
| `BACKSTOP_ARMED` | backstop timeout in seconds in bits 0 to 30, bit 31 set if it counts during sleep; also recorded by `DBG BACKSTOP` and when a `DBG SLEEP` request re-arms it for its own timer |
| `PRE_CALLBACKS`, `GPIO_PREPARED`, `GPIO_ARMED` | - |
| `SLEEP_START` | light sleeps since boot |
| `SLEEP_RETURN` | `esp_err_t` in bits 0 to 15, wakeup cause (ESP-IDF `esp_sleep_wakeup_cause_t`, 4 = timer, 7 = GPIO) from bit 16 |
| `KEYPAD_SAMPLED` | bit 0 keypad wakeup, bit 1 keypad IRQ line high, bit 2 charger IRQ line high |
| `GPIO_RECOVERED` | 1 if the charger reports USB power |
| `WAKE_CALLBACKS` | - |
| `BEACON_WINDOW` | bit 0 the beacon search found a new badge, bit 1 a peer connected in the window, bits 16 to 31 time of the search scan in ms (recorded before `DECIDED` when a wakeup that keeps the sleep runs a search window) |
| `DECIDED` | bit 0 debug sleep, bit 1 USB present, bit 2 keypad (not set for a key press the key lock swallowed), bit 3 alarm due, bit 4 the wakeup ends the sleep, bit 5 the beacon search found a new badge or a peer connected in its window, bits 8 to 15 wakeup source |
| `REFRESHED` | - (clock refreshed, the badge sleeps again) |
| `LOOP_EXIT` | - |
| `REENUMERATED` | bit 0 USB was re-enumerated, bit 1 a BLE link was up at that moment |
| `MAIN_LOOP` | - (first main loop pass after the sleep) |
| `USB_MOUNT` | bit 0 a USB host configured the badge since the sleep began, bits 16 to 31 ms from `MAIN_LOOP` until the watch saw it, at least 15000 when no host did |
| `BACKSTOP_RESET` | - (first stage of a boot after a reset by the backstop) |

The last stage of a trace read after a reset shows where the sleep stopped. `slow_clk` is the RTC slow clock source (ESP-IDF `soc_rtc_slow_clk_src_t`, 2 = RC_FAST_D256), `rc_fast_in_sleep` the number of requests that keep RC_FAST powered in sleep (it must be at least 1 with `slow_clk` 2), `rc_fast_kept_by_init` whether the sleep controller had to make that request at boot.

The backstop (`cdc_core/SleepBackstop.h`) runs in the normal build as well; only the trace and the two commands are agent-only. It is the RTC watchdog with a system reset that keeps RTC memory. The sleep controller arms it before every light sleep, so every wake iteration restarts it, and the sleep loop disarms it after the USB re-enumeration step; outside the loop it is off. With a timer that fits the watchdog range (2^32 slow clock ticks, about 17 h) it counts during sleep too and runs out 40 s after the timer; without a timer, or with a longer one, it counts awake time only (pause in sleep), 40 s for the sleep entry and the wake path. Deep sleep and the lockdown shutdown disarm it. A sleep that never returns or a wake path that hangs therefore ends in a reset (`reset` `WDT`, event ring `BOOT` with the same reason) with the trace intact; the next boot records `BACKSTOP_RESET` and logs `Reset by the sleep backstop`. `DBG BACKSTOP <seconds>` arms it, counting during sleep, without a sleep to restart it, to check that the reset happens; `DBG BACKSTOP OFF` disarms it. `backstop_arms` counts the `BACKSTOP_ARMED` stages since the trace was created.

## Tasks and heap

`DBG TASKS` lists every task with its priority, the stack low-water mark in bytes (`stack_min_free`) and the state (`RUN`, `RDY`, `BLK`, `SUS`, `DEL`, `INV`). All values come from one `uxTaskGetSystemState` snapshot. The core of a task is not reported: the snapshot does not contain it in this firmware configuration (`CONFIG_FREERTOS_VTASKLIST_INCLUDE_COREID` is off). If more tasks exist than the buffer holds, the reply is the error `busy`. `DBG MEM` reports the heap regions `internal`, `dma`, `psram` and `rtc`. Both use the same sources as `MEMINFO`.

## Crypto self test (`DBG CRYPTO`)

`DBG CRYPTO` runs the published vectors of `agent_debug/src/CryptoVectors.h` (FIPS 180-4, RFC 4231, RFC 5869, RFC 5903, RFC 6979, RFC 7748, RFC 8032, NIST SP 800-38A and SP 800-67, the GCM specification) and two RSA test keys through the [crypto layer](/dev/architecture/#crypto-layer). `checks` is the number of checks, `failures` the number that failed; `failed` names them and is empty on a good badge. `pbkdf2_us` is the run time of PBKDF2-HMAC-SHA-256 with 10000 iterations, `sign_us`, `verify_us` and `ecdh_us` of one P-256 operation each, in microseconds. The other times are for one operation with P-384, X25519, Ed25519 and a 2048-bit RSA key; the RSA import includes the test that both factors are prime. `stack_min_free` is the lowest free stack of the main task since boot in bytes.

The test works on constants only and touches no stored key and no secure element. It blocks the main task until the reply is sent. `tools/tests/test_crypto_vectors.py` runs the same checks on the host, with the library sources of an installed firmware toolchain.

## Framebuffer format

`DBG SCREEN` returns the frame buffer as it was when the last panel refresh started. The copy is not locked against a task that draws at that moment, so it can contain a partly drawn view exactly as the panel does. The boot splash is not captured: until the first refresh has completed, `DBG SCREEN` answers `no_frame`.

- 296 x 128 pixels, row-major, origin top left as read on the badge.
- 1 bit per pixel, 37 bytes per row, most significant bit is the left pixel.
- `1` is white, `0` is black (the polarity of 1-bit grayscale PNG).
- `data` is base64 of the 4736 bytes, `crc32` is the zlib CRC-32 of those bytes as 8 hex digits.
- `frame` counts completed panel refreshes. While a refresh is running, the image is already the new one and `frame` still has the old value.

Console output has no lock, so a log line of another task can land inside a reply line. A client verifies the frame CRC and the line CRC and repeats the request on mismatch.

## Settle semantics

`DBG SYNC` does not block. The UI counts as settled when no key injection and no `DBG KEYS` sequence is active (`keys_left` steps are still to start), the key buffer is empty, no view needs rendering, no frame animation runs (`padlock_anim`: any `FrameSequencer`, such as the padlock or custom lock frames of the lock or unlocked screen), no refresh is queued or running, and the last refresh completed at least 250 ms ago. Poll every 50 ms.

`frame` lets a client detect whether anything was redrawn: remember it before a key press and compare afterwards.

`settled` covers the key path only: injection, key dispatch, rendering and refresh. A background task (WiFi scan, BLE, plugin) can still redraw the screen later; compare `frame` to detect that.

Views that animate never settle; use a client-side timeout. An open T9 multi-tap counts as settled and shows as `pending` in `DBG VIEW`.

## Key specification

| Spec | Meaning |
|------|---------|
| `0`-`9`, `Y`, `N` | Short press, held 100 ms |
| `5:L` | Long press, held 1000 ms |
| `5:1500` | Held for the given milliseconds, 50 to 10000; less is rejected with `bad_args`, more is clamped |
| `N+Y` | Chord of two keys, held 120 ms; `N+Y` is the rescue chord back to the lock screen |
| `N+Y:500` | Chord with explicit hold time |

`DBG KEY` returns at once; the press is released by the keypad task. Injected keys overlay the physical key state inside the keypad driver, so they take the same path as real keys: debounce, long press, key repeat, deferred short press and the rescue chord. A second `DBG KEY` before the release is processed answers `busy`.

Both keys of a chord are pressed and released in the same scan. The rescue chord fires once per hold and again after all keys are released, so a second `N+Y` directly after the first fires as well.

### Key sequences (`DBG KEYS`)

`DBG KEYS <step> [<step>...]` plays up to 64 steps, separated by single spaces, and returns at once. A step is a key specification as above or a wait `~<ms>` (1 to 10000). The task `dbg_watch` presses each key once the previous one is released and 100 ms have passed, so the presses of a T9 multi-tap character stay within its 2000 ms timeout whatever the host does. A character on the same key as the one before needs a wait for the multi-tap commit, for example `~2300`. `DBG KEY` and a second `DBG KEYS` answer `busy` until the sequence has finished; `DBG SYNC` reports `keys_left` and counts the sequence as an active injection. The request line limit of 255 characters bounds a sequence as well.

## Host tool (`tools/ondevice/agent.py`)

The tool is a command line program and an importable module. It needs pyserial; images are written with the Python standard library. The PIN comes from `BADGE_PIN` or an interactive prompt.

```bash
export BADGE_PIN=...
python tools/ondevice/agent.py screenshot -o screen.png --scale 3
python tools/ondevice/agent.py press 8 8 Y -o after.png
python tools/ondevice/agent.py snap out/step1      # step1.png + step1.json
python tools/ondevice/agent.py view
python tools/ondevice/agent.py state
python tools/ondevice/agent.py selftest
python tools/ondevice/agent.py unlock                        # Y, the PIN from BADGE_PIN, Y
python tools/ondevice/agent.py version                       # VERSION as JSON: data level, wipe_complete
python tools/ondevice/agent.py setup-pin                     # first PIN from BADGE_PIN on a badge without one
python tools/ondevice/agent.py bootfail PANIC                # arm DBG BOOTFAIL, then REBOOT
python tools/ondevice/agent.py watch -o live.png --scale 3   # rewritten at every new frame
python tools/ondevice/agent.py record out/run1 8 8 Y         # 0000.png/.json, then one pair per key
python tools/ondevice/agent.py events                        # decoded event ring
python tools/ondevice/agent.py crash --elf .pio/build/cdc_badge_agent/firmware.elf
python tools/ondevice/agent.py log -n 10
python tools/ondevice/agent.py charger                       # add --fault to read REG0C
python tools/ondevice/agent.py charger --watch 10
python tools/ondevice/agent.py charger --hold 60              # pause the configuration service
python tools/ondevice/agent.py sleep 60                      # sleep, charger report, REBOOT
python tools/ondevice/agent.py tasks
python tools/ondevice/agent.py mem
python tools/ondevice/agent.py reboot                        # REBOOT, wait, print the new HELLO
python tools/ondevice/agent.py keys 4 4 ~2300 4 4 4           # DBG KEYS, then wait until settled
python tools/ondevice/agent.py type "Hi 42"                  # into the T9 entry on top
python tools/ondevice/agent.py home                          # N+Y, unlock, then Y to the main menu
python tools/ondevice/agent.py spans
python tools/ondevice/agent.py ble
python tools/ondevice/agent.py se --all                      # used slots with length, no content
python tools/ondevice/agent.py usb
python tools/ondevice/agent.py plugins
```

```python
from ondevice.agent import Agent

with Agent() as badge:
    badge.tap("8")                 # press and wait until settled
    print(badge.view()["top"])
    frame = badge.screen()         # Frame with width, height, stride, data, seq
```

`press()`, `sleep()` and `charger(fault=True)` never repeat a request after a lost or damaged reply. Other requests are repeated once in that case. A request that the shell rejected with `Not authenticated` was not run: the client sends `AUTH` again and repeats it once, whatever the request. `close()` sends `LOGOUT`.

Before every `AUTH`, at the first connection and after each reconnect, the client sends `VERSION`, which the shell serves without a login, and requires the `Profile:` line of the badge in the answer. A device that does not answer that way never receives the PIN. A badge with a blocked PIN answers only `PING` and is not recognized either.

When a read or write on the port fails, the client reconnects: it reopens the port (waiting up to 30 s for it), identifies the badge, sends `AUTH` again if the shell rejects `DBG STATE` and reads `DBG HELLO`. The result is appended to `Agent.reconnects` with `rebooted`: true when the boot counter changed or the uptime went back. A request that must not be repeated then fails with the code `port_lost`. A refused PIN is never retried. With automatic port selection the first matching serial port is tried; if that is another device, the reconnect fails after the timeout without sending the PIN, and `--port` selects the badge.

`sleep(seconds, force=False, reboot=True)` reads `DBG CHARGER`, sends `DBG SLEEP`, polls `DBG EVENTS` until a `WAKE` event appears, reconnecting and logging in again if needed, reads `DBG CHARGER` again, sends `REBOOT` and reads `DBG CHARGER` a third time. It returns the decoded events recorded since the request, the charger replies (`before`, `after_wake`, `after_reboot`), the last `HELLO` and the warnings. A warning is printed to stderr whenever `ichg_ma` reads above 1024. Unless the firmware refused the sleep, the reboot is sent even if the reply to `DBG SLEEP` was lost or a later step fails. `--no-reboot` (`reboot=False`) leaves the badge as it woke up for inspection; `--force` (`force=True`) sends `FORCE`. `crash_report()` formats `DBG CRASH` and resolves the addresses with `xtensa-esp32s3-elf-addr2line` when the tool and the ELF are found (`--addr2line`, `PATH`, or the PlatformIO toolchain folder); otherwise it prints raw addresses. `decode_event()` turns a raw ring event into named fields; the charger values of a `CHARGER` event are the ones the firmware decoded. `reboot()` sends the shell command `REBOOT` and waits until the badge answers with a new boot.

`type_text(text)` types into the `T9InputView` or `PasswordT9View` on top like a person: a letter or symbol takes one press per position in its key's character list (a copy of the firmware table, compared by the host tests), a digit a long press of its key, and a character on the same key as the previous one first waits for the multi-tap commit. It sends the steps with `DBG KEYS`, split between characters into requests of at most 64 steps, waits until settled and checks that the entry grew by exactly the text (and ends with it where the view shows its text). A character outside the T9 table raises `ValueError`. `home(unlock=True)` presses `N+Y`, checks for the lock screen, unlocks with the PIN and opens the main menu with `Y`; `unlock()` ends on the unlocked screen. `record()` also writes `animation.png`, an animated PNG of all frames.

A `main_stall` line that arrives while a request waits for its reply is printed to stderr and kept in `Agent.notices`; a request without a reply then names the held locks in its error. The port is chosen by the USB product string `BadgeV1` when pyserial lists it, else by the usual serial device names.

## Running unattended

1. Flash: `pio run -e cdc_badge_agent -t upload`. Do not erase NVS.
2. Open the port, `AUTH` with the test PIN, `DBG HELLO`, check `proto` and `caps`.
3. Reach a known state: `N+Y` (rescue chord: unloads plugins, closes modals and views, locks), wait until settled, `Y` (opens the PIN entry), the PIN digits, `Y`, wait until settled, check that `top.name` is `UnlockedView`, `Y`, check that `top.name` is `ListView`. `agent.py home` does all of this; `agent.py unlock` does the unlock part with the PIN from `BADGE_PIN`, so the PIN never appears on a command line; it presses the final `Y` only if the PIN entry counted every digit and never retries a refused PIN. `agent.py selftest` is a smoke run of its own: it locks with three `N` presses, unlocks with the PIN, opens the main menu with `Y`, moves the menu selection, sends a long press, leaves the menu with `N` to the unlocked screen and ends with `N+Y`.
4. A reboot shows as the port disappearing; the client reconnects and `DBG HELLO` reports the reset reason in `reset` and a changed `boot` counter. After `PANIC`, `TASK_WDT` or `INT_WDT` read `agent.py crash` and `agent.py events`. The full dump is read by `tools/coredump.py` in download mode (`BOOTLOADER`).
5. The port appears once per boot, at its end, right before the shell runs ([USB start](/dev/build-system/#usb-start)). A port that does not come back, or appears and vanishes in a loop, is a crash loop or a hang during boot. Warnings and errors of the boot are in `DBG LOG` once the port is back. Wait for the ROM USB device of the [crash-loop escape](#crash-loop-escape) and flash a good image with `--before no-reset`.

### First start after a wipe

A firmware with a higher minimum data level, or a changed build profile, runs the full wipe once at the first boot. The badge then has no PIN. In the agent build `DBG` and `BOOTLOADER` work without `AUTH` until a PIN is set, so the agent sets it up without a human:

1. Wait for the port. It appears once the wipe and the rest of the boot are done. `agent.py version` prints `VERSION` as JSON. `data_level.stored` is written only at the end of a completed full wipe; `wipe_complete` is true when it reaches `data_level.min`. `stored` is `null` while the wipe has not completed; it then runs again at the next boot.
2. `agent.py state` shows `"pin":{"set":false,...}`. The client sends no `AUTH` while the shell serves `DBG` without it.
3. `BADGE_PIN=<4 to 8 digits> agent.py setup-pin` presses `Y` on the lock screen (opens the PIN setup), the digits, `Y`, the digits again, `Y`, checks that the badge stored the PIN and waits for the unlocked screen.
4. From now on the shell requires `AUTH` again; the client sends it with `BADGE_PIN` at the next rejected request. `agent.py unlock` works as usual.

## Limitations

- The shell runs on the main task. If the main task hangs, no command is answered; only the `main_stall` line and the `MAIN_STALL` event report it.
- `DBG VIEW`, `DBG SYNC` and `DBG STATE` need the view stack mutex and answer `viewstack_busy` while another task holds it. `DBG SCREEN` and `DBG KEY` do not need it.
- `DBG VIEW` on a `ListView` or `PluginListView` additionally waits for the list's edit mutex without a time limit.
- A `DBG KEYS` sequence is limited to 64 steps and one request line; longer text is split by the client between characters.
- The event ring and the boot counter are lost at power loss.
- `DBG CRASH` has no time stamp for the stored dump.
- The watch state of `DBG CHARGER WATCH` and a pending `DBG SLEEP` are kept in RAM only; neither survives a reset.
- All charger reads happen on the main task; nothing is sampled while the badge sleeps or the main task hangs.
- Views without their own description report only `name` and `footer`; use `DBG SCREEN` for their content.
