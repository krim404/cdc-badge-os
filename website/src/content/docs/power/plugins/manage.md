---
title: Managing plugins
description: Start, stop, disable, and delete plugins on the CDC Badge, and understand background, autoload, and prevent_sleep residency.
sidebar:
  order: 3
---

Once a plugin is installed you manage it either from the on-device **Plugins** menu or over the serial console. Both act on the same plugin state.

## On-device Plugins menu

Open **Plugins** from the main menu. The list shows every installed plugin with its icon and display name. The icon comes from the plugin's manifest (`icon` or `icon_bitmap`, see [Plugin SDK & manifest](/dev/plugin-sdk/#plugin-icon)); a plugin without one shows the built-in plugin icon. Two marks between the icon and the name signal state:

- A sun marks a plugin that is currently running in the background.
- An `X` marks a plugin that has been disabled.

A plugin can show a [count bubble](#count-bubble) at the right end of its row.

The last row, **Download plugins**, opens the plugin shop, which installs and updates plugins over WiFi (see [Installing plugins](/power/plugins/install/#on-badge-plugin-shop-wifi)).

Actions:

- **Start:** select a plugin (the normal select key) to start it and open its view.
- **Context menu:** press <kbd>3</kbd> on a plugin to open its action menu. Every entry ends with **Uninstall**, and the rest depend on state:
  - Disabled plugin: **Enable**, **Uninstall**.
  - Running in the background: **Stop**, **Disable**, **Uninstall**.
  - Stopped (and not disabled): **Start**, **Disable**, **Uninstall**.

**Permissions:** the first start of a new plugin, and the first start after its `.wasm`, `.aot` or `.meta` changed, opens a page with the permissions its manifest requests first and the plugin's details below; its title row shows the plugin's icon left of the name. Name and description come from the manifest in the badge's language, else in the manifest's default language. A plugin built for an older host API level shows a warning line under its API level there; it may fail on this firmware until it is updated. **Y** allows them and starts the plugin, **N** returns to the list. Only **Y** on the badge keypad allows them, never a connected keyboard or the serial console. The badge stores a SHA-256 fingerprint of the allowed files in its internal settings storage and asks again whenever the files differ from it, whichever way they reached the badge (web installer, `tools/upload.py`, or the USB drive). Until you allow a plugin, it does not start at boot, from the shell (`PLUGIN START` answers `ERR unconfirmed <id>`), on request of another plugin, or for an incoming message. A message from another badge for a plugin you have not allowed is refused before its consent prompt: your badge shows **Message refused for**, the plugin name and **Open the plugin once**, the sending badge shows that the plugin must be opened once on your badge.

**Stop** force-unloads the plugin from RAM (its files stay on disk). **Disable** unloads it and writes a persistent marker so it will not start, including at boot. It also withdraws your permission approval. **Enable** removes that marker; the next start shows the permission page again, and an `autoload` plugin starts at boot again only after that. **Uninstall** asks for confirmation, then unloads the plugin, erases its permission approval, NVS namespace, R-Memory slots and ECC keys, its count, and deletes its files from storage, its data folder `data/<id>/` included. The same files installed again ask for the permissions again. Uninstall fails while a computer holds the USB drive; eject it first.

## Plugins as favorites

A plugin can be one of the four [favorites](/guide/lock-and-pin/#favorites) of the unlocked screen: in **Settings → Favorites → Assign**, open **Plugins** and hold <kbd>Y</kbd> on the plugin (see [Settings](/guide/settings/#favorites)). The tile shows the plugin's icon and name, and <kbd>5</kbd> on it starts the plugin as the list does, with the permission page where one is due. An uninstalled plugin's favorite shows `?` and keeps its slot; installing the plugin with the same id again brings it back.

## Count bubble

A plugin can show a number, for example unread messages, with the host call `host_ui_set_count` (firmware 0.9.1 and newer, see [Host API reference](/dev/host-api/#plugin-icons-and-count)). The badge draws it as a small bubble at the right end of the plugin's row in the plugin list and over the top right corner of its favorite tile. Above 99 the bubble reads `99+`; a count of 0 hides it.

The badge keeps the last count of each plugin across unloads and restarts, so the bubble stays while the plugin is not running. Uninstalling the plugin removes its count. At most 16 plugins can have a stored count at a time.

## Residency: foreground, background, autoload

At most one plugin is the foreground plugin (the one whose view you are looking at) at any time. What happens when you leave that view, and whether a plugin runs at boot, is controlled by three manifest capabilities:

| Capability | Effect |
| --- | --- |
| (none) | When you leave the plugin's view it is unloaded. |
| `background` | The plugin keeps running and ticking after you leave its view, instead of being unloaded. It is demoted to a resident background slot. This is **not** a boot flag: you still start it manually. |
| `autoload` | The plugin is started as a resident background instance at badge boot (headless: no foreground view). Disabled plugins and plugins whose permissions you have not allowed yet are skipped. The boot after a crash or watchdog restart starts no autoload plugin. A plugin that blocks the start restarts the badge after 90 seconds, and that boot skips autoload. |
| `prevent_sleep` | While the plugin is loaded it holds a sleep inhibitor, and the idle auto-lock does not fire while it holds the foreground. The plugin can release and take the inhibitor again (`host_set_sleep_inhibit`); a plugin without `prevent_sleep` cannot hold one. |

`background` and `autoload` are orthogonal: `autoload` governs starting at boot, `background` governs survival after you leave the view. A plugin without `autoload` stays unloaded until you start it.

When you leave the view of a `background` plugin, the badge shows a brief "runs in background" toast and then demotes the plugin off the foreground.

Locking the badge, by hand or by the idle auto-lock, closes the plugin UI the same way: the foreground plugin is unloaded, or demoted if it is a resident `background` plugin. On the locked badge no plugin shows anything; background plugins keep running headless.

No plugin starts in the foreground while the badge is locked. Unloading a plugin, for any reason, releases everything it holds: event subscriptions, WiFi holds, its BLE service, scan and connection, GPIO pins, sockets and the other host resources.

## Status indicators on the lock screen

- A **background** status icon appears whenever any plugin is resident in the background slot.
- The **caffeinated** (sleep-inhibited) icon appears when a sleep inhibitor is held, for example by a `prevent_sleep` plugin.

So a `background` plugin that also sets `prevent_sleep` makes both icons visible.

## Serial commands

The `PLUGIN` command group mirrors the on-device actions:

```text
PLUGIN LIST              # installed plugins as JSON (id, name, version, disabled)
PLUGIN INFO <id>         # manifest details: version, api_level, confirmed, caps, resources, provides, prereqs
PLUGIN START <id>        # start a plugin
PLUGIN STOP              # stop the currently active plugin
PLUGIN CMD <id> <args>   # forward a command string to a plugin, print its reply
PLUGIN ENABLE <id>       # remove the disabled marker
PLUGIN DISABLE <id>      # disable and unload from RAM
PLUGIN DELETE <id>       # delete the plugin's files
PLUGIN DEBUG             # toggle verbose plugin/host_* logging
```

`PLUGIN DELETE` removes every file for that id: `.wasm`, `.aot`, `.meta`, `.lang`, and `.disabled`. It answers `ERR delete_failed` when a computer holds the USB drive or a file could not be deleted. `PLUGIN DISABLE` unloads the plugin from RAM and writes the persistent disabled marker, so it will not start until re-enabled.

`PLUGIN CMD` prints the plugin's answer as lines starting with `| `, then a
status line: `OK`, or `ERR handler <code>` when the plugin reports a failure
(see [Plugin command replies](/dev/proto/serial-commands/#plugin-command-replies)).

The same operations are available through `tools/upload.py` (`--list`, `--info`, `--start`, `--stop`, `--delete`). See [Installing plugins](/power/plugins/install/).
