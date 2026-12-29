---
title: File storage & NVS tools
description: The on-device vFAT file explorer (main-menu Files and Expert System Files), the NVS browser/editor, and the default-off USB mass-storage drive - what they let you do, their default status, and the serial equivalents.
sidebar:
  order: 8
---

Three modules expose the badge's internal storage: a file explorer for the vFAT
partition, reachable both as a user-facing **Files** entry in the main menu and
as **System Files** in the Expert menu; a browser for the key-value NVS store;
and a USB mass-storage service that presents the vFAT volume to a connected
computer as a removable drive. The file explorer and NVS browser are enabled by
default; the USB mass-storage service is disabled by default.

## vFAT file explorer (`mod_vfat`)

The vFAT module browses the FAT partition that holds your files alongside the
installed plugins and language overlays. It is enabled by default.

System files (installed plugins and language overlays) live in a `system/`
subfolder at the partition root, keeping them apart from your own files.

### On-device

When `mod_vfat` is enabled the explorer is reachable two ways:

- **Files** in the **main menu** opens the user file area. It browses the
  partition root and **hides** the `system/` folder, so you can manage your own
  files without reaching the plugin and language files.
- **System Files** under the **Expert** menu (**Main menu → Settings → Expert**)
  shows everything, including `system/`. Use it when you need to inspect the
  installed plugin or language files.

Both open at their starting directory so you can navigate directories and view
the files stored there. A directory lists at most 256 entries; when it holds
more, the title shows `(256+)` after the path. The title also shows the free
and total space of the partition; the footer names the keys: **Y** opens,
**3** opens the context menu, **N** goes up one folder. File names are UTF-8 on the partition, so a
name with umlauts reads the same on the badge and on a computer.

### Viewing files

Selecting a text-like file (`.txt`, `.json`, `.csv`, `.log`, `.cfg`, `.ini`,
`.yaml`, `.xml`, `.html`, `.md`, ...) opens it in the scrollable text viewer.
Scroll with **2** / **8** and leave with **N**. The viewer shows at most the
first 2047 characters of a file; a longer file is cut off without a marker.

`.md` and `.markdown` files open rendered, not as raw text. The renderer
supports headings, ordered and unordered lists, inline and fenced code blocks,
block quotes, horizontal rules, **bold** and ~~strikethrough~~ text, and links
shown as underlined text. Italics are shown as plain text (the body font has no
slanted cut).
Headings use the larger bold fonts; the available sizes are assigned to the
heading levels actually present in the document, smallest first, so a document
that uses a single level does not jump to the largest font. Documents are
rendered up to 64 KB; longer files are truncated with an indicator. Unsupported
constructs (for example tables) fall back to plain text.

Markdown task lists are interactive: a line such as `- [ ] item` shows a
checkbox. Select one with **4 / 6** and toggle it with **Y**; the change is
written back to the file. Links and images are selectable the same way: a
`[text](url)` link opens in the browser, and an `![alt](file)` image opens the
referenced local file in the image viewer.

`.png`, `.jpg` and `.jpeg` files open in the image viewer: the picture is
decoded, dithered to black and white and scaled to fit the screen. Press **Y**
to switch between fit-to-screen and actual size; in actual size **2/4/6/8** pan
across the image. **N** returns to the list. Sources up to 512 KB and about one
megapixel are accepted; larger or unreadable files show a message instead.
Baseline and progressive JPEGs are both supported.

### Editing files

**Edit** in the context menu (**3**) opens a text file in the T9 editor. Only
files up to 320 bytes are editable, so the context menu offers **Edit** only for
those; a file that holds a NUL byte, or grew in the meantime, shows "Too large
to edit" and stays as it is. Open larger files in the viewer instead. A save
writes the new text to `<file>.partial` and replaces the file only once that
write has succeeded, so a failed save keeps the previous content.

### Serial shell

The module also registers a `VFAT` serial command. It is AUTH-gated: when secure
serial is enabled you authenticate first. The shell has a working directory and
these sub-commands. A path that starts with `/` starts at the root of the
partition, any other path at the working directory.

| Sub-command | Action |
| --- | --- |
| `LIST` | List the current directory. |
| `PWD` | Print the working directory. |
| `CD <path>` | Change directory (`..` goes up). |
| `GET <file>` | Print a file's contents in full, then `OK <size> <crc32_hex>` over the bytes printed. |
| `PUT <file> <text>` | Write text to a file (`\n`, `\t`, `\\` are unescaped). |
| `RECEIVE <file> <size> <crc32_hex>` | Stream a binary file in, verified by size and CRC32. Refused when the target is a directory or the free space is smaller than `<size>`; an existing file is replaced only by a complete, verified one. |
| `DELETE <file>` | Delete a file. |
| `MKDIR <name>` | Create a directory. |
| `RMDIR <name>` | Remove an empty directory. |
| `FREE` | Show partition usage (total / used / free in KB). |

`RECEIVE` is the binary upload path the host-side tools use to stream files
(plugins, language overlays, backup containers) onto the badge. The companion
[`upload.py`](/power/companion-tools/) drives it for arbitrary files via `--put`.

## USB mass storage (`mod_msc`)

The USB mass-storage module exposes the badge's vFAT volume to a connected
computer as a removable drive, so you can copy files on and off with a normal
file manager. It is **disabled by default**, like the other optional USB
services, and is enabled per device.

### Enabling

Toggle `mod_msc` in **Main menu → Settings → USB → USB Services** or **Main menu →
Settings → Expert → Modules**. Both toggles act at once and ask for no PIN; reaching them
needs an unlocked badge. When enabled, the badge presents the drive to the host;
disabling it removes the drive. The chosen state persists across reboots. A status entry, **USB Storage**, under
**Settings → USB** shows whether the service is active and whether a host is connected.

### Behaviour

- The drive presents **no medium while the badge is locked**. It becomes
  readable and writable after the PIN unlock and is withdrawn again when the
  badge locks, so a locked badge never exposes its storage to the host. This
  holds while [Keep USB unlocked](/guide/lock-and-pin/#keep-usb-unlocked) is
  active too.
- The drive shows your files at the volume root, including the `system/` folder
  (installed plugins and language overlays). Marking that folder hidden and
  read-only for the host is an opt-in security feature, off by default
  (`FEATURE_PLUGIN_SYSTEM_LOCK`); enable it at build time to have a host file
  manager hide and refuse to change system files.
- Plugin data folders (`data/<id>/`) are visible too. Files you copy into one
  count toward that plugin's storage quota; a full folder makes the plugin's
  own writes fail (see [Storage rules](/power/plugins/capabilities/#storage-rules)).
- The volume has one owner at a time. From the host's first read or write until
  the host ejects the drive, the cable is unplugged, the badge locks or
  `mod_msc` is disabled, the host
  owns it and every badge file access fails: plugin file access, the on-device
  **Files** browser and the `VFAT` serial commands. Plugin uploads and the `VFAT`
  write commands report `msc_active`. A file the badge had open when the host
  took the volume cannot be written any more.
- After the host releases the volume, the badge reads it again from flash on its
  next file access, so files copied onto the drive appear in the **Files**
  browser. Unplugging the cable releases the volume once both are true: the
  badge has lost USB power and the USB bus is idle. A short power dip while the
  host keeps the bus running does not release it, and neither does a sleeping
  host that still has USB power, because it may still cache changes. Eject the
  drive before unplugging, so the host writes out its cached changes.
- The badge formats the volume only while it is blank (first start, or after a
  factory reset) and once after an
  [update from 0.9.4](/start/first-flash/#before-an-update-from-094-copy-your-files). If the host leaves a file system the badge cannot read (for
  example exFAT or NTFS), the badge keeps the data and its own storage stays
  unavailable: format the drive as FAT from the host before the badge
  restarts, or run a factory reset.
- Ejecting the drive on the host returns the volume to the badge at once. The
  drive then presents no medium, so the host does not mount it again, until
  the next unlock, enabling `mod_msc` again, or the next connection to a host
  (unplug and plug in again). While the host marks the drive as in use
  (prevent medium removal) it cannot eject it.
- Each time the drive comes back (unlock, enabling `mod_msc`), the badge reports
  a medium change, so the host reads the volume again instead of trusting its
  cache.
- The USB serial console keeps working while the drive is mounted.

The service shares the USB endpoint budget with the other USB interfaces (FIDO2,
USB keyboard, OTP, CCID/GPG). If too many of those are active, enabling
`mod_msc` reports a failure in the Modules list instead of starting; disable
another USB service and try again.

## NVS browser / editor (`mod_nvsedit`)

The NVS module browses the badge's non-volatile key-value store, where modules
keep their settings. It is enabled by default.

### Read-only by default

Whether the module can delete entries depends on a build-time feature flag
(`FEATURE_NVS_EDIT`), which is **off** by default. With the flag off the module
is a read-only **NVS Browser**; deletes are blocked. Only a firmware built with
`FEATURE_NVS_EDIT=1` exposes the writable **NVS Editor** that can delete keys and
namespaces.

### On-device

The entry sits in the **Expert** menu (**Main menu → Settings → Expert**),
labelled "NVS Browser" when read-only or "NVS Editor" when deletes are enabled,
so it is reachable only while the badge is unlocked. Opening it asks for confirmation, then lets you:

- list the NVS namespaces;
- list the keys in a namespace, each shown with its type (`u8`, `i32`, `str`,
  `blob`, and so on);
- open a key to see a preview of its value: integers in decimal (unsigned types
  also in hex), strings and blobs only as their length in bytes. The browser
  never shows the content of a string or blob, so stored secrets such as the
  WiFi password stay off the screen.

A namespace with more than 48 keys shows its first 48; the namespace list shows
at most 32 namespaces.

When the writable editor is built in, the context menu of a namespace or key
offers **Delete** (a whole namespace, or one key). These deletes are
irreversible; the editor warns about this before you enter it. The
`boot_profile` namespace holds the wipe markers and `keystore` the format marker of
the key store; both are never deletable. A factory
reset goes through `TR01 WIPE CONFIRM` or the duress PIN.

:::caution
NVS holds the settings other modules depend on. Deleting keys or namespaces can
reset features or leave a module without its stored state. Only use the writable
editor if you know which key you are removing.
:::

### Serial equivalent

The module registers no serial command. The `NVS` shell group (`LIST`, `READ`,
`DEL`, `CLEAR`) covers the same store and needs an authenticated session; see
[Serial commands](/dev/proto/serial-commands/#nvs-nvs-auth-gated). `NVS READ`
prints full values, strings and blobs included. To wipe the whole badge from the
host instead, re-flash with the NVS partition erased (see the companion
[`flash_firmware.py --erase-nvs`](/power/companion-tools/)): the next boot runs
the full wipe, which also erases keys, plugins and files.
