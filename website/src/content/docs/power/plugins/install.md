---
title: Installing plugins
description: Install plugins on the CDC Badge via the browser web installer, the tools/upload.py CLI, or the PLUGIN serial commands.
sidebar:
  order: 2
---

Installing a plugin means writing its files to the `plugins` partition. There are three routes: the browser web installer, the `tools/upload.py` command-line tool, and the raw `PLUGIN UPLOAD` serial commands. All three write the same files.

## Files involved

A complete install needs at least the manifest and the binary:

- `<id>.meta`: the JSON manifest (id, version, capabilities, resources).
- `<id>.wasm` (or `<id>.aot`): the WebAssembly binary. Uploading an `.aot` removes any existing `.wasm` for that id, and vice versa.
- `<id>.lang` (optional): a translation overlay for the plugin's UI strings.

The plugin id is taken from the manifest's `id` field: 2 to 32 characters of `a-z`, `0-9` and `_`, starting with a letter. Files whose name is not such an id, or whose manifest names another id, are ignored. `tools/upload.py` and the web installer refuse a manifest with any other id before they send a command.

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

## After installing

The plugin appears in the on-device **Plugins** menu and in `PLUGIN LIST`. See [Managing plugins](/power/plugins/manage/) for starting, stopping, and the residency model.
