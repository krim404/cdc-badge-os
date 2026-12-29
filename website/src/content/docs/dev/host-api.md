---
title: Host API reference
description: The CDC Badge plugin host API contract - API level, error codes, and the host function families exposed to WASM plugins.
sidebar:
  order: 7
---

This page documents the host API contract that the firmware exposes to plugins.
It is built directly from the canonical header
`components/plugin_manager/include/plugin_manager/host_api.h` and the WAMR symbol
table in `components/plugin_manager/src/WamrImports.cpp`.

Every function declared in `host_api.h` is registered in the symbol table and
the two sets match exactly. For the full signatures,
parameters and return semantics, generate and read the [Doxygen reference](/api/host__api_8h.html).

For the plugin model, manifest schema and lifecycle, see the
[Plugin SDK & manifest](/dev/plugin-sdk/) page.

## API level

The API level constants are defined in `host_api.h`:

| Constant | Value |
| --- | --- |
| `HOST_API_LEVEL_MAJOR` | 0 |
| `HOST_API_LEVEL_MINOR` | 9 |
| `HOST_API_LEVEL_PATCH` | 3 |
| `HOST_API_LEVEL_STR` | `"0.9.3"` |

A plugin declares `host_api_level_min` in its manifest as `MAJOR.MINOR` or
`MAJOR.MINOR.PATCH`; a missing patch counts as 0. At load the firmware requires
the plugin major to equal the firmware major and the plugin (minor, patch) to be
less than or equal to the firmware's, compared minor first; otherwise the plugin
is rejected with an API-level mismatch that names the full level, e.g. "needs
host API 0.9.4" (`CapabilityChecker.cpp`). The module checks the same with its
exports `plugin_required_api_major`, `plugin_required_api_minor` and the
optional `plugin_required_api_patch` (0 without it). A plugin with a lower
level loads unchanged; its permission page shows a warning that it targets an
older level (`hostApiLevelOlder`).

The patch level marks additions within a minor: the speech output description
(`host_ui_desc_*`, `host_ui_announce`, `host_ui_set_list_item_alt`) needs 0.9.3, so a plugin that imports it
declares `"host_api_level_min": "0.9.3"`.

## Return codes

All fallible host functions return an `int` status. The codes are:

| Code | Value | Meaning |
| --- | --- | --- |
| `HOST_OK` | 0 | Success |
| `HOST_ERR_GENERIC` | -1 | Unspecified failure |
| `HOST_ERR_INVALID_ARG` | -2 | Bad argument (includes a misaligned typed pointer) |
| `HOST_ERR_NO_CAPABILITY` | -3 | Required manifest capability not declared |
| `HOST_ERR_NOT_FOUND` | -4 | Resource or key not found |
| `HOST_ERR_TIMEOUT` | -5 | Operation timed out |
| `HOST_ERR_NO_MEMORY` | -6 | Allocation failed, or a storage write would exceed the plugin's quota |
| `HOST_ERR_BUSY` | -7 | Resource in use / conflicting claim |
| `HOST_ERR_NOT_SUPPORTED` | -8 | Operation not supported |
| `HOST_ERR_RMEM_FULL` | -9 | Retained-memory pool exhausted |
| `HOST_ERR_COOLDOWN` | -10 | Refused for a while after an earlier request ended without result (`host_key_sign`) |

Functions that return a count or handle return a non-negative value on success
and a negative `HOST_ERR_*` on failure; handle-returning functions (HTTP, socket)
return a handle greater than zero.

## WASM import signatures

The WASM imports match the native prototypes in `host_api.h` except for six
functions whose native form has a `size_t*` in/out length parameter without a
separate capacity parameter: `host_rmem_read_named`, `host_http_read_chunk`,
`host_nvs_get_blob`, `host_fs_read`, `host_fs_size` and `host_fs_list`. Their
import takes the capacity by value and returns the byte count (or the file
size) as a non-negative value, or a negative `HOST_ERR_*` code.
`host_gpio_read` writes the level as an `int32_t` in its import. The header
declares these forms, and the import module `cdc` for every function, when it
is compiled for a wasm32 target (`__wasm__`), so a C plugin includes it
unchanged and links with `--allow-undefined`; the Rust SDK binds the import
form directly.

A buffer or string pointer outside the plugin's linear memory traps the call
and the firmware unloads the plugin. A NULL pointer from WASM is address 0 of
the linear memory, an ordinary address: an optional output is skipped through
its zero size argument, not through NULL.

`host_nvs_list_keys` and `host_fs_list` terminate every entry with `\n`, write
only entries that fit entirely into the buffer, and report the length the
complete list needs, so a caller can retry with a larger buffer.

## UTF-8 boundary

The whole host API speaks UTF-8. Text passed to UI, canvas and display functions
is converted to the display codepage internally, and text read back
(`host_ui_consume_input_text`, `host_view_canvas_get_text`) is returned as UTF-8
Plugins normally never convert anything themselves.

For message transfer, payload bytes are opaque and not converted; for text MIME
types they are UTF-8. `host_msg_send_interactive` and
`host_msg_send` take a `flags` argument; passing `HOST_MSG_FLAG_PERSIST`
remembers the peer for the power session: the badge accepts that peer's offers
without a consent prompt while unlocked. Every transfer still confirms the
numeric-comparison code; no pairing key is stored. In the handler action of
an inbound message, `host_msg_sender` (firmware 0.9.1 and newer, API level 0.9;
a plugin that imports it does not load on 0.9.0) fills a `host_msg_sender_t`: the sender's
name as UTF-8 (control characters and invalid bytes read `?`; the stored name of
a known badge, else the name of the offer, chosen by the other badge's owner),
its 6-byte identity address and address type, and `known` = 1 if the link was
encrypted with the stored key of a known (paired) badge. Outside the handler
action it returns `HOST_ERR_NOT_FOUND`. A message for an installed plugin whose
permissions the user never confirmed is declined before the consent prompt;
the receiving badge asks to open the plugin once. Two optional helpers, `host_str_to_display` and `host_str_to_utf8`,
exist for advanced cases such as pre-rendering to a specific codepage; do not
feed their output back into the auto-converting UI functions.

## Symbols and icons

The display font is the built-in 6x8 Adafruit-GFX glyph set, which is the full
IBM-PC code page 437 (CP437). The two charts below are rendered straight from the
firmware's `components/Adafruit-GFX/glcdfont.c`, so they match the panel exactly
(regenerate with `python3 tools/gen_symbol_chart.py`).

The named pictographs (`UI_ICON_*`, bytes 0x01-0x1F):

![CDC Badge UI_ICON_* icons](../../../assets/ui-icons.svg)

The complete CP437 code page (every byte 0x00-0xFF):

![CDC Badge CP437 map](../../../assets/cp437-map.svg)

There are two ways to put a symbol on screen:

- **As a list / context-menu item icon.** Pass the byte in the item's `icon`
  field. The `UI_ICON_*` names are the CP437 bytes 0x01-0x1F;
  `UI_ICON_NONE` (0) draws a default bullet. Toast /
  message / confirm views only honor a small fixed icon set (`host_api_ui.cpp`);
  other values fall back to no icon there.
- **In text** (UI strings and `host_view_canvas_draw_text`). Pass the glyph's
  normal Unicode character; the UTF-8->CP437 converter maps it to the right byte
  (`Cp437.cpp` `fromUnicode`): `♥` (U+2665) becomes 0x03, `→` (U+2192) becomes
  0x1A, the CP437 high half (accents, box-drawing, Greek, maths) maps via the
  `kHigh` table, and ASCII passes straight through. Two pictographs cannot be
  drawn as text - `0x0A` (U+25D9) and `0x0D` (U+266A) - because the text renderer
  consumes those bytes as newline / carriage-return; they are reachable only as
  the bitmap shown in the chart.

## Plugin icons and count

Four host calls work with the built-in 16x16 icons and the count bubble
(firmware 0.9.1 and newer, API level 0.9; a plugin that imports one of them
does not load on 0.9.0). Icon ids are the stable id space of the manifest
field `icon` (see [Plugin icon](/dev/plugin-sdk/#plugin-icon)): `0x001` to
`0x0FF` the CP437 glyphs, `HOST_ICON_BITMAP_BASE` (`0x100`) and up the bitmap
icons, `0` no icon.

- `host_ui_push_icon_picker(title, preselect, action_id)` (Rust
  `ui::push_icon_picker`) shows the icon picker of the badge: the bitmap
  icons, then the glyphs. `preselect` is the icon selected first; an invalid
  id selects the first icon. The view pops itself before the action fires: on
  <kbd>Y</kbd> with `idx` = the chosen icon id and `user_data` = 1, on
  <kbd>N</kbd> with `user_data` = 0.
- `host_ui_icon_id(name)` (Rust `ui::icon_id`) returns the id of a built-in
  icon name (`"sun"`, `"glyph:03"`), or `HOST_ERR_NOT_FOUND` for an unknown
  name.
- `host_ui_set_count(count)` (Rust `ui::set_count`) sets the number the badge
  shows for the calling plugin: a bubble on its favorite tile of the unlocked
  screen and at the right end of its row in the plugin list, `99+` above 99;
  0 hides it. The firmware keeps the last count of each plugin in NVS across
  unloads and restarts, writes only when it changes and removes it when the
  plugin is uninstalled. It returns `HOST_ERR_NOT_FOUND` outside a plugin
  call, `HOST_ERR_NO_MEMORY` when 16 other plugins already have a stored
  count and `HOST_ERR_GENERIC` when the count could not be stored.
- `host_view_canvas_draw_icon(x, y, icon_id)` (Rust `canvas::draw_icon`)
  draws a built-in icon on the canvas with its top left corner at (`x`,
  `y`): set pixels in the current ink, the others transparent. It returns
  `HOST_ERR_NOT_FOUND` without a canvas and `HOST_ERR_INVALID_ARG` for an
  invalid id.

`host_ui_icon_id` and `host_ui_set_count` draw nothing and work from any
plugin call, a background plugin included; the picker and the canvas follow
the display rules below.

## Function families

Each family is a Doxygen `\defgroup` in `host_api.h` with a matching
`host_api_<family>.cpp` implementation. The table below lists the family, the
manifest capability it requires (if any), and a few representative functions. It
is not exhaustive; consult `host_api.h` or the [Doxygen reference](/api/host__api_8h.html) for the
complete set.

The "Capability" column reflects what is enforced at the host-call boundary
(`HOST_ERR_NO_CAPABILITY`), not just what is documented.

| Family | Capability | Representative functions |
| --- | --- | --- |
| Logging | none | `host_log`, `host_log_hex` |
| Time / RTC | none | `host_uptime_ms`, `host_unix_time`, `host_local_time`, `host_is_time_set` |
| Power | none | `host_battery_pct`, `host_power_source`, `host_charge_status`, `host_set_sleep_inhibit` |
| Crypto | none | `host_random`, `host_sha256`, `host_hmac_sha256`, `host_aes_gcm_encrypt`, `host_base64_encode` |
| SecureElement / TROPIC01 | `rmem`, `ecc` (named slots) | `host_rmem_read_named`, `host_rmem_write_named`, `host_ecc_generate`, `host_ecdsa_sign`, `host_eddsa_sign` |
| HTTP | `http` | `host_http_open`, `host_http_set_header`, `host_http_perform`, `host_http_read_chunk`, `host_http_close` |
| Socket | `socket` | `host_socket_open`, `host_socket_write`, `host_socket_read`, `host_socket_close` |
| Net listener (inbound TCP) | `net_listen` | `host_net_listen`, `host_net_accept`, `host_net_close` |
| WiFi | `wifi` | `host_wifi_request`, `host_wifi_request_radio`, `host_wifi_is_connected`, `host_wifi_start_scan`, `host_wifi_start_scan_channel`, `host_wifi_scan_results`, `host_wifi_ftm_responder_start`, `host_wifi_ftm_start`, `host_wifi_ftm_result` |
| BLE | `ble` | `host_ble_register_service`, `host_ble_send_notification`, `host_ble_scan_start`, `host_ble_connect`, `host_ble_conn_peer`, `host_ble_subscribe`, `host_ble_subscribe_char`, `host_ble_get_mtu`, `host_ble_on_write_complete`, `host_ble_scan_is_badge`, `host_ble_track_start`, `host_ble_track_samples` |
| NVS (plugin-namespaced) | none | `host_nvs_get_blob`, `host_nvs_set_blob`, `host_nvs_get_u32`, `host_nvs_erase_all` |
| vFAT (sandboxed files) | `vfat` | `host_fs_write`, `host_fs_read`, `host_fs_remove`, `host_fs_list`, `host_fs_view`, `host_fs_view_image`, `host_fs_view_markdown` |
| UI - Views | none | `host_ui_push_toast`, `host_ui_push_list`, `host_ui_push_t9_input`, `host_ui_push_confirm`, `host_ui_push_icon_picker`, `host_ui_icon_id`, `host_ui_set_count`, `host_ui_pop`, `host_ui_view_image`, `host_ui_view_markdown` |
| Browser | `http` | `host_browser_open` |
| UI - Canvas | none | `host_view_canvas_push`, `host_view_canvas_draw_text`, `host_view_canvas_draw_rect`, `host_view_canvas_draw_circle`, `host_view_canvas_draw_triangle`, `host_view_canvas_draw_round_rect`, `host_view_canvas_draw_line`, `host_view_canvas_draw_pixel`, `host_view_canvas_draw_bitmap`, `host_view_canvas_draw_icon`, `host_view_canvas_draw_sprite`, `host_view_canvas_set_shade`, `host_view_canvas_add_slider`, `host_view_canvas_commit`, `host_view_canvas_elem_begin`, `host_view_canvas_elem_end`, `host_view_canvas_elem_set_offset`, `host_view_canvas_elem_move`, `host_view_canvas_elem_show`, `host_view_canvas_elem_remove`, `host_view_canvas_elem_clear`, `host_view_canvas_elem_set_z`, `host_view_canvas_elem_get_offset`, `host_view_canvas_elem_get_bounds`, `host_view_canvas_set_anim_policy`, `host_view_canvas_set_ink`, `host_view_canvas_marquee`, `host_view_canvas_clear_ex` |
| UI - Canvas animation | none | `host_anim_start`, `host_anim_cancel`, `host_anim_pause`, `host_anim_state`, `host_anim_active_count`, `host_anim_blink`, `host_frames_set`, `host_frames_play`, `host_frames_skip`, `host_frames_stop`, `host_frames_state` |
| Sprites | none | `host_sprite_create`, `host_sprite_create_from_surface`, `host_sprite_create_from_image`, `host_sprite_set_mask`, `host_sprite_set_flags`, `host_sprite_set_scale`, `host_sprite_set_frame`, `host_sprite_get_frame`, `host_sprite_set_frame_durations`, `host_sprite_play`, `host_sprite_stop`, `host_sprite_destroy` |
| UI - Speech output description | none | `host_ui_desc_begin`, `host_ui_desc_get`, `host_ui_desc_amend`, `host_ui_desc_commit`, `host_ui_announce`, `host_ui_set_list_item_alt` |
| UI - Low-level GFX | `display_lowlevel` | `host_display_width`, `host_display_draw_line`, `host_display_fill_rect`, `host_display_flush` |
| I18n | none | `host_i18n_tr_key`, `host_i18n_tr_core`, `host_i18n_tr_meta`, `host_i18n_current_language` |
| EventBus | none | `host_event_subscribe`, `host_event_unsubscribe`, `host_event_publish` |
| Keypad | none | `host_key_pressed`, `host_key_consume_next` |
| USB CDC | `usb_cdc` | `host_usb_cdc_write` |
| System Info | none | `host_get_firmware_version`, `host_get_build_profile`, `host_feature_enabled`, `host_cpu_load` |
| Command channel | none | `host_cmd_consume`, `host_cmd_reply` |
| Message transfer | `ble` + `message_types` | `host_msg_register_handler`, `host_msg_consume`, `host_msg_sender`, `host_msg_send_interactive`, `host_msg_send`, `host_msg_send_status` |
| External features | none to call; `provides` to serve | `host_ext_feature_use`, `host_ext_feature_available`, `host_ext_feature_register_handler`, `host_ext_feature_consume`, `host_ext_feature_result` |
| vCard store | `vcard` | `host_vcard_get_own`, `host_vcard_set_own`, `host_vcard_received_count`, `host_vcard_received_get`, `host_vcard_received_add`, `host_vcard_received_update`, `host_vcard_received_delete` |
| QR encoding | none | `host_qr_measure`, `host_qr_render_bitmap` |
| Image decoding | none | `host_image_info`, `host_image_render` |
| Offscreen surfaces | none | `host_surface_create`, `host_surface_draw_text`, `host_surface_draw_bitmap`, `host_surface_draw_sprite`, `host_surface_export`, `host_surface_export_jpg`, `host_surface_destroy` |
| Lifecycle | `background` / `autoload` (opt-in) | `host_set_resident` |
| Strings | none | `host_str_to_display`, `host_str_to_utf8` |
| GPIO / PWM / ADC / I2C / SAO | `gpio_pins` / `pwm_pins` / `adc_pins` (per pin), `grove`, `sao`, `i2c_bus` | `host_gpio_write`, `host_gpio_read`, `host_gpio_watch`, `host_gpio_pwm_start`, `host_adc_read`, `host_i2c_write_read`, `host_sao_eeprom_read` |
| Pixel strip | `pixel_strip` | `host_pixel_strip_init`, `host_pixel_strip_set`, `host_pixel_strip_fill`, `host_pixel_strip_refresh` |
| UART | `uart`, plus its pins granted as GPIO | `host_uart_open`, `host_uart_write`, `host_uart_read`, `host_uart_close` |
| SPI | `spi`, plus its pins granted as GPIO | `host_spi_open`, `host_spi_transfer`, `host_spi_close` |
| Lockscreen quick-action | none (requires an active plugin; the alert is refused on the locked badge) | `host_lockscreen_register_action`, `host_lockscreen_alert` |
| Alarms | `alarm` | `host_alarm_add_once`, `host_alarm_add_repeat`, `host_alarm_remove`, `host_alarm_clear`, `host_alarm_list` |
| Key access | `key_access` | `host_key_list`, `host_key_sign`, `host_key_sign_result`, `host_key_totp_add`, `host_key_totp_list`, `host_key_totp_edit`, `host_key_totp_delete` |

:::note[Foreground plugin of an unlocked badge only]
The UI, canvas, sprite, animation and low-level display families, `host_fs_view*`
and `host_browser_open` act only for the foreground plugin while the badge is
unlocked; any other call changes nothing on screen (see
[Display rules](/power/plugins/capabilities/#display-rules)). The exception is
the toast: a background plugin may show `host_ui_push_toast` and
`host_ui_push_message` on the unlocked badge, prefixed with its plugin name.
`host_ui_icon_id` and `host_ui_set_count` show nothing themselves and work
from any plugin call.
Locking the badge closes the plugin UI, every view the plugin opened included.
:::

:::note[Viewer input limits]
`host_ui_view_image` and `host_ui_view_markdown` need no capability and check
their input before any parser runs: an image buffer above 512 KiB returns
`HOST_ERR_INVALID_ARG`, Markdown is cut to the 64 KiB the viewer holds. The
decoder refuses images above about 1 megapixel that it cannot scale down. The
`host_fs_view_image` and `host_fs_view_markdown` file viewers read at most the
same amounts.

Links in both Markdown viewers follow the plugin's capabilities
(`PluginLinkPolicy.h`): a URL link opens in the browser only with `http`, an
image link only with `vfat` and a bare file name of the plugin's own folder.
Every other link is plain text and cannot be selected.
:::

:::note[Plugin frame]
The firmware draws a 1 px black rectangle on the outermost pixels of the
screen right after every plugin view has rendered, and `host_display_flush`
draws it before every flush. The frame overlays the
plugin's pixels: `host_display_width` and `host_display_height` still report
the full screen, but the outer pixel ring always shows black. Keep content
that must stay visible at least 1 px away from the edge. System views never
have the frame (see [Display rules](/power/plugins/capabilities/#display-rules)).
:::

:::note[Display refresh modes]
`host_display_flush(refresh_mode)` accepts `0` = full (multi-flash OTP waveform,
cleans all ghosting), `1` = partial (no flash, may ghost) and `2` = fast
(single-flash waveform, clears most ghosting); unknown values behave like `0`.
Ordinary partial flushes are subject to the firmware's ghost-escalation chain
(see [ADR-0014](/dev/adr/0014-epaper-refresh-escalation/)); an explicit full or
fast flush resets its counters, so high-churn plugins such as games can manage
their own panel hygiene. Each fast/full refresh also emits the
`EVENT_DISPLAY_REFRESH` EventBus event (begin/end) - subscribe to pause
animation while the panel is unreadable (see
[System events](/dev/plugin-sdk/#system-events)).
:::

:::caution[Breaking: background and autoload are opt-in]
`capabilities.background` and `capabilities.autoload` now only grant *permission*
to stay resident. A plugin must call `host_set_resident(true)` (typically in
`plugin_init` for an autoload service, or while running for a background one) to
actually remain loaded; otherwise it is torn down when the user leaves it, and an
autoload plugin is unloaded right after boot init. Plugins written before this
change that relied on the capability alone must add the call. A plugin running
in the background for its residency (autoloaded or left by the user) that calls
`host_set_resident(false)` is unloaded after that plugin call returns, on the
plugin tick task. Resident background plugins can be stopped from the plugin
list's `[3]` menu ("Stop background").
:::

:::note[Inbound network listener]
The socket family is outbound-only. `net_listen` adds a server: the plugin picks
a port with `host_net_listen(port, action_id)`, the firmware accepts connections
and fires the action, and `host_net_accept()` returns each as a socket handle for
the normal `host_socket_read/write/close`. Used by the thermo_printer print
server (port 9100) and the webserver example (port 80). There is one listener
for all plugins: while one of the two listens, `host_net_listen` of the other
returns `HOST_ERR_BUSY`, and a port in use returns `HOST_ERR_BUSY` as well. A
connection not taken with `host_net_accept` within 5 s is closed. WiFi is
optional: the listener binds regardless and waits; bring WiFi up
(`host_wifi_request`) for clients to reach the badge. The listen socket is
re-opened after a light-sleep network drop.

HTTP connections, sockets, the listener and its waiting connections of all
plugins share one budget of network descriptors, kept below the lwIP limits so
the firmware check and the browser always find a free connection. When the
budget is used up, opening returns `HOST_ERR_NO_MEMORY`. A kept-alive HTTP
connection closes after 10 s without a request.
:::

:::note[I2C on the Grove port]
The `host_i2c_*` calls take `HOST_I2C_BUS_EXPANSION` (1, needs `1` in `i2c_bus`)
or `HOST_I2C_BUS_GROVE` (2, needs `grove`). On the Grove port SDA is GPIO 3 and
SCL is GPIO 2, the usual Grove wiring. The firmware drives that bus in software
at about 90 kHz (`SoftI2c.h`), so a byte takes about 0.1 ms. The badge has no
pull-up resistors there; Grove modules bring their own, and the internal pull-ups
are on as a fallback.

The first call claims both pins for the plugin, which ends its PWM output or
watch on them, and returns `HOST_ERR_BUSY` when a UART, an SPI bus, a pixel strip,
another plugin or the serial shell holds one. A plugin trigger on a Grove pin
yields. The pins stay with I2C until the plugin calls `host_gpio_release` on both
or unloads; until then the other GPIO calls on them return `HOST_ERR_BUSY`,
except `host_gpio_set_pull` and `host_gpio_read`.

Each transaction first frees a bus on which a device holds SDA low, with up to 9
clocks. A device may stretch the clock for up to 25 ms. A call takes at most
250 ms, about 2000 bytes, and lets other tasks run every 10 ms. A missing
acknowledge, a line that stays low and an exceeded time return
`HOST_ERR_GENERIC`, as on the expansion bus.
:::

:::note[Alarms]
`host_alarm_add_once(unix_time, label)` and `host_alarm_add_repeat(hour, minute,
day_mask, label)` return an alarm id. `day_mask` takes the `HOST_ALARM_DAY_*`
bits (bit 0 = Sunday, as `host_tm.weekday`). The firmware stores the alarm in
NVS and rings it whether the plugin is loaded or not: the frontlight blinks and
an alarm screen shows the time and the label, also on the locked badge; the
plugin is not notified. `host_alarm_remove`, `host_alarm_clear` and
`host_alarm_list` see only the calling plugin's alarms (`HOST_ERR_NOT_FOUND`
for another plugin's id). The user and all plugins share one pool of
`HOST_ALARM_MAX` (64) alarms; adding to a full pool fails with
`HOST_ERR_NO_MEMORY`. Labels keep `HOST_ALARM_LABEL_MAX` (32) CP437
characters; control characters are dropped. Adding fails with `HOST_ERR_BUSY`
while the clock is not set. A one-shot alarm is deleted once it has rung; the
user can disable or delete any plugin alarm in the Alarms menu, and
uninstalling the plugin deletes its alarms.
:::

:::note[Command channel]
A command forwarded by the host (`PLUGIN CMD <id> <args>`) fires
`plugin_on_cmd(len)`. A plugin that is not loaded is loaded headless for the
command: `plugin_init` runs, `plugin_on_enter` does not, and its UI calls
return `HOST_ERR_BUSY` except the toast and the message, which show prefixed
with the plugin name; the screen stays as it is. After the command the
host unloads it again, unless it called `host_set_resident(true)` (during
`plugin_init` or `plugin_on_cmd`) and declares the `background` or `autoload`
capability; then it stays loaded in the background, for example until a queued
print job is done. Once it calls `host_set_resident(false)`, the host unloads it
after that plugin call returns (on the plugin tick task), unless the user started
it in between.
Inside that export the plugin reads the command with
`host_cmd_consume` and `host_cmd_reply(data, len)` appends UTF-8 text to the
reply the caller receives; call it as often as needed, `\n` separates lines.
Outside `plugin_on_cmd`, and for any other plugin, both return
`HOST_ERR_BUSY`. Control characters other than TAB
and LF and invalid UTF-8 bytes arrive as `?`. A reply holds
`HOST_CMD_REPLY_MAX` (4096) bytes; text beyond is dropped at a character
boundary, the call returns `HOST_ERR_NO_MEMORY` and the caller sees the reply
as truncated. The return value of `plugin_on_cmd` is the result the caller
sees: `HOST_OK` is success, any other value is a failure reported with that
code; the reply is delivered in both cases. On the serial console the reply and
result appear as described in
[Plugin command replies](/dev/proto/serial-commands/#plugin-command-replies).
:::

:::note[HTTP and WiFi]
`host_http_open`, `host_wifi_request` and the WiFi scan functions return
`HOST_ERR_NO_CAPABILITY` without the `http` or `wifi` capability.
With no WiFi network saved, `host_wifi_request` and the `wifi_connected`
prerequisite fail at once with `HOST_ERR_TIMEOUT`, and the badge opens its
WiFi setup flow on the unlocked badge; ask again once the user saved a
network. `host_http_set_body` takes at most 1 MiB. `host_http_perform` reads the whole response (at most 1 MiB) and follows
redirects only within the request's origin; `host_http_location` returns the
target of any other redirect.
:::

:::note[WiFi radio hold and FTM ranging]
`host_wifi_request_radio` takes the same hold as `host_wifi_request` but only
switches the radio on in station mode, without joining a network; scans and
FTM sessions need it. `host_wifi_ftm_responder_start` opens a soft-AP with a
visible SSID, a random BSSID per start and a password nobody learns; it answers
WiFi FTM (IEEE 802.11mc) requests from any badge, and with a station link it
shares that link's channel. One responder runs per badge; it stops with
`host_wifi_ftm_responder_stop` or when its plugin unloads, before the plugin's
holds are returned. `host_wifi_ftm_start` runs one session of about one second
without association; `host_wifi_ftm_result` reports the estimated distance,
which reads long when a body or wall is in the way and never reads short.
:::

:::note[BLE tracking]
`host_ble_track_start` records the RSSI of every advertising packet from one
address while any scan runs, also when the 32-entry scan result list is full
and the device does not appear in it. The badge keeps the newest 32 samples;
`host_ble_track_samples` hands them out oldest first. One address is tracked per
badge, by the plugin that started it, until it stops or unloads.
`host_ble_scan_is_badge` tells whether a scanned device advertises the
badge-to-badge transfer service.
:::

:::note[Send status]
`host_msg_send_status` reports the most recent send the calling plugin
started with `host_msg_send` or `host_msg_send_interactive`:
`HOST_MSG_SEND_PENDING` while the peer is picked, the link is set up, the
peer's user decides and the payload is transferred, `HOST_MSG_SEND_DONE` once
the payload reached the receiving plugin's handler action, and
`HOST_MSG_SEND_FAILED` with a `HOST_MSG_REASON_*` (declined, no handler,
permissions unconfirmed, timeout, out of range, cancelled and others)
otherwise. The record stays until the plugin sends again or unloads.
:::

:::note[Storage quota]
`host_nvs_set_blob`, `host_nvs_set_str`, `host_nvs_set_u32` and `host_fs_write`
check the per-plugin limits in `StorageQuota.h` before they write: one NVS value
at most 64 KiB, the namespace at most 160 KiB, one file at most 128 KiB and the
data folder at most 512 KiB. A write past a limit returns `HOST_ERR_NO_MEMORY`
and changes nothing. See [Storage rules](/power/plugins/capabilities/#storage-rules)
for how usage is counted.
:::

:::note[Canvas display list]
One canvas records at most 128 draw commands, 2 KiB of text and 8 KiB of
bitmap data until the next clear. A draw past a limit is dropped without an
error, and the badge logs `display list full` once. Draw patterns such as
dotted lines as one bitmap, not pixel by pixel.
:::

## Plugins started by a device or a pin

With `uart_trigger` or `gpio_trigger` in its manifest (host API level 0.9.4) a plugin starts although it
is not loaded: when a device on its UART receive pin sends a frame, or when a
pin changes its level. There is no call for it; the plugin learns the reason
through the calls it uses anyway:

- **UART:** it opens the UART on that pin in `plugin_on_enter`, and
  `host_uart_read` returns the waiting frame, header included, before the bytes
  of the line.
- **Pin:** it watches the pin with `host_gpio_watch`, in `plugin_init` or
  `plugin_on_enter`. The next tick fires the action of the watch once with
  `HOST_GPIO_WATCH_STARTED` (`0x100`) added to the level in `user_data`.
  Without that flag the action reports an edge as usual.

See [Triggers](/dev/plugin-sdk/#triggers).

## Key access

`key_access: true` gives a plugin SSH login signatures with the badge's
existing keys and its own TOTP entries in the 2FA store; the rules, the consent
flow and the security model are in
[What plugins can do](/power/plugins/capabilities/#key-access-rules). Every
function returns `HOST_ERR_NO_CAPABILITY` without the flag and `HOST_ERR_BUSY`
unless the caller is the foreground plugin of the unlocked badge. Requests
report their outcome as `plugin_on_action(action_id, 0, status)` with a
`HOST_KEY_STATUS_*` value.

- `host_key_totp_add(name, issuer, secret_base32, digits, period, algorithm,
  action_id)` queues a new TOTP entry: label 1-64 bytes, issuer 0-32 bytes
  (together with `period/` for a period other than 30 at most 64), Base32
  secret of at most 64 bytes, digits 6-8 (0 for 6), period (0 for 30),
  `HOST_KEY_TOTP_SHA1/SHA256/SHA512`. `HOST_ERR_INVALID_ARG` for a bad field.
  An existing entry with this label and issuer shows only after the user
  confirmed, as `HOST_KEY_STATUS_FAILED`, so a plugin cannot probe the store.
- `host_key_totp_list(host_key_totp_t* out, size_t* count)` lists the entries
  this plugin owns, without secrets; `id` is the handle for edit and delete.
- `host_key_totp_edit(id, ...)` queues a change with the fields of the add; an
  empty secret keeps the stored one. `host_key_totp_delete(id, action_id)`
  queues a deletion. Both return `HOST_ERR_NOT_FOUND` for an entry the plugin
  does not own.

All of them need firmware 0.9.2 and newer, API level 0.9; a plugin that
imports one of them does not load on older firmware. The SSH functions:

- `host_key_list(host_key_t* out, size_t* count)` lists the usable keys: the
  OpenPGP AUT key (`HOST_KEY_SRC_GPG_AUT`, `HOST_KEY_ALG_ED25519`) when it is an
  Ed25519 key and no KDF-DO is active, then the FIDO2 resident credentials whose
  application starts with `ssh:` (`HOST_KEY_SRC_FIDO2`,
  `HOST_KEY_ALG_SK_ED25519` or `HOST_KEY_ALG_SK_P256`), at most
  `HOST_KEY_LIST_MAX`. `pubkey` holds 32 bytes (Ed25519) or 65 bytes
  (`0x04 || X || Y`, P-256); `application` the FIDO2 application.
  `HOST_KEY_SRC_PIV_9A`, `HOST_KEY_ALG_P256` and `HOST_KEY_ALG_RSA` are reserved
  and never listed.
- `host_key_sign(source, index, msg, len, action_id)` queues a signature with
  entry `index` of the plugin's last `host_key_list` (`source` must match it;
  within 1 s `host_key_list` returns the same list again). `msg` must be exactly the data an
  SSH client signs for a publickey login: `string session_id` (1-64 bytes),
  `byte 50`, `string user` (1-32 printable ASCII bytes, no space),
  `string "ssh-connection"`, `string "publickey"`, `byte 1`,
  `string algorithm`, `string public key blob`, nothing after it, at most
  `HOST_KEY_MSG_MAX` bytes. The algorithm and blob must be those of the key:

  | Key | Algorithm | Public key blob |
  | --- | --- | --- |
  | OpenPGP AUT Ed25519 | `ssh-ed25519` | `string "ssh-ed25519"`, `string pubkey` (32) |
  | FIDO2 Ed25519 | `sk-ssh-ed25519@openssh.com` | `string "sk-ssh-ed25519@openssh.com"`, `string pubkey` (32), `string application` |
  | FIDO2 P-256 | `sk-ecdsa-sha2-nistp256@openssh.com` | `string "sk-ecdsa-sha2-nistp256@openssh.com"`, `string "nistp256"`, `string pubkey` (65), `string application` |

  Anything else returns `HOST_ERR_INVALID_ARG` and shows nothing. Otherwise the
  badge asks the user (Y, then the PIN the key needs) and fires
  `plugin_on_action(action_id, 0, status)` with a `HOST_KEY_STATUS_*` status:
  `OK`, `DECLINED` (N), `CANCELLED` (PIN entry cancelled, long N, badge lock,
  plugin left the foreground; then no action fires), `PIN_BLOCKED`, `TIMEOUT`
  (90 s on one screen, or 90 s queued behind a toast) or `FAILED`.
  `HOST_ERR_BUSY`, a transient refusal, unless one of the plugin's own views
  is on top under at most toasts that end by themselves, with no other modal,
  no toast that waits for a key and no exclusive screen open; also while
  another request runs and while a USB FIDO2 or OpenPGP touch request waits
  for the user. A toast that ends by itself does not refuse the request: the
  screen opens once it is gone. `HOST_ERR_COOLDOWN` for 10 s after the last
  request of a plugin with the same id ended without a signature. A USB FIDO2 or OpenPGP touch request closes an
  open login screen (`CANCELLED`). The screen binds the user and the key, not
  the server.
- `host_key_sign_result(sig, &flags, &counter)` returns that status once and,
  for `HOST_KEY_STATUS_OK`, writes the 64-byte signature: Ed25519, or `r || s`
  for P-256. For FIDO2 `flags` is the authenticator flags byte (`0x01` user
  present, `0x04` user verified) and `counter` the signature counter; both are
  0 for OpenPGP. `HOST_ERR_BUSY` while the user is asked, `HOST_ERR_NOT_FOUND`
  without a result.

The plugin builds the SSH signature blob: for `ssh-ed25519`
`string "ssh-ed25519"`, `string sig`; for `sk-ssh-ed25519@openssh.com`
`string "sk-ssh-ed25519@openssh.com"`, `string sig`, `byte flags`,
`uint32 counter`; for `sk-ecdsa-sha2-nistp256@openssh.com`
`string "sk-ecdsa-sha2-nistp256@openssh.com"`,
`string (mpint r, mpint s)`, `byte flags`, `uint32 counter`. The FIDO2
signature is over `SHA-256(application) || flags || counter || SHA-256(msg)`,
which is what OpenSSH checks.

## Canvas animation

The canvas has a three-layer animation model, from manual to fully
host-driven:

1. **Elements** (`host_view_canvas_elem_*`) are named groups of draw commands
   with a replay offset, visibility and a z layer. Record content once, then
   move / hide / re-layer it without rebuilding the display list.
   `host_view_canvas_elem_clear` re-records an element's content in place
   (live counters); `host_view_canvas_elem_get_bounds` returns its box for
   edge and collision checks.
2. **Tweens** (`host_anim_*`) animate an element's offset on the host clock:
   duration, delay, easing (`HOST_EASE_*`: linear, quad/cubic in/out/in-out,
   overshoot, bounce, elastic, step), repeat with optional yoyo, chaining via
   `start_after`, and a completion action
   (`plugin_on_action(done_action_id, handle, elem_id)`). `host_anim_blink`
   toggles visibility as a one-call convenience. While anything runs the host
   commits the canvas automatically, no per-frame plugin code.
3. **Sprites** (`host_sprite_*`) are multi-frame 1-bpp frame sheets (packed
   rows, MSB-first, frames stacked vertically, the surface/QR/image layout).
   Sources: a raw buffer, a composed surface sliced into a grid
   (`host_sprite_create_from_surface`) or an encoded PNG/JPEG filmstrip
   decoded and dithered in one call (`host_sprite_create_from_image`). Draw
   them by reference with `host_view_canvas_draw_sprite` inside an element,
   and `host_sprite_play` advances frames (once / loop / ping-pong, per-frame
   durations, completion action). An optional mask plane paints white pixels
   too; flags flip horizontally/vertically and rotate in 90-degree steps, and
   `host_sprite_set_scale` upscales 2x-4x, both lossless on 1-bpp.

Two conveniences round it off: `host_view_canvas_marquee` renders a text once
and scrolls a window through it seamlessly on the host clock (ticker for long
lines), and `host_view_canvas_set_ink` records white-drawing shapes, an
eraser for wipe transitions and cut-outs over previously drawn content.

**Frame sequences** (`host_frames_*`) are a flip-book that the firmware
paces and refreshes like its own lock-screen animations, through the same
`FrameSequencer`. `host_frames_set` copies up to `HOST_FRAMES_MAX_COUNT` (16)
1-bpp frames of one size, at most the body size, with a length of exactly
`count * ((width + 7) / 8) * height` bytes. `host_frames_play(first, length,
backward, frame_ms, x, y, final_refresh)` shows a run of them in a box inside
the body, one every `frame_ms` (200 to 60000 ms, 800 is one partial
refresh). Every intermediate frame is a flash-free partial refresh that the
ghost escalation does not count. The sequence keeps its total time: a frame on
the panel stays until the next one is due, and on a panel slower than
`frame_ms` the overdue intermediate frames are skipped, so a short frame time
may show fewer frames than the run holds. Then, `length * frame_ms` after the
first frame, the canvas content is the final frame, which is always shown,
refreshed partial, full or "settle" (full once enough partials ran since the
last full), so draw the picture that should stay before playing. Any key press and any view or modal
over the canvas skip to the final frame (the key then goes its usual way),
toasts wait while a sequence runs, and popping the canvas stops it and frees
the frames. The end fires `EVENT_FRAMES_DONE` (see
[System events](/dev/plugin-sdk/#system-events)); `host_frames_skip`,
`host_frames_stop` and `host_frames_state` skip, abort and query it.

Sprites are canvas resources and normally die with `host_view_canvas_clear`.
A plugin that builds several screens around the same sheets clears with
`host_view_canvas_clear_ex(HOST_CANVAS_CLEAR_KEEP_SPRITES)` instead: the
assets (frames, masks, flags, scale, current frame) survive, only their
playback stops; call `host_sprite_play` again after recording the new
screen. Elements, tweens and widgets are dropped either way.

:::note[E-paper pacing and ghosting]
The panel's partial waveform takes ~250 ms, so ~5 fps is the physical ceiling;
`host_view_canvas_set_anim_policy(policy, max_fps)` caps the step rate (1..5,
default 4). Steps are computed from elapsed time (slow refreshes drop frames
instead of slowing motion), so design tweens with durations of 500 ms and up.
Under the default `AUTO` policy, animations refresh flash-free (no mid-motion
escalation) and the host issues one FAST cleanup about a second after the last
animation ends, plus a rare hygiene FAST during endless loops to bound
ghosting. `LIGHT` disables the automatic cleanups; pair it with explicit
`host_view_canvas_commit(true)` when the plugin wants full control.
:::

The `canvas_demo` example (pages 7 to 9) shows easing comparison, chained
entrances, sprite playback with flip-on-turn, masked sprites over dithered
backgrounds and z-order layering; page 11 replays a frame sequence on every
`EVENT_FRAMES_DONE`.

:::caution[GPIO safety]
GPIO, PWM and ADC access is gated per pin against a firmware blocklist (display
SPI, TROPIC01, charger, USB, PSRAM, flash) and a user-pin whitelist, enforced at
manifest load (`CapabilityChecker.cpp`) and again on each `host_gpio_*`
call. A pin claimed by another plugin is refused at the first access with
`HOST_ERR_BUSY`.
:::

## Speech output description

With speech output on, the firmware describes every plugin view without any
plugin call: a standard view by its own description (list entries, input
values, info text), a canvas by the text drawn on it, in reading order. Text a
plugin draws with `host_display_draw_text` counts too: the text drawn from the
first drawing call after a flush up to the next `host_display_flush` is
captured into the plugin's top view or modal, and the flush announces what
changed (the first flush on a view without a key press). Call the
`host_ui_desc_*` functions only where that default is not enough: a secret or
code to read character by character, a graphic without text, a layout the
drawn text does not explain.

1. `host_ui_desc_begin()` records the default description of the plugin's top
   view or modal (a system notice above it is looked through) and returns its
   number of body lines. A view the plugin just showed or changed is drawn
   first, so its drawn text is part of it. Drawn text is captured only while
   speech output is on (always in the agent debug build); with it off, a
   canvas or low-level view has no body lines.
2. `host_ui_desc_get(part, index, out, cap)` reads it: `UI_DESC_TITLE`,
   `UI_DESC_VALUE`, `UI_DESC_TEXT` (every body line), `UI_DESC_LINE` (body
   line `index`, from 0) or `UI_DESC_KEYS`, at most `HOST_UI_DESC_TEXT_MAX`
   bytes.
3. `host_ui_desc_amend(part, index, op, text, label, group)` changes one part:
   `UI_DESC_REPLACE`, `UI_DESC_DROP`, `UI_DESC_SPELL` (letters with their case)
   or `UI_DESC_SPELL_HEX`; `UI_DESC_ALT` adds an alt text after the body. A
   commit that changes the alt text after a key announces it as the focus,
   e.g. the selected entry of a canvas list.
   Spelled characters go out one per unit in groups of `group`, each group on
   its own line, after `label`. An edit holds at most `HOST_UI_DESC_AMEND_MAX`
   amendments with `HOST_UI_DESC_AMEND_BYTES` of text; an amendment past that
   answers `HOST_ERR_NO_MEMORY`. A text or label longer than
   `HOST_UI_DESC_AMEND_BYTES - 1` bytes answers `HOST_ERR_INVALID_ARG`.
4. `host_ui_desc_commit()` binds the amendments to that view. They apply each
   time the view is described, to what it shows then, until the next commit
   for the view or until it leaves the view stack. A commit without
   amendments restores the default.

`host_ui_announce(text)` announces an event without a screen change, at most
once per `HOST_UI_ANNOUNCE_INTERVAL_MS` (1 s) and `HOST_UI_ANNOUNCE_MAX` (160)
bytes; a no-op while speech output is off.

Every announcement of a plugin's view or modal, and every `host_ui_announce`,
starts with `Plugin <name>: ` in the UI language, `<name>` being the plugin's
localized manifest name (its id without one). No amendment changes or removes
this prefix.

State markers in drawn text and labels read as words: `[x]` checked, `[ ]`
unchecked, `[ON]` on, `[OFF]` off, `[SUSP]` suspended, `[--]` inactive,
`[FAIL]` error.

A list entry reads what its icon says after its label, e.g. "2 Inbox, unread".
The firmware names the icons with a meaning and keeps every other icon silent:

| Icon | Text |
| --- | --- |
| `UI_ICON_ERROR` (0x01) | error |
| `UI_ICON_HEART` (0x03) | favorite |
| `UI_ICON_ALERT` (0x13) | warning |
| `*` (0x2A) | active (on, connected or chosen); nothing after a label that ends in `: on` or `: off` in the UI language |
| check mark (0xFB) | installed |
| crossed out (`icon_disabled`) | disabled |

`host_ui_set_list_item_alt(index, text)` (Rust `describe::item_alt`) sets the
text of row `index` of the plugin's top list in place of the firmware's, `""`
says nothing for its icon; the text takes at most `HOST_UI_LIST_ALT_MAX` bytes. `host_ui_update_list_item` and
`host_ui_insert_list_item` start a row with the firmware's text, so set it after
them. A key that changes the icon of the focused row is announced with the new
text once the plugin call returns.

Every call needs the foreground plugin of the unlocked badge with one of its
own views or modals on top, or the image or Markdown viewer it opened
(`host_ui_view_image`, `host_ui_view_markdown`, `host_fs_view_*`), else
`HOST_ERR_NOT_FOUND`. An alt text gives the image viewer a description. A system view (PIN
entry, confirmation, firmware prompt) is never read or amended, and no plugin
reads another plugin's view. A plugin call that shows a view holds the
announcements until it returns, so a view is announced with the description
the same call commits. Pass text already translated with
`host_i18n_tr_key`; the firmware words around it ("List", "capital",
"symbol") follow the UI language.

## Full signatures

This page is a map, not a complete signature list. For every function's exact
prototype, parameters and return contract, build and open the generated
[Doxygen reference](/api/host__api_8h.html), which is rendered from the Doxygen comments in
`host_api.h`.
