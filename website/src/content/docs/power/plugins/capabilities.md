---
title: What plugins can do
description: The host capability families available to CDC Badge plugins, plus the GPIO and I2C safety policy that hard-blocks reserved pins.
sidebar:
  order: 4
---

A plugin can only do what its manifest requests and what the firmware grants. This page summarises the host capability families and the hardware-safety policy at a high level. For the full per-function contract, see the [host API reference](/dev/host-api/).

## Capability families

Plugins reach the firmware through `host_*` functions grouped into families. The families exposed by the firmware include:

| Area | Host API family | What it covers |
| --- | --- | --- |
| Storage (key/value) | `host_nvs_*` | Persistent key/value storage in a plugin-private NVS namespace. |
| Storage (files) | `host_fs_*` | Sandboxed files on the FAT partition, confined to the plugin's own folder. |
| Secure metadata | `host_rmem_*` | Named slots in the secure element's R-Memory. |
| Networking | `host_wifi_*`, `host_http_*`, `host_socket_*` | WiFi control, HTTP requests, raw sockets. |
| Bluetooth | `host_ble_*` | BLE GATT services and characteristics via the controller. |
| Badge-to-badge messaging | `host_msg_*` | MIME-typed message transfer between badges. |
| Secure element | `host_se_*` | Chip id and firmware version of the TROPIC01 secure element. |
| Crypto | `host_aes_*`, `host_base32_*`, `host_base64_*` | AES-GCM, Base32, Base64 helpers. |
| UI | `host_ui_*`, `host_view_*`, `host_display_*`, `host_i18n_*`, `host_lockscreen_*` | Views, list and canvas drawing, localized strings, lock-screen quick actions. |
| Input and events | `host_event_*` | Bus and key events. |
| GPIO and buses | `host_gpio_*` (including `host_gpio_pwm_*` and `host_gpio_watch`), `host_adc_*`, `host_i2c_*`, `host_sao_*` | Digital IO, edge actions, analog read, PWM, I2C on the expansion bus and the Grove port, on whitelisted pins only. With `gpio_trigger` in the manifest a button or sensor on a pin starts the plugin (see [Start by a device](/power/plugins/manage/#start-by-a-device)). |
| UART | `host_uart_*` | One hardware UART (UART1) on granted pins, owned by the plugin that opened it. TX and RX may share a pin for a single-wire bus. With `uart_trigger` in the manifest a device on the RX pin, such as a QR scanner, starts the plugin (see [Start by a device](/power/plugins/manage/#start-by-a-device)). |
| SPI | `host_spi_*` | One SPI master bus (SPI3) with one device on granted pins, owned by the plugin that opened it. It is a separate bus from the display and TROPIC01 bus (SPI2), whose pins stay blocked. |
| Pixel strip | `host_pixel_strip_*` | Addressable LED strip output. One strip at a time, owned by the plugin that opened it; its data pin must be granted by the manifest (`gpio_pins`, or the Grove pins with `grove`) and is locked like a GPIO pin. Strips longer than 20 LEDs are dimmed so the whole strip at full white stays within 1.2 A. |
| Power | `host_battery_pct`, `host_power_source`, `host_charge_status`, `host_set_sleep_inhibit` | Battery, power source and sleep state. |
| Alarms | `host_alarm_*` | Alarms the badge stores and rings for the plugin, also while it is not running. |
| Key access (SSH login) | `host_key_*` | SSH login signatures with the badge's existing OpenPGP authentication key and FIDO2 `ssh:` passkeys, each one confirmed and unlocked by the user on badge screens. |
| Logging | `host_log`, `host_log_hex` | Serial log output, shown only to a console logged in with `AUTH`. Plugin errors and warnings are logged at info level with an `error:` or `warn:` prefix. |

Each sensitive area is also a manifest capability flag (for example `wifi`, `ble`, `http`, `socket`, `pixel_strip`, `uart`, `spi`, `usb_cdc`, `display_lowlevel`, `sao`, `grove`, `vfat`, `alarm`, `key_access`) or a resource request (`gpio_pins`, `pwm_pins`, `adc_pins`, `i2c_bus`, `rmem`, `ecc`, `ble_service_uuids`, `message_types`, `nvs_namespace`). The firmware validates these before the plugin runs.

## Storage rules

- File access (`vfat`) is confined host-side to the plugin's own folder, `/vfat/data/<id>/`. A plugin cannot read another plugin's files or escape that directory.
- Storage is limited per plugin. A write past a limit fails with `HOST_ERR_NO_MEMORY` and writes nothing. There is no rate limit.
  - NVS: one value (blob or string) holds at most 64 KiB. The plugin's namespace holds at most 160 KiB, counted in 32-byte NVS entries. The count is an estimate, and an overwrite needs room for the old and the new copy, so a plugin at its quota cannot overwrite even a `u32` until it erases something.
  - Files: one file in `/vfat/data/<id>/` holds at most 128 KiB. The folder holds at most 512 KiB, counted in 4 KiB clusters with at least one cluster per file, so at most 128 files.
  - Files a user copies into a plugin's data folder over [USB mass storage](/power/storage-tools/#usb-mass-storage-mod_msc) count toward that plugin's file quota.
  - The limits apply to each plugin on its own. Several plugins together can still fill the shared NVS partition (about 284 KiB) or the 6 MiB `vfat` partition.
- The NVS namespace is bound to the plugin id: it is `plg_<id>` (cut to 15 characters), or a declared `nvs_namespace` that starts with this prefix, uses only `[a-z0-9_]` and has at most 15 characters.
- Plugin writes to NVS are refused (`HOST_ERR_NO_MEMORY`) when they would leave fewer than 252 free entries, the reserve for the firmware's own records. The firmware applies the same limit to its own growing data (vCards, GPG keys, certificates, bookmarks).
- Requesting R-Memory slots (`rmem`) requires a valid `nvs_namespace` to be declared as well.
- A plugin whose NVS namespace is also the namespace of another plugin you allowed or disabled is refused at start, with the conflicting plugin named in the log. An installed plugin you never allowed blocks no other. A plugin whose own default namespace (`plg_<id>`) another one merely declares still starts; only the other one is refused.
- `rmem` and `ecc` names are scoped per plugin: every R-Memory slot and ECC key belongs to the plugin id that created it, and only that plugin reaches it. Two plugins may declare the same name and still get separate slots.
- Uninstalling a plugin erases its NVS namespace, its R-Memory slots, its ECC keys and its data folder `/vfat/data/<id>/`. A later plugin, whatever it declares, starts without them. The NVS namespace stays only while another plugin you allowed has the same one.

## Network rules

- `host_http_*` and `host_browser_open` require the `http` capability; `host_wifi_request` and the WiFi scan functions require `wifi`. Calls without the flag return `HOST_ERR_NO_CAPABILITY`.
- HTTP and socket handles are bound to the plugin that opened them; another plugin's handle is invalid.

## Input rules

- Key events (`EVENT_KEY_*`) and keypad polling (`host_key_pressed`, `host_key_consume_next`) reach a plugin only while it is the foreground plugin and one of its own views (list, input, canvas or modal) has focus. On the lock screen, in a PIN prompt, or under a system modal, plugins see no keys.
- `host_ui_push_confirm` and `host_ui_push_context_menu` (modals that take the keys) open only while the plugin has input focus as above and nobody else holds the view stack exclusively (`HOST_ERR_BUSY` otherwise).
- The exclusive UI lock (`host_ui_acquire_exclusive`) requires `ui_exclusive` and is released automatically when the plugin stops. While it is held, no view is pushed or popped and no modal is shown, the plugin's own included. A long press of N, the auto-lock, the N+Y rescue chord, the bootloader mode and a language change release it.
- A plugin inactivity timer never replaces the badge's auto-lock timer.

## Display rules

- UI, canvas and display calls (`host_ui_*`, `host_view_*`, `host_sprite_*`, `host_anim_*`, `host_frames_*`, `host_display_*`, `host_fs_view*`, `host_browser_open`) work only while the plugin is the foreground plugin and the badge is unlocked. Otherwise they change nothing on screen and return `HOST_ERR_BUSY`; canvas, sprite, animation and frame sequence calls find no canvas (`HOST_ERR_NOT_FOUND`), and `host_display_*` drawing returns `HOST_ERR_NO_CAPABILITY`. Low-level drawing (`host_display_*`) also needs one of the plugin's own views or modals on top and nobody but the plugin holding the view stack exclusively, so it never paints over a badge prompt, PIN screen or system view.
- The one exception is the notification toast: a background plugin may call `host_ui_push_toast` or `host_ui_push_message` while the badge is unlocked. The badge then prefixes the text with the plugin's name ("Printer: Print done"), so the toast cannot pose as a system message. A background plugin shows no other UI.
- No plugin view or modal, toast and lockscreen alert included, opens over a badge confirmation (pairing, message offer, FIDO2, smartcard touch, permission page) or a badge PIN entry, and no plugin view opens over a badge text input. Such a call returns `HOST_ERR_BUSY`.
- Keys that a badge screen received, for example PIN digits, never reach a plugin: neither as an event nor through `host_key_*`.
- `host_ext_feature_use` and `host_msg_send_interactive` open another screen, so they also work only for the foreground plugin of the unlocked badge. `host_wifi_request` works in the background too, but then shows neither the "Connecting" toast nor the WiFi setup.
- The image and Markdown viewers need no capability. `host_ui_view_image` takes at most 512 KiB of PNG or JPEG data (more returns `HOST_ERR_INVALID_ARG`); an image above about 1 megapixel that the decoder cannot scale down shows an error in the viewer. `host_ui_view_markdown` shows the first 64 KiB of the text and copies nothing beyond. `host_fs_view_image` and `host_fs_view_markdown` read the same amounts from the file.
- Links in Markdown a plugin shows follow its capabilities. A URL link (`[text](url)`) opens in the browser only when the plugin holds `http`. An image link (`![text](file)`) opens only when the plugin holds `vfat` and the target is a bare file name of its own folder (`/vfat/data/<id>/`, for example `logo.png`). Any other link shows as plain text and cannot be selected.
- On the locked badge no plugin shows anything. A plugin [alarm](/guide/alarms/) rings there as a badge screen with the plugin's label.
- Every plugin view (list, input, canvas, info, image and Markdown viewers, confirm, context menu, toast, lockscreen alert and low-level drawing) carries a 1 px black frame along the edge of the screen. The badge draws it over the plugin's pixels after every render and before every `host_display_flush`, and the `host_display_*` drawing calls skip these pixels, so a plugin cannot remove it. System views (menus, settings, PIN entry, lock screen, prompts) never have it: a screen without the frame comes from the badge itself. The frame overlays the outermost pixel row and column on each side; the drawing area stays the full screen size, but anything a plugin draws there is covered.
- Locking the badge closes the plugin UI: the foreground plugin is unloaded (or demoted, if it is a resident `background` plugin), every view it opened closes (the image and Markdown viewers of `host_ui_view_*` and `host_fs_view*` included), and the plugin toast and lockscreen alert disappear. A pending `host_lockscreen_alert` is answered N.
- `host_lockscreen_alert` also works from a background plugin, but never on the locked badge (`HOST_ERR_BUSY`). The alert of a plugin that is not in the foreground starts with the plugin's name. While another plugin's alert is open, the call returns `HOST_ERR_BUSY`. Lock-screen quick actions (`host_lockscreen_register_action`) stay in the lock-screen menu; the plugin code they run cannot show anything.

## Key access rules

`key_access: true` lets a plugin use the badge's secrets in the secure element
on the user's behalf: SSH login signatures with keys the badge already has, and
adding TOTP entries to the 2FA store and changing or deleting the entries it
added. The permission page lists it as "Badge keys and 2FA". Because it reaches
the secure element, the first start asks a second time, with a security
warning, before it stores the confirmation.

Every request that signs or changes something runs the same consent flow: the
plugin only queues it, the badge shows what is asked and the plugin (name and
id) on its own screen, takes Y from the badge keypad only, then asks for the
PIN on its own PIN screen. One request runs at a time over all plugins, only for
the foreground plugin of the unlocked badge, and after an outcome other than
OK the plugin waits 10 s.

What the plugin gets:

- `host_key_list`: the public keys usable for an SSH login. That is the
  OpenPGP authentication (AUT) key when it is an Ed25519 key, and the FIDO2
  resident credentials whose application starts with `ssh:` (made with
  `ssh-keygen -t ed25519-sk -O resident` or `-t ecdsa-sk -O resident`). Each
  entry holds the source, the algorithm, the public key and, for FIDO2, the
  application. No credential id, user handle, private key or PIN state. The
  list needs no confirmation: a plugin with `key_access` can read these public
  keys and application names at any time while it is in the foreground, and
  they identify the badge's SSH identities.
- `host_key_sign` and `host_key_sign_result`: one signature over one SSH
  publickey login request, after the user allowed it on the badge.
- `host_key_totp_add`: a new TOTP entry (account, issuer, Base32 secret,
  digits, period, algorithm), for example from a scanned otpauth:// QR code,
  after Y and the badge PIN. The entry lands in the same store as entries made
  in the 2FA menu.
- `host_key_totp_list`, `host_key_totp_edit`, `host_key_totp_delete`: the
  entries this plugin added, without secrets; edit and delete need Y and the
  badge PIN each time. The plugin owns an entry until the user changes or
  deletes it in the 2FA menu or over USB, or uninstalls the plugin.

What the plugin cannot do:

- Read a 2FA secret or code, or list, change or delete a 2FA entry it did not
  add.
- Sign anything else. The badge parses the data as an SSH publickey userauth
  request (RFC 4252 section 7) with strict length checks and no trailing byte,
  and the algorithm name and public key in it must be exactly those of the
  chosen key. Anything else is refused with `HOST_ERR_INVALID_ARG` before any
  screen shows. There is no generic signing, decryption or APDU access.
- See or guess a PIN. The badge asks for it on its own PIN screen; keypad
  keys never reach a plugin there. Each wrong PIN counts on the key's own
  retry counter, as over USB. A plugin cannot start a PIN attempt itself: each
  request needs the user's Y on the badge first. Within one request the PIN
  screen comes back after a wrong OpenPGP PIN (or stays after a wrong badge
  PIN) until the PIN is right, the user cancels or the PIN is blocked.
- Create, import, export, copy or change a key. The API only uses the keys
  the badge already has, read-only.
- Sign without the user. Every signature shows a badge screen with the key,
  "SSH login as" and the user name, and the plugin's name and id. The screen
  is a system screen without the plugin frame. It opens only when no modal is
  shown, with a full panel refresh, and takes Y only from the badge keypad
  (not from a Bluetooth keyboard) and only after the panel shows it and every
  key was released. While it or a following PIN screen is shown, nothing else
  can open a view or modal over it, the plugin has no input focus (no key
  events, no keypad reads, no confirm or context menu), and low-level drawing
  (`display_lowlevel`) is refused. It ends on N, a long N, the badge lock, the plugin leaving the
  foreground, or 90 s without an answer.
- Name the server. The screen binds the user name and the key, not the target
  host: the session id in the signed data is an opaque hash, so the user must
  trust the plugin about which server it talks to.
- Flood the user. After a request ended without a signature, the next request
  of a plugin with the same id is refused with `HOST_ERR_COOLDOWN` for 10 s,
  also across a restart of the plugin. A request is refused with
  `HOST_ERR_BUSY` while a USB FIDO2 or OpenPGP touch request waits for the
  user, and while a modal other than a toast, a toast that waits for a key or
  another exclusive screen is open. A toast that ends by itself only delays
  the screen: the request waits for it, at most 90 s, then ends with
  `TIMEOUT`.

PINs and shared state:

- OpenPGP AUT key: after Y the badge asks for the OpenPGP user PIN (PW1). It
  is checked through the same retry counter the USB smart card uses, so wrong
  PINs on the badge and from `gpg` add up and a blocked PW1 is blocked for
  both. A correct PW1 authorizes this one signature and sets no verified
  state; a wrong one also ends a PW1 verification of a running USB card
  session, as a failed VERIFY would. The Y on the badge is the touch a user
  interaction flag (UIF) asks for. While a KDF-DO is active the key is not
  listed: the PIN is then a hash that `gpg` computes, which the keypad cannot
  enter. A plugin call never waits for a USB command: while one holds the card
  state, listing returns `HOST_ERR_BUSY` and signing fails without checking
  the PIN.
- FIDO2 credential: the Y on the badge is user presence. A credential with
  credProtect userVerificationRequired, or any credential while alwaysUv is
  on, also needs the badge PIN, which counts on the keypad counter like the
  lock screen; the signature then carries the user-verified flag. The
  signature counter of the credential goes up and is stored like for a
  getAssertion over USB, so a server's counter check stays valid.
- The keys keep working over USB exactly as before: `gpg-agent` ssh support
  over the OpenPGP card, and `ssh -i id_ed25519_sk` over FIDO2. The badge
  holds no lock or session for the plugin between requests. A USB FIDO2 or
  OpenPGP touch request that arrives while a plugin's login screen is shown
  takes priority: the login screen closes (`HOST_KEY_STATUS_CANCELLED`) and the
  USB prompt shows instead.
- One request runs at a time over all plugins. Each signature request the
  user saw is reported on the badge like a USB login, naming the plugin.

## BLE and messaging rules

- Each `ble_service_uuid` must be a 128-bit lowercase, dashed UUID outside the Bluetooth SIG 16-bit range and the firmware services; a manifest that lists such a UUID is refused at load. `host_ble_register_service` accepts only a service UUID the manifest lists, never a Bluetooth SIG 16-bit UUID or a firmware service (BLE console, 2FA challenge-response, message transfer).
- Plugin characteristics are readable and writable only over an encrypted, authenticated link to a paired host: a phone or computer pairs with the badge first. A badge paired only for transfers has no access. Notifications and indications reach only subscribers on such a link to a bonded peer.
- The central role belongs to the plugin that called `host_ble_connect` until it unloads. Discovery, reads, writes, subscriptions and disconnect work only on the link that plugin opened; another plugin's `host_ble_connect` returns `HOST_ERR_BUSY`. A plugin cannot connect to a peer the badge itself is paired with (a computer or phone, a paired keyboard, a known badge): `host_ble_connect` returns `HOST_ERR_NO_CAPABILITY`.
- Declaring `message_types` (MIME types) implies the plugin handles badge-to-badge messages; sending and receiving also require the `ble` capability. A manifest declares at most 16 types of up to 63 characters.
- A message type belongs to the plugin you allowed first. Another plugin that declares the same type is refused before its permission page, with the first plugin named in the log. To use the new one, uninstall or disable the first.
- `host_msg_register_handler`, `host_msg_send_interactive` and `host_msg_send` accept only MIME types listed in the plugin's own `message_types`. The firmware-owned types `text/vcard`, `application/pgp-keys` and `application/pgp-signature` are reserved for the firmware even when a manifest lists them. Registration fails with `HOST_ERR_BUSY` while a firmware module or another loaded plugin serves the type.
- A received message reaches the plugin's handler action, where `host_msg_sender` names its sender: name, address and whether it is a known (paired) badge. The name is chosen by the other badge's owner; only the known flag is checked by the badge. The badge reports the receipt as the plugin name with **received** and then offers to open the plugin, unless it is the plugin on screen. A plugin that was not running is loaded for the delivery and unloaded right after its handler returned, unless it asked to stay resident and has the `background` or `autoload` permission, so the handler must store what it receives.

## GPIO, PWM, ADC, and I2C safety policy

GPIO, PWM, ADC, UART, SPI, and pixel strip pin requests are checked against a single shared allow and block list (the same list used by both manifest validation and the raw GPIO serial shell), so a plugin cannot reach an unsafe pin by either route.

**Hard-blocked pins** (reserved by firmware hardware, never grantable):

```text
0, 1, 8, 10, 11, 12, 13, 17, 18, 19, 20, 21,
26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37,
38, 39, 41, 42, 45, 46, 47, 48
```

These cover the display SPI bus, the TROPIC01 secure element (chip select and its IRQ output on pin 38), the charger and IO expander, USB, and the octal PSRAM / flash data lines. A firmware built with the IDF console on UART0 also blocks pins 43 and 44.

**Plugin-usable pins** (whitelist):

```text
2, 3, 4, 5, 6, 7, 9, 14, 15, 16, 40, 43, 44
```

These are the Grove, SAO, and 40-pin header pins.

For I2C, **bus 0 is reserved** for internal hardware (the charger and IO expander) and is always rejected. Plugins use the expansion bus, I2C bus 1, which a manifest requests with `i2c_bus`, and the Grove port, bus 2, which comes with `grove`. The Grove bus follows the pin rules: from the plugin's first I2C call on, GPIO 2 (SCL) and GPIO 3 (SDA) belong to its I2C until it releases them or unloads, and the call is refused while another plugin, a UART, an SPI bus, a pixel strip or the serial shell holds one of them.

:::caution
Two whitelist pins carry a secondary role. Pin 3 is an ESP32-S3 strapping pin (sampled only at reset, where it selects the JTAG signal source) and is also wired as Grove SIG1. Pin 40 is the JTAG TDO line; on a default badge JTAG runs over the built-in USB Serial/JTAG, so the pin is free, and it only matters if pin-based JTAG or an external debugger is in use. Both stay on the whitelist; use them with care on hardware that relies on those functions.
:::

## Compatibility gate

A plugin's manifest declares the host API level it targets. The firmware loads it only if the major level matches and the minor level is not newer than the firmware provides. A plugin built for an older minor level still loads; its permission page shows a warning, and if it does not work, update it. This firmware provides host API level **0.9**.

For the complete function signatures, error codes, and level constants, see the [host API reference](/dev/host-api/) and the [plugin SDK](/dev/plugin-sdk/).
