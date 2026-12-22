---
title: Installing plugins
description: Install plugins on the CDC Badge from the on-badge plugin shop over WiFi, the browser web installer, the tools/upload.py CLI, or the PLUGIN serial commands.
sidebar:
  order: 2
---

Installing a plugin means writing its files to the `plugins` partition. There are four routes: the on-badge plugin shop over WiFi, the browser web installer, the `tools/upload.py` command-line tool, and the raw `PLUGIN UPLOAD` serial commands. All of them write the same files and run the same manifest check.

## Files involved

A complete install needs at least the manifest and the binary:

- `<id>.meta`: the JSON manifest (id, version, capabilities, resources).
- `<id>.wasm` (or `<id>.aot`): the WebAssembly binary. Uploading an `.aot` removes any existing `.wasm` for that id, and vice versa.
- `<id>.lang` (optional): a translation overlay for the plugin's UI strings.

The plugin id is taken from the manifest's `id` field: 2 to 32 characters of `a-z`, `0-9` and `_`, starting with a letter. Files whose name is not such an id, or whose manifest names another id, are ignored. `tools/upload.py` and the web installer refuse a manifest with any other id before they send a command.

## On-badge plugin shop (WiFi)

The badge downloads plugins itself, without a computer. Open **Plugins** and select the last row, **Download plugins**. WiFi must be connected already (see [Wi-Fi & time](/guide/wifi-time/)); otherwise the shop shows **Connect WiFi first**. The shop holds the connection for each download and releases it afterwards, so the WiFi state stays as it was.

The list starts with the shop source row, then one row per plugin of the shop's catalog: name and catalog version on the first line, the short description on the second. A check mark before the version means this version is installed; an up arrow means an older version is installed and the catalog has an update. A warning sign (!!) before the version means the plugin needs a newer firmware: its `host_api_level_min` in the catalog is above the host API level of this firmware. Speech output reads such a row as "Needs firmware with API x.y.z", and selecting it shows the same message instead of starting the download.

Select a plugin to install or update it. The badge downloads the plugin's manifest first and shows its page with version, author, API level, memory, the permissions it requests, the installed version if any, and the description. **Y** installs it, **N** cancels. A progress page shows the download of each file (`meta`, `wasm`, `lang`) and the outcome; leaving it before the plugin page was answered cancels the install. The first start of the new plugin still asks for its permissions as described in [Managing plugins](/power/plugins/manage/).

Security and integrity:

- Only `https://` is used, with certificate validation against the firmware's trust store. Redirects are followed only to `https://` URLs.
- A plugin whose catalog entry or downloaded manifest needs a newer host API level is refused with **Firmware too old** and the needed and provided levels; nothing is installed.
- Every file must have exactly the size and SHA-256 the catalog lists. Files are written next to the installed ones as `<file>.partial` and replace them only after all files matched and the manifest passed the same check as `PLUGIN UPLOAD_META`. A failed or cancelled install deletes the partial files and leaves the installed plugin untouched.
- The install needs as much free space on the partition as the files listed in the catalog, like a serial upload. It is refused while a computer holds the USB drive.

### Shop source

The default shop is the plugin site of the [cdc-badge-plugins repository](https://github.com/krim404/cdc-badge-plugins), `https://krim404.github.io/cdc-badge-plugins/` (build-time default `FEATURE_PLUGIN_SHOP_URL` in `cdc_core/feature_flags.h`). Select the source row for **Change shop**, **Default shop** and **Reload**.

Another shop is any `https://` base URL that serves the same layout: `catalog.json` in that folder, as written by `tools/generate_catalog.py` of the plugins repository, with a `host_api_level_min` per entry (the manifest's field; an entry without a valid one is skipped) and file URLs that are absolute `https://` URLs, paths from the host root (`/...`), or paths relative to the catalog's folder (`./dist/<id>.wasm`, without `..`). The URL may be up to 200 characters, without spaces, `?` or `#`. The badge stores a changed source in its internal settings and drops it again on **Default shop**.

:::caution
Install plugins only from sources you trust. A plugin can misuse the data and access its capabilities grant, and send that data elsewhere. Whenever the shop source changes to anything but the default, on the badge or with `PLUGIN SHOP_SOURCE`, the badge shows this warning until <kbd>Y</kbd> or <kbd>N</kbd> dismisses it.
:::

## Browser web installer

The CDC Badge plugins project ships a Rust SDK, example plugins, and a Web-based installer that uploads over the browser serial port. It lives at the [cdc-badge-plugins repository](https://github.com/krim404/cdc-badge-plugins). Open its pages site, connect the badge, and follow the installer.

The installer offers the released plugins of that repository's `plugins/` folder except `sdk_probe`, and checks every downloaded file against the SHA-256 and size listed in its catalog before it uploads anything. The example plugins and `sdk_probe` are published with each release but installed with `tools/upload.py`.

## CLI: tools/upload.py

`tools/upload.py` is the unified upload tool in this repository. It talks to the badge over USB-CDC serial at 115200 baud and auto-detects the port (override with `--port`). It requires `pyserial` (`pip install pyserial`).

If the firmware was built with `FEATURE_SECURE_SERIAL`, the tool sends `AUTH <pin>` before any command. It takes the PIN from the `BADGE_PIN` environment variable or asks for it. `--pin` also works, but puts the PIN in the process list and the shell history.

Install or update a plugin (uploads meta first, then the binary, then the optional language file):

```bash
python tools/upload.py --wasm hello.wasm --meta hello.meta.json
python tools/upload.py --wasm hello.wasm --meta hello.meta.json --lang hello.lang.json
```

The id is read from `meta.json#id`. Override it with `--id`.

Other modes:

```bash
python tools/upload.py --list          # list installed plugins (JSON)
python tools/upload.py --info hello     # show one plugin's manifest details
python tools/upload.py --start hello    # start a plugin
python tools/upload.py --stop           # stop the active plugin
python tools/upload.py --delete hello   # delete a plugin
```

The tool can also write a UI language overlay to `/vfat/system/i18n/` and reload it (`--lang-overlay lang_<code>.json`), and stream an arbitrary file onto the partition (`--put <file> [--dir <dir>] [--name <n>]`). These use the VFAT serial shell rather than the plugin upload path.

:::caution
Each upload writes through the badge's serial console. Avoid running the serial monitor at the same time, since both contend for the same USB-CDC port.
:::

## Serial commands

Upload is exposed directly over the serial console as a binary stream. The command arms a receiver, the badge replies `READY`, then exactly `<size>` raw bytes follow, and the firmware verifies a CRC32 over the whole stream before committing the file:

```text
PLUGIN UPLOAD <id> <size> <crc32_hex>
PLUGIN UPLOAD_AOT <id> <size> <crc32_hex>
PLUGIN UPLOAD_META <id> <size> <crc32_hex>
PLUGIN UPLOAD_LANG <id> <size> <crc32_hex>
PLUGIN ABORT
```

Notes verified from the firmware:

- An upload session auto-aborts with `ERR upload_timeout <received>/<size>` after **15 seconds** without a byte, and when the session of the uploading console ends; the partial file is deleted. `<received>` is the number of payload bytes the badge got before the timeout.
- Before `READY` the badge refuses an upload with `ERR no_space` when the partition has less free space than the announced size, and with `ERR target_is_dir` when the target is a directory.
- `PLUGIN UPLOAD_META` checks the manifest before it stores it: `ERR manifest_invalid` when it does not parse or names another plugin id, `ERR manifest_rejected <detail>` when a capability check fails (for example a reserved BLE service UUID). The badge repeats these checks at every plugin start.
- The new file replaces the old one only after every byte was written and the CRC-32 matches; a failed upload (`ERR write_failed`, `ERR crc_mismatch`, a timeout) leaves the previous file and the running plugin untouched.
- During an upload every byte from the uploading console is payload, so `PLUGIN ABORT` stops a running upload only when sent from the other console (USB or BLE) with its own `AUTH` session; without one, wait for the 15 second timeout.
- Uploading a `.wasm` that overwrites the currently active foreground plugin unloads that plugin first.
- Re-uploading a `.wasm` for a plugin that is running in the background reloads the running instance so it picks up the new binary without a reboot.
- `<id>.wasm` and `<id>.aot` are mutually exclusive: uploading one removes the other.

For normal installs, prefer `tools/upload.py` or the web installer; the raw commands exist for scripting and debugging.

The plugin shop works over the serial console too, without a file transfer. WiFi must be connected:

```text
PLUGIN SHOP_SOURCE                    # show the shop source and its catalog URL
PLUGIN SHOP_SOURCE <https_url>        # use another shop
PLUGIN SHOP_SOURCE default            # back to the default shop
PLUGIN SHOP_LIST                      # load the catalog, list it as JSON
PLUGIN SHOP_INSTALL <id>              # install or update <id> from the shop
```

See [Serial commands](/dev/proto/serial-commands/) for the replies.

## After installing

The plugin appears in the on-device **Plugins** menu and in `PLUGIN LIST`. See [Managing plugins](/power/plugins/manage/) for starting, stopping, and the residency model.
