#!/usr/bin/env python3
"""Keyboard maps of the host layouts: build them from xkb data and check them.

A keyboard map `kbd_<code>.json` sits next to the language file
`lang_<code>.json` of the same code and tells the badge which key and
modifiers type each character under that host layout:

    {"name": "German",
     "source": "xkeyboard-config 2.49, symbols/de(basic)",
     "decimal": ",",
     "keys": {"y": "1d", "Y": "s1d", "@": "a14", "^": "d35", ...}}

Each member of `keys` is one character (one Unicode code point, not a
control character, not the space, the no-break space or the soft hyphen) and
its key: optional flags `s` (Shift), `a` (AltGr, the right Alt key) and `d`
(dead key: the badge types a Space after it, so the character itself comes
out), in that order, then the HID usage of the key as two lowercase hex
digits, one of the character keys of KEY_USAGE. No two characters share a key
and its modifiers. A character missing from `keys` has no key under the
layout. Control characters and the space are typed
the same way on every layout and are never listed. `source` names the data the
map was built from. `decimal`, optional, is the character of the keypad
decimal key, "." without it. The firmware reads a map both ways: the key of a
character when it types into a host, the character of a key when an external
keyboard is connected. It checks the same rules (cdc_keyboard/KeyMap.h)
and refuses a map that breaks one.

The maps of assets/i18n are built from the xkb symbol files of
xkeyboard-config in tools/xkb: the layout's section on top of symbols/pc, the
main key block. Levels 1 and 2 (no modifier, Shift) give every character up to
U+017F and the euro sign; levels 3 and 4 (AltGr, Shift+AltGr) give only ASCII,
the euro sign and the characters LAYOUTS names, the AltGr characters that the
Windows layout of the same name types with the same key as well. LAYOUTS also
names the characters the Windows layout types with another key or not at all;
they are left out, so the badge types them with its Unicode method. Dead keys
are listed only for the characters a Space after them gives: ^ ` ~ and the
acute accent and diaeresis. A character on several keys takes the first of: a
key that is not dead, a key without AltGr, the key the layout's own section
defines over an included one, the lowest level, the first key in KEY_USAGE
order. The decimal key types a comma when the layout's section includes
kpdl(comma), a period otherwise.

Run from the repo root:

    python tools/kbd_maps.py            # rewrites assets/i18n/kbd_<code>.json
    python tools/kbd_maps.py --check    # exit status 1 if a map differs from the xkb data
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
XKB_DIR = Path(__file__).resolve().parent / "xkb"
LANG_DIR = ROOT / "assets" / "i18n"
XKB_RELEASE = "xkeyboard-config 2.49"

# Language code -> xkb symbols file, section of its layout, the non-ASCII
# characters taken from levels 3 and 4, and the characters left out.
LAYOUTS = {
    "de": ("de", "basic", "²³µ", ""),
    "es": ("es", "basic", "", ""),
    "fr": ("fr", "basic", "", "~`"),
    "it": ("it", "basic", "", "~`}"),
    "pl": ("pl", "basic", "ąćęłńóśźżĄĆĘŁŃÓŚŹŻ", "~€"),
}
# Symbols file every layout builds on.
BASE = ("pc", None)
# Include depth of BASE, below every include of a layout section.
BASE_DEPTH = 99

# xkb key name -> HID usage (USB HID Usage Tables, Keyboard page), in the
# order that breaks ties between keys.
KEY_USAGE = {
    "TLDE": 0x35,
    **{f"AE{i:02d}": u for i, u in zip(range(1, 13), [*range(0x1E, 0x28), 0x2D, 0x2E])},
    **{f"AD{i:02d}": u for i, u in zip(range(1, 13),
                                       [0x14, 0x1A, 0x08, 0x15, 0x17, 0x1C, 0x18, 0x0C, 0x12, 0x13, 0x2F, 0x30])},
    **{f"AC{i:02d}": u for i, u in zip(range(1, 12),
                                       [0x04, 0x16, 0x07, 0x09, 0x0A, 0x0B, 0x0D, 0x0E, 0x0F, 0x33, 0x34])},
    "BKSL": 0x31,
    "LSGT": 0x64,
    **{f"AB{i:02d}": u for i, u in zip(range(1, 11),
                                       [0x1D, 0x1B, 0x06, 0x19, 0x05, 0x11, 0x10, 0x36, 0x37, 0x38])},
}

# Dead keys whose character comes out when a Space follows.
DEAD_CHARS = {
    "dead_circumflex": "^",
    "dead_grave": "`",
    "dead_tilde": "~",
    "dead_acute": "´",
    "dead_diaeresis": "¨",
}

# Included symbol files that hold no keys of the main block.
IGNORED_INCLUDES = {"level3", "kpdl", "srvr_ctrl", "keypad"}

# Map file rules, as the firmware checks them (cdc_keyboard/KeyMap.h;
# tools/tests/test_kbd_maps.py checks that both agree).
MAX_MAP_BYTES = 16 * 1024
MAX_MAP_NAME_BYTES = 64
MAX_MAP_KEYS = 256
MAP_USAGES = frozenset(KEY_USAGE.values())
KEY_RE = re.compile(r"(s?)(a?)(d?)([0-9a-f]{2})")
SPACE = 0x20
DEL = 0x7F
NO_BREAK_SPACE = 0x00A0
SOFT_HYPHEN = 0x00AD
SURROGATES = range(0xD800, 0xDFFF + 1)
UNICODE_MAX = 0x10FFFF
EURO = 0x20AC
LAST_LATIN = 0x017F


def map_path(lang_path: Path) -> Path:
    """Keyboard map that belongs to language file `lang_<code>.json`."""
    return lang_path.with_name("kbd_" + lang_path.name[len("lang_"):])


def is_listed_char(cp: int) -> bool:
    """A character a map may list: printable, not the space, the no-break
    space or the soft hyphen, not a control."""
    if cp in (NO_BREAK_SPACE, SOFT_HYPHEN) or cp in SURROGATES:
        return False
    return SPACE < cp < DEL or NO_BREAK_SPACE < cp <= UNICODE_MAX


def encode_key(usage: int, shift: bool, altgr: bool, dead: bool) -> str:
    return f"{'s' if shift else ''}{'a' if altgr else ''}{'d' if dead else ''}{usage:02x}"


def check_map(data: bytes) -> list[str]:
    """Errors of a keyboard map file; empty when the firmware loads it."""
    if len(data) > MAX_MAP_BYTES:
        return [f"larger than {MAX_MAP_BYTES} bytes"]
    try:
        obj = json.loads(data.decode("utf-8"), object_pairs_hook=list)
    except (UnicodeDecodeError, json.JSONDecodeError) as e:
        return [f"not JSON: {e}"]
    if not isinstance(obj, list):
        return ["not a JSON object"]
    top = dict(obj)
    errors = []
    name = top.get("name")
    if not isinstance(name, str) or not name:
        errors.append("name missing")
    elif len(name.encode("utf-8", "surrogatepass")) > MAX_MAP_NAME_BYTES:
        errors.append(f"name longer than {MAX_MAP_NAME_BYTES} bytes")
    decimal = top.get("decimal", ".")
    if not isinstance(decimal, str) or len(decimal) != 1 or not is_listed_char(ord(decimal)):
        errors.append(f"decimal {decimal!r}: not one printable character")
    keys = top.get("keys")
    if not isinstance(keys, list):
        return errors + ["keys missing"]
    if len(keys) > MAX_MAP_KEYS:
        errors.append(f"more than {MAX_MAP_KEYS} keys")
    seen = set()
    used = set()
    for char, value in keys:
        if len(char) != 1 or not is_listed_char(ord(char)):
            errors.append(f"key {char!r}: not one printable character")
        elif char in seen:
            errors.append(f"key {char!r}: listed twice")
        seen.add(char)
        m = KEY_RE.fullmatch(value) if isinstance(value, str) else None
        if not m or int(m.group(4), 16) not in MAP_USAGES:
            errors.append(f"key {char!r}: invalid value {value!r}")
            continue
        key = (m.group(1), m.group(2), m.group(4))
        if key in used:
            errors.append(f"key {char!r}: its key {value!r} is listed twice")
        used.add(key)
    return errors


# --- xkb ----------------------------------------------------------------------

def load_keysyms() -> dict[str, int]:
    """Keysym name -> Unicode code point, from keysymdef.h."""
    syms = {}
    pattern = re.compile(r"#define XK_(\w+)\s+0x[0-9a-fA-F]+\s*/\*\s*\(?U\+([0-9A-F]{4,6})")
    for line in (XKB_DIR / "keysymdef.h").read_text(encoding="utf-8").splitlines():
        m = pattern.match(line)
        if m:
            syms.setdefault(m.group(1), int(m.group(2), 16))
    return syms


def section_text(file: str, section: str | None) -> str:
    """Body of `xkb_symbols "<section>"` of a symbols file; the default section without a name."""
    text = (XKB_DIR / "symbols" / file).read_text(encoding="utf-8")
    text = re.sub(r"//[^\n]*", "", text)
    header = (re.compile(r'default\s+(?:\w+\s+)*?xkb_symbols\s+"\w+"\s*\{') if section is None
              else re.compile(r'xkb_symbols\s+"' + re.escape(section) + r'"\s*\{'))
    m = header.search(text)
    if not m:
        raise ValueError(f"symbols/{file}: section {section or 'default'} not found")
    end = re.compile(r"^\};", re.M).search(text, m.end())
    return text[m.end():end.start()]


def resolve(file: str, section: str | None, depth: int = 0,
            keys: dict[str, list] | None = None) -> tuple[str | None, dict[str, list]]:
    """Group name and key name -> per level (symbol, include depth) of a
    section, its includes applied."""
    name = None
    keys = {} if keys is None else keys
    body = section_text(file, section)
    stmt = re.compile(r'include\s+"(\w+)(?:\((\w+)\))?"|name\[Group1\]\s*=\s*"([^"]*)"'
                      r'|key\s*<(\w+)>\s*\{[^\[]*\[([^\]]*)\]')
    for m in stmt.finditer(body):
        if m.group(1):
            if m.group(1) not in IGNORED_INCLUDES:
                inc_name, _ = resolve(m.group(1), m.group(2), depth + 1, keys)
                name = name or inc_name
        elif m.group(3) is not None:
            name = m.group(3)
        else:
            merge(keys, m.group(4), [s.strip() for s in m.group(5).split(",")], depth)
    return name, keys


def merge(keys: dict[str, list], key: str, levels: list[str], depth: int) -> None:
    """Overrides the levels of `key` that `levels` defines."""
    old = keys.setdefault(key, [])
    for i, sym in enumerate(levels):
        if sym and sym != "NoSymbol":
            old.extend([None] * (i + 1 - len(old)))
            old[i] = (sym, depth)


def char_of(sym: str, syms: dict[str, int]) -> int | None:
    """Code point a keysym types, or None."""
    if sym in DEAD_CHARS:
        return ord(DEAD_CHARS[sym])
    if re.fullmatch(r"U[0-9A-Fa-f]{4,6}", sym):
        return int(sym[1:], 16)
    return syms.get(sym)


def build_map(code: str) -> dict:
    """Keyboard map of language `code` from the xkb data."""
    file, section, altgr_letters, excluded = LAYOUTS[code]
    keys: dict[str, list] = {}
    resolve(*BASE, BASE_DEPTH, keys)
    name, keys = resolve(file, section, 0, keys)
    syms = load_keysyms()
    best: dict[int, tuple] = {}
    for order, (key, usage) in enumerate(KEY_USAGE.items()):
        for level, entry in enumerate(keys.get(key, [])[:4]):
            if entry is None:
                continue
            sym, depth = entry
            cp = char_of(sym, syms)
            if cp is None or not is_listed_char(cp) or chr(cp) in excluded:
                continue
            if not (cp <= LAST_LATIN or cp == EURO):
                continue
            if level >= 2 and not (cp < 0x7F or cp == EURO or chr(cp) in altgr_letters):
                continue
            dead = sym in DEAD_CHARS
            rank = (dead, level >= 2, depth, level, order)
            if cp not in best or rank < best[cp][0]:
                best[cp] = (rank, encode_key(usage, level % 2 == 1, level >= 2, dead))
    comma = re.search(r'include\s+"kpdl\(comma\)"', section_text(file, section))
    return {
        "name": name or code,
        "source": f"{XKB_RELEASE}, symbols/{file}({section}) on symbols/pc",
        "decimal": "," if comma else ".",
        "keys": {chr(cp): best[cp][1] for cp in sorted(best)},
    }


def render(keymap: dict) -> str:
    return json.dumps(keymap, ensure_ascii=False, indent=2) + "\n"


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--check", action="store_true", help="Compare the maps with the xkb data, write nothing")
    args = ap.parse_args(argv)
    failed = False
    for code in LAYOUTS:
        path = LANG_DIR / f"kbd_{code}.json"
        text = render(build_map(code))
        errors = check_map(text.encode("utf-8"))
        if errors:
            print(f"{path.name}: " + "; ".join(errors), file=sys.stderr)
            failed = True
        elif args.check:
            if not path.is_file() or path.read_text(encoding="utf-8") != text:
                print(f"{path.name}: differs from the xkb data", file=sys.stderr)
                failed = True
        else:
            path.write_text(text, encoding="utf-8")
            print(f"Wrote {path}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
