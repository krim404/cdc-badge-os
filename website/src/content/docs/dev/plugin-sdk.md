---
title: Plugin SDK & manifest
description: The CDC Badge plugin model, repository topology, manifest schema, capability declarations and lifecycle entry points.
sidebar:
  order: 6
---

A CDC Badge plugin is a sandboxed WebAssembly module. The badge loads it from
the plugins partition and links it against a fixed host API. This page covers
the plugin model, where the canonical API lives, the manifest schema, the
capability flags and the lifecycle exports a plugin implements.

For the full per-function host API surface, see the [Host API reference](/dev/host-api/).
To build and flash plugins onto a badge, see [Installing plugins](/power/plugins/install/).

## The plugin model

Plugins run inside a WAMR (WebAssembly Micro Runtime) interpreter, not as
statically linked firmware. Each plugin is a WASM module whose exports the host
calls (lifecycle entry points) and whose imports come from a single host module
named `cdc`. All host functions a plugin can call are imported from that module
(`host_api.h:8`).

The bridge between WASM and firmware is a native symbol table in
`components/plugin_manager/src/WamrImports.cpp`. Each row uses a `W(...)` macro
that maps a host function name to its wrapper and a type signature
(`WamrImports.cpp:884-1126`). The signature notation is:

| Token | Meaning |
| --- | --- |
| `i` | 32-bit integer |
| `I` | 64-bit integer |
| `$` | NUL-terminated string |
| `*~` | buffer pointer followed by its length |
| `*` | bare pointer (see note below) |

WAMR injects the `wasm_exec_env_t` as the first C argument automatically
(`WamrImports.cpp:29-31`).

:::caution[Pointer validation]
A bare `*` pointer argument is only 1-byte-validated by WAMR. Any host call
that reads or writes more than one byte through such a pointer re-validates the
full extent against the calling instance's linear memory; otherwise a plugin
could drive an out-of-bounds access into native heap (`WamrImports.cpp:35-41`).
:::

## Repository topology

The firmware repository is the canonical source of the host API contract. The
header `components/plugin_manager/include/plugin_manager/host_api.h` is the C ABI
contract (`host_api.h:3-6`). The sibling Rust SDK repository
(`cdc-badge-plugins`) consumes a copy of that header under its `sdk/` folder.

| Repository | Role | Host API |
| --- | --- | --- |
| `cdc-badge-os` (this repo) | Firmware + canonical `host_api.h` | source of truth |
| `cdc-badge-plugins` | Rust SDK, examples, web installer | mirrored copy in `sdk/` |

The SDK copy must stay byte-identical to this repo's `host_api.h`. A CI job in
both repositories detects drift between the two copies (`host_api.h:5-6`). Any
change to the host API surface (signatures, error codes, level constants) has to
be committed in both repositories together, or existing plugins break.

## Manifest schema

Every plugin ships a `meta.json` parsed into a `PluginManifest`
(`PluginManifest.h:2-3`). The parser is in
`components/plugin_manager/src/PluginManifest.cpp`. It rejects a manifest that
repeats a key within one object, gives a known field the wrong JSON type, or
holds a number that is not an integer in range (pins and buses 0-255); unknown
keys are ignored. `tools/validate_manifest.py` in the plugin repository applies
the same rules.

### Top-level fields

| Field | Type | Notes |
| --- | --- | --- |
| `id` | string | Required; 2 to 32 chars of `[a-z0-9_]`, starting with a letter, equal to the file name of the plugin (`PluginId.h`) |
| `version` | string | Required |
| `host_api_level_min` | string `"major.minor"` or `"major.minor.patch"` | Required; two or three decimal parts of at most 65535 each, a missing patch is 0 (`PluginManifest.cpp`) |
| `author` | string | Optional (`PluginManifest.cpp:137-141`) |
| `icon` | string | Optional; a built-in icon by name (`gear`) or `glyph:XX`, see [Plugin icon](#plugin-icon) |
| `icon_bitmap` | string | Optional; an own 16x16 icon as 64 hex digits, see [Plugin icon](#plugin-icon) |
| `linear_memory_kb` | number | Default 64; validated to the range 16..4096 (`CapabilityChecker.cpp`); caps the module's linear memory, rounded up to whole 64 KB pages (`Plugin.cpp`): `memory.grow` beyond it returns -1, a module whose initial memory is larger does not load |
| `i18n` | object | `default_language` (default `"en"`), `meta`, `strings` (`PluginManifest.cpp:160-164`); each `meta` field maps language codes to texts. The plugin list, the info and permission page, favorites and feedback toasts show `name` and `description` in the badge's language: `meta.name` and `meta.description` of the plugin's `<id>.lang` file for a language other than English, else the manifest text in the badge's language, in English, in `default_language`, in its first language, and for the name the id (`PluginManifest::localizedMeta`) |
| `capabilities` | object | See below (`PluginManifest.cpp:166`) |
| `prerequisites` | object | Named prerequisite specs (`wifi_connected`, `time_synced`, `battery_min`, `usb_connected`, `not_charging`, `min_free_psram`, `min_free_dram`, `unlocked`); an unknown name stops the start. `on_fail` is `"abort"` (default), `"warn"` (log, start anyway) or `"callback"` (`plugin_on_prerequisite_failed` decides). `wifi_connected` needs the `wifi` capability (`Prerequisites.cpp`) |

A manifest with an empty `id`, `version` or `host_api_level_min` is rejected
(`PluginManifest.cpp:143-147`). So is a manifest file larger than 16 KiB
(`PluginManifest::MAX_BYTES`) or one that nests objects or arrays
more than 8 levels deep (`cdc_core/JsonScan.h`, `kMaxJsonDepth`); the same
nesting limit applies to the plugin's `<id>.lang` file, which holds at most
2048 entries per language. The badge lists at most 64 plugins.

### Plugin icon

The badge shows a plugin with a 16x16 icon in the plugin list, left of the
name in the title row of its info and permission page, and on its favorite
tile of the unlocked screen. A manifest sets it with at most one of two
fields (`parse_icon` in `PluginManifest.cpp`):

- `icon`: a built-in icon by name. An unknown name makes the manifest invalid.
- `icon_bitmap`: an own icon as exactly 64 hex digits (upper or lower case),
  32 bytes: 16 rows top to bottom, 2 bytes per row, the most significant bit of
  the first byte is the leftmost pixel, a set bit is black. Any other length or
  a non-hex digit makes the manifest invalid.

A manifest with both fields is invalid. Without either, the plugin shows the
built-in `plugin` icon. The icon shows black on white and inverted when
focused, so it must read both ways.

The built-in icons share one id space, a stable contract that only grows at
the end (`components/cdc_views/include/cdc_views/Icons.h`, see
[ADR-0031](/dev/adr/0031-stable-menu-ids-and-favorites/)):

| Id | Name |
| --- | --- |
| `0x001` to `0x0FF` | `glyph:XX`, the CP437 glyph with code `0xXX` of the built-in font, drawn at text size 2 and centered (10x14 visible pixels in the 16x16 cell); `glyph:00`, `glyph:20` and `glyph:FF` are no icon |
| `0x100` to `0x118` | the bitmap icons, in this order: `sun`, `alarm`, `calendar`, `key`, `mail`, `wifi`, `bluetooth`, `beacon`, `usb`, `lock`, `gear`, `star`, `heart`, `info`, `sensor`, `camera`, `music`, `game`, `chat`, `user`, `card`, `printer`, `home`, `globe`, `plugin` (`IconArt.inc`) |

`glyph:` takes exactly two hex digits (`glyph:03` is a heart). The plugin
repository documents the same table with every id in `docs/manifest_schema.md`.
The host calls `host_ui_icon_id`, `host_ui_push_icon_picker` and
`host_view_canvas_draw_icon` use these ids (see
[Host API reference](/dev/host-api/#plugin-icons-and-count)).

### API level matching

At load time the firmware checks the requested level against its own. The
level is `MAJOR.MINOR` or `MAJOR.MINOR.PATCH` (a missing patch is 0). The
plugin's major version must equal the firmware major, and the plugin's (minor,
patch) must be less than or equal to the firmware's, minor first; otherwise the
load fails with an API-level mismatch naming the full required level
(`CapabilityChecker.cpp`). A plugin with a lower level loads unchanged; the permission page shown before its first start warns that
it targets an older level. The current firmware
level is read from `host_api.h` (see the [Host API reference](/dev/host-api/)).

## Capability declarations

Capabilities are declared under `capabilities` in `meta.json`. Boolean flags
opt into a subsystem; list flags reserve named resources.

### Boolean capabilities

These map one-to-one to `PluginCapabilities` (`PluginManifest.h:22-51`,
`PluginManifest.cpp:56-69`):

| Flag | Effect |
| --- | --- |
| `wifi` | Use the WiFi family |
| `ble` | Use the BLE family |
| `http` | Use the HTTP family |
| `socket` | Use the TCP/UDP socket family |
| `ui_exclusive` | Intend to acquire the exclusive UI lock |
| `display_lowlevel` | Use the low-level framebuffer GFX family |
| `sao` | Use the SAO add-on (EEPROM/pins) |
| `grove` | Use the Grove connector pins, also as I2C bus 2 (`HOST_I2C_BUS_GROVE`) |
| `pixel_strip` | Drive an addressable LED strip |
| `uart` | Use the plugin UART on granted pins |
| `spi` | Use the plugin SPI bus on granted pins |
| `background` | Keep ticking after the user leaves the view; not a boot flag (`PluginManifest.h:31-36`) |
| `usb_cdc` | Write to the USB-CDC stream |
| `prevent_sleep` | Hold a sleep inhibitor while loaded |
| `vfat` | Sandboxed file access in `/vfat/data/<id>/` (`PluginManifest.h:39-44`) |
| `alarm` | Set alarms of its own with `host_alarm_*`; the firmware stores and rings them |
| `key_access` | The badge's secrets with the user's consent via `host_key_*`: SSH login signatures with the existing OpenPGP AUT key and FIDO2 `ssh:` credentials, and adding, listing, changing and deleting the plugin's own TOTP entries (see [Key access](/dev/host-api/#key-access)); asks a second time with a security warning before the first start |
| `autoload` | Start the plugin as a resident background instance at boot (`PluginManifest.h:45-51`) |

`background` and `autoload` are orthogonal: `autoload` governs loading at boot,
`background` governs survival after the user leaves the view.

### List capabilities

These reserve named or numbered resources (`PluginManifest.h:53-62`,
`PluginManifest.cpp:93-100`):

| Flag | Type | Notes |
| --- | --- | --- |
| `rmem` | string array | Named retained-memory slots; each name 1..15 chars (`CapabilityChecker.cpp:59-65`) |
| `ecc` | string array | Named ECC key slots; each name 1..15 chars (`CapabilityChecker.cpp:67-73`) |
| `ble_service_uuids` | string array | 128-bit lowercase UUIDs, validated at load (`CapabilityChecker.cpp:24-38`) |
| `message_types` | string array | MIME types this plugin can send and receive; a non-empty list implies messaging, which also requires `ble`; at most 16 entries of up to 63 characters. `text/vcard`, `application/pgp-keys` and `application/pgp-signature` are reserved for the firmware (`PluginManifest.h:56-58`) |
| `gpio_pins` | number array | Must pass the GPIO blocklist and whitelist (`CapabilityChecker.cpp:75-84`) |
| `pwm_pins` | number array | Same pin policy as `gpio_pins` (`CapabilityChecker.cpp:86-95`) |
| `adc_pins` | number array | Same pin policy as `gpio_pins` (`CapabilityChecker.cpp:97-106`) |
| `i2c_bus` | number array | `1` for the expansion bus. Bus 0 is reserved for internal hardware (`CapabilityChecker.cpp:108-115`); the Grove bus needs `grove` instead of an entry here |
| `uart_trigger` | object | Start by a device on the UART receive pin, see [Triggers](#triggers) |
| `gpio_trigger` | object | Start by a button or sensor on a pin, see [Triggers](#triggers) |
| `nvs_namespace` | string | NVS namespace, at most 15 chars of `[a-z0-9_]` starting with `plg_<id>`; without it the namespace is `plg_<id>` cut to 15 chars (`nvsNamespaceBound` in `CapabilityChecker.cpp`) |

### Triggers

A trigger starts the plugin while it is not loaded. A plugin may declare either
one or both, on different pins. Such a plugin declares
`"host_api_level_min": "0.9.4"`.

`uart_trigger` waits for a device that sends a frame without being asked, for
example a QR scanner:

```json
"uart": true,
"grove": true,
"uart_trigger": { "rx": 3, "baud": 9600, "heads": [3, 4] }
```

| Field | Value |
| --- | --- |
| `rx` | Receive pin; granted like a GPIO pin, and the plugin needs `uart` |
| `baud` | 9600 to 115200, 8N1 |
| `heads` | 1 to 4 byte values a frame starts with |

A frame is one head byte, a 16-bit length (high byte first) and 1 to 7089 data
bytes.

`gpio_trigger` waits for a button, a motion sensor or similar:

```json
"grove": true,
"gpio_trigger": { "pin": 3, "edge": "falling", "pull": "up" }
```

| Field | Value |
| --- | --- |
| `pin` | A pin of the [whitelist](/power/plugins/capabilities/#gpio-pwm-adc-and-i2c-safety-policy), granted by `grove`, `sao` or a pin list |
| `edge` | `falling` for a button to ground, `rising` for an output that goes high |
| `pull` | `up`, `down` or `none` |
| `debounce_ms` | Optional, 0 to 1000, default 20: how long the level has to last after the edge |

A wrong or missing field rejects the manifest.

What both have in common:

- **Owner.** The first installed plugin that declares the trigger, that the user
  allowed and left switched on in the plugin menu. There is one owner for each
  of the two. A pin the UART trigger uses is not available to the GPIO trigger of
  another plugin.
- **Pin.** The firmware listens while nobody holds the pin, the UART trigger also
  only while no plugin has the plugin UART. Any call that claims the pin or the
  UART and the serial shell get it at once. The firmware never drives it.
- **Event.** One event waits for at most 2 minutes. It is gone when the plugin
  takes it, the user dismisses it, it expires, the plugin is disabled, switched
  off or uninstalled, the N+Y rescue chord is used, and before deep sleep.
- **Start.** On the unlocked badge the plugin starts at once, also under a
  notice, but not while a prompt or menu is open. While another plugin or a text input is in front, a toast shows
  and the plugin starts afterwards. The locked badge blinks its light once and
  shows an alert that asks to unlock: Y opens the PIN entry, N drops the event.
  A plugin whose files changed since the user allowed it does not start.
- **Light sleep.** The active level wakes the badge, for the UART the low one. A
  pin that has this level when the badge goes to sleep is skipped for that sleep.
- **Limit.** After three wakeups or waiting events without an unlock the trigger
  rests until the unlock.

Frames of the UART trigger:

- The newest complete frame waits; the same one received again does not renew its
  age.
- Open the UART on `rx` in `plugin_on_enter`. `host_uart_read` returns the waiting
  frame, header included, then the bytes of the line.
- The frame the plugin read or the user dismissed last is ignored until it was
  away for 2 s, so a code still in front of the scanner does not reopen the
  plugin. The firmware keeps only its length and a hash for that. Any other frame
  counts at once.
- The frame that wakes the badge is cut, so the badge waits up to 3 s for the
  device to send it again.

Events of the GPIO trigger:

- An active level that lasts `debounce_ms` is one event, once per press. More
  events while one waits change nothing. A level that is active already when the
  firmware starts to listen does not count.
- Watch the pin with `gpio::watch` in `plugin_init` or `plugin_on_enter`, with any
  edge. The next tick then fires its action once with `gpio::WATCH_STARTED` added
  to the level. Set direction and pull first, they are not taken over.
- A press that wakes the badge counts when the level is still active right after
  the wakeup, without the debounce time.

The example `grove_blink` uses it for a button. The code is in `PluginTrigger.h`,
`UartTrigger.h`, `GpioTrigger.h` and `TriggerCore.h`; the reasons are in
[ADR-0034](/dev/adr/0034-plugin-triggers/).

### How capabilities are enforced

There are two enforcement points.

1. **Load time.** `CapabilityChecker::validate` rejects bad API levels, an
   out-of-range `linear_memory_kb`, over-long `rmem`/`ecc` names, blocked or
   non-whitelisted GPIO/PWM/ADC pins, I2C bus 0, malformed or firmware-reserved
   BLE UUIDs and an NVS namespace not bound to the plugin id
   (`CapabilityChecker.cpp`).
2. **Per call.** Some families return `HOST_ERR_NO_CAPABILITY` on every call
   when the matching flag is missing: BLE (`host_api_ble.cpp:120,240`), socket
   (`host_api_socket.cpp:51,115`), vFAT (`host_api_fs.cpp:49`), low-level
   display (`host_api_display.cpp:28,51`), pixel strip
   (`host_api_pixel_strip.cpp:45,112`), USB CDC (`host_api_usb.cpp:15,24`),
   message transfer (`host_api_msg.cpp`), HTTP and the browser (`http`,
   `host_api_http.cpp` / `host_api_ui.cpp`), WiFi request and scan (`wifi`,
   `host_api_wifi.cpp`) and the exclusive UI lock (`ui_exclusive`).
3. **Start time.** A plugin whose NVS namespace is the namespace of another
   plugin the user allowed or disabled, or that provides a feature an allowed
   plugin listed before it already provides, is refused
   (`PluginManager::checkClaims`).

### Storage limits

NVS and file writes are bounded per plugin (`StorageQuota.h`): one NVS value at
most 64 KiB, the NVS namespace at most 160 KiB, one file at most 128 KiB and the
data folder `/vfat/data/<id>/` at most 512 KiB in 4 KiB clusters (at most 128
files). A write past a limit returns `HOST_ERR_NO_MEMORY` and writes nothing.
The limits do not stop several plugins from filling the shared partitions
together. See [Storage rules](/power/plugins/capabilities/#storage-rules) for
the counting details.

## Lifecycle entry points

A plugin implements the exports in
`components/plugin_manager/include/plugin_manager/plugin_lifecycle.h`. The host
imports these from the WASM export table. At load it checks the type of every
lifecycle export it calls and rejects a module whose type differs from the
header (`plugin_lifecycle.h:6-8`).

### Required

| Export | When it fires |
| --- | --- |
| `plugin_required_api_major()` / `plugin_required_api_minor()` | Read at load; a missing export, another major or a higher (minor, patch) than the firmware's host API level refuses the plugin |
| `plugin_init()` | Once after load (`plugin_lifecycle.h:23`) |
| `plugin_deinit()` | Before unload (`plugin_lifecycle.h:24`). Neither it nor `plugin_on_exit()` runs when the N+Y rescue chord, a critical battery or a full wipe unloads the plugin, or after a trap; the firmware releases its resources anyway |
| `plugin_on_enter()` | The user opens the plugin (`plugin_lifecycle.h:25`) |
| `plugin_on_exit()` | The user leaves the plugin: the last of its views left the view stack and its queued actions are delivered, or the badge locks (`plugin_lifecycle.h:26`). A plugin that never pushed a view stays in the foreground until the badge locks or another plugin starts |

### Optional

Omit any of these if the plugin does not need them
(`plugin_lifecycle.h:28-37`):

| Export | Purpose |
| --- | --- |
| `plugin_required_api_patch()` | Patch part of the required host API level, read at load next to major and minor; 0 without the export |
| `plugin_on_action(action_id, selected_idx, user_data)` | A UI view, event subscription or message handler fired an action |
| `plugin_on_button(button_code)` | A key was pressed while one of the plugin's views has the input focus; `button_code` is the key character. Delivered on the next tick |
| `plugin_on_event(event_type, event_value)` | Once per event that matches one of the plugin's `host_event_subscribe` masks, after the subscription's `plugin_on_action` |
| `plugin_on_tick(uptime_ms)` | Periodic tick, fires every ~50 ms (~20 Hz); not a redraw signal - throttle e-paper updates to real changes |
| `plugin_on_cmd(len)` | The host pushed a command; pull it with `host_cmd_consume`, answer with `host_cmd_reply`; return `0` or a negative `HOST_ERR_*` code, which the caller receives (see [Plugin command replies](/dev/proto/serial-commands/#plugin-command-replies)) |
| `plugin_on_prerequisite_failed(prereq_id, error_code)` | A prerequisite with `on_fail=callback` failed: `prereq_id` is its index in the manifest list, `error_code` a negative `HOST_ERR_*`. Return 0 to start anyway, non-zero to abort the start |

### Time limits of a call

The firmware ends a call of an export that runs for too long
(`PluginCallLimit.h`). The call traps with "call time limit exceeded", the
plugin is unloaded without `plugin_on_exit()` and `plugin_deinit()`, and the
badge shows "stopped: error or no response" with the plugin's name (a failed
start shows the start error, a command ends with `ERR trap`).

| Call | Busy time | Whole time |
| --- | --- | --- |
| On the main task: `plugin_on_cmd`, `plugin_init`, `plugin_on_exit`, `plugin_deinit` and the other calls outside the tick | 8 s | 75 s |
| `plugin_on_enter` (the loading toast is shown) | 60 s | 75 s |
| On the plugin tick task: `plugin_on_tick`, `plugin_on_button`, view actions, most event and message actions | 60 s | no limit |

Busy time is the time in plugin code and in host functions. The time inside
`host_http_perform`, `host_socket_open`, `host_socket_read`,
`host_socket_write` and `host_wifi_request` counts only for the whole time:
their own timeouts bound it. Storage, UART, Bluetooth, display and secure
element calls count as busy time. A nested call shares the limits of the
outermost call. A call also traps after 500 million WASM instructions.

While a call on the main task runs, the badge takes no keys. Split long work
into steps on `plugin_on_tick`.

## The action-callback contract

Most interactive host calls take an `action_id`. When the corresponding event
happens, the host calls `plugin_on_action(action_id, selected_idx, user_data)`.
The meaning of `selected_idx` (often written `idx`) and `user_data` depends on
the view:

| View / source | `idx` | `user_data` |
| --- | --- | --- |
| List select (`host_ui_push_list`) | selected row index | `items[i].item_id` (`host_api.h:858-866`) |
| Context menu (`host_ui_push_context_menu`) | selected item position, 0-based | `items[i].item_id` (`host_api.h:796-801`) |
| Confirm (`host_ui_push_confirm`) | unused | 1 on Y, 0 on N (`host_api.h:786-790`) |
| T9 / password input | text length on confirm, 0 on cancel | 1 on confirm, 0 on cancel (`host_api.h:804-821`) |
| PIN entry | PIN length on confirm | 1 on confirm, 0 on cancel, 2 when the attempt limit is reached; answer each confirm with `host_ui_pin_entry_result` (`host_api.h`, `host_ui_push_pin_entry`) |
| Slider / date / time | n/a | 1 on confirm (read via `host_ui_consume_input_int`), 0 on cancel (`host_api.h:832-856`) |
| Color picker | packed `0xRRGGBB` | 1 on Y (`host_api.h:839-845`) |
| EventBus subscription | event-type bit position | event payload; for key events the ASCII key code (`host_api.h:1191-1199`) |
| Canvas key callback | focused widget id | the ASCII key code; every key a focused widget does not take, N included. With `key_action_id` 0 there is none and N closes the canvas (`host_view_canvas_push`) |
| Canvas widget callback | widget id | `CANVAS_WIDGET_CHANGED`, `_COMMITTED` or `_CANCELLED`. Slider: 6/2 increase, 4/8 decrease, Y commits, N cancels. Text: 0 to 9 multi-tap, a long digit inserts the digit, Y commits, N deletes the last character and on empty text cancels. Button: Y commits, N cancels |

:::tip[idx is on-screen position, user_data is your id]
For lists and menus, `idx` is the on-screen row position and `user_data` is the
`item_id` the plugin set in each `ui_item_t`. Bind list commands to `user_data`,
never to `idx`: the displayed order may differ from the plugin's storage order
(`host_api.h:858-866`).
:::

View actions are queued and delivered by the plugin tick task, never from
inside the key handler. The input views that fire on both confirm and cancel
pop themselves before the action fires; read committed text with `host_ui_consume_input_text` and integers
with `host_ui_consume_input_int` (`host_api.h:804-856`). The PIN entry is the
exception on confirm: it stays until the plugin answers with
`host_ui_pin_entry_result(true)` (the PIN is right, the view pops) or
`host_ui_pin_entry_result(false)` (a wrong PIN; the view counts it against
`max_attempts` and takes the next entry).

A long press of N is the system cancel command and never reaches a plugin view
as a key or long press: it cancels the top view like the view's own cancel.
Inputs and the confirm dialog fire their cancel action (`user_data = 0`),
lists, info views and the canvas close, and the canvas long-press action never
fires for N. An exclusive UI lock is released first. `EVENT_KEY_LONG_PRESS`
subscribers still receive the event.

## Speech output

Speech output describes every plugin view for blind users without any plugin
code: standard views by their own description, a canvas and low-level drawing
by the text drawn on it. Amend the description only where that is not enough,
with the Rust module `describe` (C: `host_ui_desc_*`, see
[Speech output description](/dev/host-api/#speech-output-description)):

- a secret or code that must be read character by character:
  `Edit::spell`, or `Edit::spell_shown` for a value the view wraps over lines;
- a graphic that carries meaning without text: `Edit::alt`; a changed alt
  text committed after a key is announced as the focus, so a canvas list can
  name its selected entry;
- a layout the drawn text does not explain: `Edit::replace`;
- a list icon that shows a state the firmware does not name, such as
  "unread": `describe::item_alt(index, text)` after pushing the list and after
  `ui::update_list_item` / `ui::insert_list_item`.

```rust
describe::amend(|edit| {
    edit.spell_shown(&fingerprint, i18n::tr_key("fingerprint"), 4, describe::Spell::Text)?;
    edit.alt(i18n::tr_key("qr_alt"))
})?;
```

`describe::announce(text)` reports an event without a screen change, such as
"Game over". Take every text from the plugin's i18n table; a plugin that uses
`describe` needs host API level 0.9.3: declare `"host_api_level_min": "0.9.3"`.

## System events

Subscribe to system-wide events with
`host_event_subscribe(event_mask, action_id)`, where `event_mask` is a bitwise
OR of the `EVENT_*` flags below. When a subscribed event fires, the host calls
`plugin_on_action(action_id, idx, user_data)` with `idx` = the event's ordinal
(the bit position) and `user_data` = the event payload. Background-capable
plugins receive events even when off screen. Cancel with
`host_event_unsubscribe(id)`; `host_event_publish(subtype, value)` broadcasts an
`EVENT_MODULE_EVENT` to other plugins. It takes a sub-type up to `0xFF` and a
value up to `0xFFFFFF` and answers `HOST_ERR_INVALID_ARG` beyond that.

Each flag is `(1u << ordinal)` of the matching core `EventType`, which is the
single source of truth (a `static_assert` in the firmware guards the match), so
the plugin-facing bits are contiguous.

| Event | Bit | Payload (`user_data`) |
| --- | --- | --- |
| `EVENT_KEY_PRESSED` | 0 | ASCII key code (`'0'..'9'`, `'Y'`=89, `'N'`=78), only for a key that a plugin view or modal received |
| `EVENT_KEY_RELEASED` | 1 | ASCII key code |
| `EVENT_KEY_LONG_PRESS` | 2 | ASCII key code |
| `EVENT_POWER_USB_CONN` | 3 | - |
| `EVENT_POWER_USB_DISCONN` | 4 | - |
| `EVENT_POWER_CHARGING` | 5 | `1` charging started, `0` stopped |
| `EVENT_POWER_BATT_LOW` | 6 | - |
| `EVENT_POWER_BATT_CRIT` | 7 | - |
| `EVENT_SYSTEM_UNLOCK` | 8 | - |
| `EVENT_SYSTEM_LOCK` | 9 | - |
| `EVENT_SYSTEM_SLEEP` | 10 | - |
| `EVENT_SYSTEM_WAKE` | 11 | - |
| `EVENT_BLE_CONNECTED` | 12 | connection handle |
| `EVENT_BLE_DISCONNECTED` | 13 | connection handle |
| `EVENT_TIMER_TICK` | 14 | uptime in seconds, once per second |
| `EVENT_MODULE_EVENT` | 15 | sub-type in bits 0-7, value in bits 8-31 |
| `EVENT_DISPLAY_REFRESH` | 16 | `1` at begin, `0` at end |
| `EVENT_FRAMES_DONE` | 17 | `1` skipped, `0` played out |

`EVENT_POWER_BATT_LOW` and `EVENT_POWER_BATT_CRIT` fire when the battery policy
enters its low and its critical or empty level (see
[Power, battery & sleep](/guide/power-sleep/#low-battery)). Right after the
critical event the badge locks, unloads every plugin and sleeps, so a plugin
cannot count on running any longer. `host_is_battery_low()` and
`host_is_battery_critical()` compare a fresh reading with the same thresholds.

`EVENT_FRAMES_DONE` fires when a frame sequence of the plugin's canvas
(`host_frames_play`, see [Canvas animation](/dev/host-api/#canvas-animation))
reaches its final frame, skipped by a key, a covering view or
`host_frames_skip`, or played out. A sequence whose overdue intermediate
frames the firmware skipped to keep its total time counts as played out. Only
the foreground plugin receives it.

`EVENT_KEY_RELEASED` fires when a key is let go, with the same focus rule as
the other key events.

The key that starts a plugin (Y in the plugin list or its context menu, Y on
the permission page) stays with the system: neither its press nor its release
reaches the plugin, and keys pressed before every key is released are dropped.

`EVENT_SYSTEM_SLEEP` fires once before the lock screen enters light sleep and
before a deep sleep (holding N, critical or empty battery); timer wakeups that
only refresh the clock in between send nothing. `EVENT_SYSTEM_WAKE` fires when
the light sleep ends (a key, USB, a due alarm). A deep sleep ends in a reboot,
so no wake event follows it. Only background plugins run during the lock
screen, so these reach background plugins; the battery deep sleep unloads every
plugin right after the event.

`EVENT_DISPLAY_REFRESH` fires around a FAST or FULL e-paper refresh (the visible
multi-flash), during which the panel is unreadable; PARTIAL refreshes stay
silent. Subscribe to pause animation or game logic between begin and end - the
snake plugin uses it to hold its step so the snake never moves unseen:

```rust
// plugin_on_enter
event::subscribe(event::DISPLAY_REFRESH, ACT_REFRESH)?;

// plugin_on_action(action_id, idx, user_data)
if action_id == ACT_REFRESH {
    refresh_busy = user_data != 0;   // 1 = pause, 0 = resume
}
```

## Building and installing

Plugins are stored on the plugins FAT partition as a `<id>.wasm` payload plus a
`<id>.meta` manifest. Upload them over the serial console with
`PLUGIN UPLOAD <id> <size> <crc32_hex>` followed by the binary stream, then run
`PLUGIN START <id>` (`PluginSerialCommands.cpp:558,564`). The repository ships a
Python helper at `tools/upload.py`, and the SDK repository provides a web
installer.

See [Installing plugins](/power/plugins/install/) for the end-to-end build and
flash workflow.
