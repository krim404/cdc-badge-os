---
title: Languages
description: How the CDC Badge OS language system works - the built-in English fallback, the built-in German translation, lang_<code>.json overlay files on the plugins FAT (French, Italian, Spanish and Polish ship as such files), the characters the display can draw, the on-device picker, and how to add, check and sync a language.
sidebar:
  order: 7
---

The badge UI is English by default and can be switched to German or to any
language for which an overlay file is present. English and German are built
into the firmware; every other language is a separate file you can add or
remove without rebuilding. The repository ships French (`lang_fr.json`),
Italian (`lang_it.json`), Spanish (`lang_es.json`) and Polish (`lang_pl.json`)
as such files; the web flasher's **Install languages** section writes them to
the badge after its first boot (see
[Installing the shipped languages](#installing-the-shipped-languages)).

## How it works

Every user-facing string is looked up by a key such as `core.language`. The
lookup has three layers:

1. **Built-in English fallback.** The English text for every key is compiled
   into the firmware. Core strings live in one table; each module registers its
   own English table. English is always available and is the fallback whenever a
   translation is missing.
2. **Overlay files.** Each non-English language is a single flat JSON file named
   `lang_<code>.json` (for example `lang_de.json`), where `<code>` is the
   lower-case language code of 2 to 8 letters `a` to `z`. Files with any other
   code are ignored. It is a flat object of `"<key>": "<value>"` pairs. A file
   that nests objects or arrays more than 8 levels deep is rejected.
3. **Built-in translations.** `assets/i18n/lang_de.json` is also compiled into
   the firmware.

When a non-English language is active, a string (except the
texts of security prompts, see below) is taken from the overlay if the
overlay has that key, then from the built-in translation of that same language,
and otherwise from the built-in English text. Only German has a built-in
translation, so a key missing from a French, Italian, Spanish, Polish or any
other overlay is shown in English, never in German. For German, an overlay that
predates a firmware update, or that you edited, keeps its own texts and every
key it lacks comes from the firmware's German table, so the UI never mixes
German and English. The badge changes or deletes an overlay file only through
the language download, which keeps one downloaded file (see
[Downloading languages on the badge](#downloading-languages-on-the-badge)).

The texts of security prompts never come from an overlay, since anyone who can
write to the badge's USB drive could change what you confirm. The badge ignores
these keys in `lang_<code>.json` and uses its built-in text: German when the UI is
German, English in every other language. So with Spanish, French, Italian or
Polish, prompts such as the PIN entry are in English on purpose
([ADR-0033](/dev/adr/0033-security-texts-from-firmware/) has the reasons). This covers the FIDO2 prompts, Bluetooth
pairing and the consent to a transfer, the plugin permission page with the names
of the permissions, SSH login and the 2FA prompts of plugins, the smart card touch
prompts, the PIN screens and the confirmations of a reset, a wipe, the bootloader
and ship mode. The list is `SECURITY_TEXT_KEYS` in
`components/cdc_ui/src/SecurityTexts.h`. The shipped files still carry these keys.

Every value is shown as plain text. A few values carry printf conversions
(`%s`, `%d`, `%u`, `%02X`) where the badge inserts a name or a number; a
translation must keep exactly the conversions of the English text, in the same
order. The badge ignores a value whose conversions differ or that has a `%`
outside of them (a percent sign is written `%%`) and shows the English text;
it checks the text after the conversion to CP437. Values with a leading or trailing space (such as `" (chg)"`) are joined
to other text and must keep that space.

### Characters

The display font is code page 437 (see
[ADR-0010](/dev/adr/0010-cp437-display-pipeline/)). A value may use printable
ASCII and the characters of the CP437 upper half; the loader converts the UTF-8
file to CP437 and drops any other character. What that means per language:

| Language | Available | Not available, written as |
| --- | --- | --- |
| German | `ä ö ü Ä Ö Ü ß` | none missing |
| French | `é è ê ë à â ç î ï ô û ù ü ÿ É Ç « »` | other accented capitals without accent (`A`, `E`, `O` ...), `œ` as `oe` |
| Italian | `à è é ì ò ù` | `È` as `E'`, other accented capitals without accent |
| Spanish | `á é í ó ú ñ ü É Ñ ¿ ¡` | `Á Í Ó Ú` without accent |
| Polish | `ó` | `ą ć ę ł ń ś ź ż` as `a c e l n s z z`, capitals likewise, `Ó` as `O` |

The font has exactly 256 glyphs, one per CP437 byte, and the whole text pipeline
(language files, plugin output, T9 input, file names) uses these bytes, so it
cannot gain Polish letters without replacing glyphs other text depends on. The
shipped `lang_pl.json` is therefore written in this transliteration; it is
exactly what the badge shows, whichever way the file gets onto the badge.
Typographic quotes are not available either; use `'` and `"`.

### Where the files live

Overlay files are stored on the `plugins` FAT partition under `/vfat/system/i18n/`.
The active language's file is parsed into PSRAM at load time. The badge lists at
most 16 language files and 16 keyboard maps of the directory, refuses a language
file with more than 4096 keys and shows the bare code for a language whose
`core.lang_name` is longer than 62 bytes in the file. Accented letters
in the file are written as real UTF-8 (for example `ä ö ü ß` or `é ç`); the
loader converts them to the badge's internal CP437 encoding while parsing.

:::note
The same `plugins` partition holds installed plugins. Both live under the
`system/` subfolder: language files in `system/i18n/` and plugins as
`system/<id>.wasm`, so they do not interfere with each other.
:::

## The on-device picker

Open **Main menu → Settings → Language**. The picker is built dynamically:

- the first entry is always **English** (built in);
- after it comes one entry per built-in translation and per `lang_<code>.json`
  file found in `/vfat/system/i18n/`.

Each overlay entry is labelled with that file's own display name, read from its
`core.lang_name` value (the endonym). For example `lang_de.json` sets
`"core.lang_name": "Deutsch"`, so it appears as "Deutsch" in the list. If a file
has no `core.lang_name`, its language code is shown instead. A built-in language
without an overlay file takes the name from its built-in file.

Selecting a language applies it immediately, persists the choice, and reloads
the language overlay for plugins too. Every change of the active translations,
including a reload of the overlay files, closes all views above the main menu.
With no overlay files present, English and German are listed. The languages
after English are sorted by code; with the shipped files the list reads
English, Deutsch, Español, Français, Italiano, Polski.

## Installing the shipped languages

**Install firmware** in the web flasher writes no language files. After a first
boot with the full wipe, run **Install languages**: Install firmware, first boot
(wait for the wipe, set the PIN), Install languages. An upgrade without the wipe
keeps the languages the badge had. To add the shipped files to such a badge
without touching anything else, use **Install languages** in the web flasher:

1. Start the badge normally (not in bootloader mode) and connect it over USB.
2. Tick the languages, type the badge PIN and press **Install selected
   languages**; pick the badge's port in the browser dialog.
3. Pick the language on the badge under **Settings → Language**.

The page sends the PIN with `AUTH`, then writes each selected file and its
keyboard map (see [Keyboard maps](#keyboard-maps)) to
`system/i18n/` with the commands `upload.py --lang-overlay` uses (`VFAT CD /`,
`VFAT MKDIR system`, `VFAT MKDIR system/i18n`, `VFAT RECEIVE`) and reloads the
languages with `LANG RELOAD`; it sends no other command. A file of the same
name on the badge is replaced, including a German overlay you edited. The PIN is
neither stored nor logged and the field is cleared after each attempt. While a
confirmation is open on the badge the reload waits for it to close (`OK
deferred`). The list on the page comes from `languages.json`, which the pages
pipeline generates from `assets/i18n` of the release. Before anything is sent
to the badge, the page checks every downloaded language file and keyboard map
against the size and SHA-256 that `languages.json` lists and stops on a
mismatch without writing a file. The page reports a wrong PIN, a badge that
refuses PIN entry (PIN lockout or remote PIN entry blocked), a mounted USB
drive, a full partition, firmware without the `VFAT` or `LANG` command, and a
badge that does not answer (still in bootloader mode, wrong port, port in use).

## Downloading languages on the badge

**Settings → Language → Download languages** (or <kbd>3</kbd> in the language
list, also in the setup after the first PIN) installs a language over WiFi
without a computer; `LANG CATALOG` and `LANG DOWNLOAD <code>` do the same over
the serial shell (see [Serial commands](/dev/proto/serial-commands/)).

Language files belong to one firmware version, since its string keys change
between versions. The default catalog of a badge is therefore
`https://krim404.github.io/cdc-badge-os/i18n/<firmware version>/catalog.json`
(base `FEATURE_LANG_CATALOG_URL`). Each release publishes it with the
`lang_<code>.json` files of its `assets/i18n`, German included (a downloaded
German file is used like any German overlay). A build without a release
(a development version) has no published catalog; point it at another source.

The source can be any `https://` base URL, set under **Source** in the list or
with `LANG SOURCE <url>` (`LANG SOURCE default` returns to the default). It is
stored in NVS `lang_dl`/`source` only while it differs from the default.

The catalog is a JSON object:

```json
{"languages": [{"code": "fr", "name": "Français", "file": "lang_fr.json",
                "size": 41234, "sha256": "<64 hex digits>",
                "kbd": "kbd_fr.json", "kbd_size": 1780, "kbd_sha256": "<64 hex digits>"}]}
```

`code` is the language code (not `en`), `name` the language's own name, `file`
the file's URL or path relative to the catalog (`https` only, no `..`), `size`
its bytes (at most 1 MiB) and `sha256` its digest. `kbd`, `kbd_size` and
`kbd_sha256` describe the language's keyboard map the same way (at most
16 KiB); they are optional, and a catalog without them installs the language
alone. Entries that break a rule are skipped; a broken map entry is dropped
and the language stays. `tools/build_lang_catalog.py --device` writes it.

Picking a language downloads its file over HTTPS (server certificate checked
against the badge's trust store), checks size and SHA-256 against the catalog,
stores it as `lang_<code>.json`, does the same for its keyboard map
(`kbd_<code>.json`) and switches to it. The badge then shows the main menu in
the new language with a toast that names it (`Installed: Italiano`). A file the badge has with the
catalog's size and digest, or a built-in one without a file, is not
downloaded again. The badge keeps one downloaded language: NVS
`lang_dl`/`file` names the language the download wrote, and switching to
another language from the catalog removes that language file and its keyboard
map. Files written over USB stay.

**Download more** in the keyboard layout list opens the same catalog but only
installs: the language and its map are stored, the UI language stays, and the
new map appears in the layout list. A layout setting fixed to that map, which
used US while the map was missing, uses it at once; **Automatic** keeps
following the UI language. Such an install neither removes nor records a
download.

## Keyboard maps

When the badge types into a computer (password and 2FA auto-type,
[speech output](/power/accessibility/) over the keyboard), it sends key positions, and the computer applies its own
keyboard layout. A keyboard map `kbd_<code>.json` next to `lang_<code>.json`
tells the badge which key and modifiers give each character under the layout of
that language. An external keyboard connected to the badge is read with the
same maps the other way round: the character of a pressed key. US QWERTY is
built in and needs no map; the German map (`assets/i18n/kbd_de.json`) is also
compiled into the firmware. The repository ships maps for de, es, fr, it and
pl. The layout settings are described under
[Auto-type](/guide/auto-type/#keyboard-layout) and
[Bluetooth](/guide/bluetooth/#keyboard-layouts).

```json
{"name": "German", "source": "xkeyboard-config 2.49, symbols/de(basic) on symbols/pc",
 "decimal": ",", "keys": {"y": "1d", "Y": "s1d", "@": "a14", "^": "d35"}}
```

- `name` is the layout's name, shown in the layout list when the badge has no
  language of the map's code; otherwise the list shows the language's name.
- `source` names the data the map was built from.
- `decimal`, optional, is the character of the keypad decimal key of an
  external keyboard, `.` without it.
- Each member of `keys` is one character and its key: the optional flags `s`
  (Shift), `a` (AltGr, the right Alt key) and `d` (dead key: the badge types a
  Space after it, so the character itself comes out), in this order, then the
  HID usage of the key as two lowercase hex digits. The key is one of the
  character keys of the main block: `04` to `27` (letters and digits), `2d` to
  `31`, `33` to `38` (the symbol keys) and `64` (the ISO key next to the left
  Shift). Enter, Escape, Backspace, Tab, Space, the function, navigation and
  keypad keys are never part of a map.
- No two characters share a key with the same modifiers, so a key of an
  external keyboard reads back as exactly one character.
- Control characters (Tab, Enter, Backspace, Escape) and the space are typed
  the same way on every layout and are not listed. The no-break space and the
  soft hyphen are not listed either. Every other character the map does not
  list has no key: the badge types it with its Unicode method, or cannot type
  it.

The badge refuses a whole map, with a log line, when the file is larger than
16 KiB, is not such an object, lacks `name` or has one over 64 bytes, has a `decimal` that is not
exactly one such character, lists a key that is not exactly
one such character, has a value that breaks the rules above, lists a character
twice, lists a key with the same modifiers twice or lists more than 256
characters. Without a valid file it uses the compiled-in map of the language,
if there is one. `tools/kbd_maps.py` checks the same rules, and
`tools/tests/test_kbd_maps.py` checks that its limits and keys match the
firmware's (`components/cdc_keyboard/include/cdc_keyboard/KeyMap.h`).

The shipped maps are built by `tools/kbd_maps.py` from the xkb symbol files of
xkeyboard-config (vendored in `tools/xkb`, the Linux keyboard layouts):

- Levels 1 and 2 (no modifier, Shift) give every character up to U+017F and
  the euro sign.
- Levels 3 and 4 (AltGr, Shift+AltGr) give only ASCII, the euro sign and, for
  German, `²`, `³` and `µ`, for Polish, the Polish letters.
- The keypad decimal key is a comma when the layout includes `kpdl(comma)`
  (German, Polish), a period otherwise.
- Dead keys are listed only for `^`, `` ` ``, `~`, `´` and `¨`.
- A few characters that the Windows layout of the same name puts on another
  key or does not have are left out (French `~` and `` ` ``, Italian `~`,
  `` ` `` and `}`, Polish `~` and `€`), so the badge types them with the
  Unicode method instead.

The Polish map is the Polish (programmers) layout: US QWERTY plus the Polish
letters on AltGr. `python tools/kbd_maps.py` rewrites the maps,
`python tools/kbd_maps.py --check` fails when a map differs from the xkb data,
and `tools/tests/test_kbd_maps.py` runs that check.

## Adding a language

Because the picker scans the directory, adding a language is just dropping a new
file:

1. Create `lang_<code>.json` as a flat `{ "<key>": "<value>", ... }` object.
2. Include `core.lang_name` set to the language's own display name, for example
   `"core.lang_name": "Français"`. Without it the picker shows the bare code.
3. Translate the keys you want. Any key you omit falls back to English. Keep
   each text about as short as the English or German one: a line of the
   296 px display holds 48 characters, and menus, headers and footer hints are
   laid out for those texts.
4. Check the file (see below).
5. Place the file in `/vfat/system/i18n/` on the badge.

You can write the file onto the badge over the serial console with the upload
tool (`upload.py --lang-overlay`, which also writes the `kbd_<code>.json`
beside it), see [Companion tools](/power/companion-tools/). For a keyboard map
of the language, add the layout to `LAYOUTS` in `tools/kbd_maps.py` and run it.

### Checking and syncing the files

`tools/i18n_check.py` checks every `lang_<code>.json` in `assets/i18n` (or
`--lang-dir <dir>`) against the English tables in the firmware sources and
fails on:

- a key the firmware does not use (neither in an English table nor in
  `lang_de.json`), a duplicate key or a value that is not a string;
- printf conversions or a leading or trailing space that differ from the English
  text, or a `%` that belongs to no conversion;
- a character the badge cannot draw (it names the character and, for an
  accented letter, the base letter to write instead).

A text longer than both its English and German text is reported as a warning.
The host tool tests (`pytest tools/tests`) run the check.

`python tools/i18n_check.py --missing` lists, per file, the keys it lacks
compared to `lang_de.json` and the English tables, with the English text. After
new UI strings land in the firmware, translate exactly the keys it lists.

To build a language into the firmware, add its file and its keyboard map to
`assets/i18n`, list both under `EMBED_TXTFILES` in
`components/cdc_ui/CMakeLists.txt` and under `board_build.embed_txtfiles` in
`platformio.ini`, and add the language to `BUILTIN_LANGUAGES` in
`components/cdc_ui/src/BuiltinLanguages.h`, with `nullptr` for a language
without a keyboard map.
