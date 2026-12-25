#!/usr/bin/env python3
"""Check the UI language files against the firmware's English strings.

Every `lang_<code>.json` of the language directory must be a flat JSON object
of string values without duplicate keys, and each value must:
  - belong to a key the firmware uses (an English `I18nEntry` table in
    `components/`) or that `lang_de.json` carries;
  - hold the same printf conversions, in the same order, and the same leading
    and trailing space as the English text of its key (the German text for a
    key without English text), and no '%' outside of them; "%n" is none;
  - draw on the badge: printable ASCII, a glyph of the CP437 upper half as the
    firmware codec maps it (`kHigh` in components/cdc_core/src/Cp437.cpp), or
    U+2026, which the codec spells as "...". Any other character would be
    dropped by the codec.

A value longer than both its English and its German text is reported as a
warning: the views are laid out for those texts, so a longer one needs a look
at the view that draws it.

`--missing` lists, per file, the keys it lacks compared to lang_de.json and the
English tables, with the English text, for the mechanical sync of new keys.

Run from anywhere:

    python tools/i18n_check.py            # checks, exit status 1 on an error
    python tools/i18n_check.py --missing  # keys to translate per file
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import unicodedata
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LANG_DIR = ROOT / "assets" / "i18n"
SOURCE_DIRS = (ROOT / "components", ROOT / "main")
SOURCE_PATTERNS = ("*.cpp", "*.inc")
CP437_SOURCE = ROOT / "components" / "cdc_core" / "src" / "Cp437.cpp"
REFERENCE_CODE = "de"

CP437_HIGH_COUNT = 128
FIRST_PRINTABLE = 0x20
LAST_PRINTABLE = 0x7E
ELLIPSIS = "…"

TABLE_RE = re.compile(r"I18nEntry\s+\w+\[\]\s*=\s*\{(.*?)\n\};", re.S)
ENTRY_RE = re.compile(r'\{\s*"([^"]+)"\s*,\s*((?:"(?:[^"\\]|\\.)*"\s*|[A-Z_][A-Z0-9_]*\s*)+)\}')
PIECE_RE = re.compile(r'"((?:[^"\\]|\\.)*)"|([A-Z_][A-Z0-9_]*)')
CONVERSION_RE = re.compile(
    r"%(?:%|[-+ #0]*(?:\d+|\*)?(?:\.(?:\d+|\*))?(?:hh|h|ll|l|z|j|t|L)?[diouxXeEfgGcsp])")
HIGH_RE = re.compile(r"kHigh\[\d+\]\s*=\s*\{(.*?)\};", re.S)


def english_strings(source_dirs=SOURCE_DIRS) -> dict[str, str]:
    """Key to English text of every I18nEntry table in the firmware sources.

    An entry whose value contains a macro (the version string `"v" APP_VERSION`)
    is build data, not text to translate, and is left out.
    """
    out: dict[str, str] = {}
    for base in source_dirs:
        for path in sorted(p for pattern in SOURCE_PATTERNS for p in base.rglob(pattern)):
            text = path.read_text(encoding="utf-8", errors="replace")
            for table in TABLE_RE.findall(text):
                for key, value in ENTRY_RE.findall(table):
                    pieces = PIECE_RE.findall(value)
                    if all(macro == "" for _, macro in pieces):
                        out[key] = "".join(lit.encode().decode("unicode_escape") for lit, _ in pieces)
    return out


def renderable_chars(cp437_source: Path = CP437_SOURCE) -> frozenset[str]:
    """Characters a language value may use: printable ASCII, the codec's CP437
    upper half, and the ellipsis."""
    m = HIGH_RE.search(cp437_source.read_text(encoding="utf-8"))
    high = [int(h, 16) for h in re.findall(r"0x([0-9A-Fa-f]{4})", m.group(1))] if m else []
    if len(high) != CP437_HIGH_COUNT:
        raise ValueError(f"kHigh table not found in {cp437_source}")
    ascii_chars = (chr(c) for c in range(FIRST_PRINTABLE, LAST_PRINTABLE + 1))
    return frozenset([*ascii_chars, *map(chr, high), ELLIPSIS])


def load_language(path: Path) -> dict[str, str]:
    """Parse a language file; raises ValueError on a duplicate key, a nested
    value or a non-string value."""
    def pairs(items):
        obj = {}
        for k, v in items:
            if k in obj:
                raise ValueError(f"duplicate key {k}")
            obj[k] = v
        return obj

    data = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=pairs)
    if not isinstance(data, dict):
        raise ValueError("not a JSON object")
    bad = [k for k, v in data.items() if not isinstance(v, str)]
    if bad:
        raise ValueError(f"non-string value for {', '.join(bad)}")
    return data


def conversions(text: str) -> list[str]:
    return CONVERSION_RE.findall(text)


def has_stray_percent(text: str) -> bool:
    """Whether text has a '%' that starts no conversion of CONVERSION_RE."""
    return "%" in CONVERSION_RE.sub("", text)


def edge_spaces(text: str) -> tuple[bool, bool]:
    """Whether text starts and ends with a space; the code joins such values to
    other text without adding one."""
    return text.startswith(" "), text.endswith(" ")


def display_length(text: str) -> int:
    """Characters the badge draws for text (the ellipsis becomes three dots)."""
    return len(text.replace(ELLIPSIS, "..."))


def base_letter(ch: str) -> str:
    """The character without its diacritics, as a hint for an unrenderable one."""
    return "".join(c for c in unicodedata.normalize("NFD", ch) if not unicodedata.combining(c))


def check_language(code: str, values: dict[str, str], english: dict[str, str],
                   reference: dict[str, str], glyphs: frozenset[str]):
    """Return (errors, warnings) for one language file."""
    errors: list[str] = []
    warnings: list[str] = []
    for key, value in values.items():
        source = english.get(key, reference.get(key))
        if source is None:
            errors.append(f"{code}: {key}: key not used by the firmware")
            continue
        if conversions(value) != conversions(source):
            errors.append(f"{code}: {key}: conversions {conversions(value)} differ from "
                          f"{conversions(source)}")
        if has_stray_percent(value):
            errors.append(f"{code}: {key}: '%' without a valid printf conversion (write '%%')")
        if edge_spaces(value) != edge_spaces(source):
            errors.append(f"{code}: {key}: leading or trailing space differs from {source!r}")
        for ch in sorted(set(value) - glyphs):
            hint = base_letter(ch)
            errors.append(f"{code}: {key}: U+{ord(ch):04X} '{ch}' has no glyph"
                          + (f" (write '{hint}')" if hint != ch and hint in glyphs else ""))
        if code != REFERENCE_CODE:
            limit = max(display_length(english.get(key, "")), display_length(reference.get(key, "")))
            if display_length(value) > limit:
                warnings.append(f"{code}: {key}: {display_length(value)} chars, "
                                f"longest reference {limit}: {value}")
    return errors, warnings


def missing_keys(code: str, values: dict[str, str], english: dict[str, str],
                 reference: dict[str, str]) -> list[str]:
    wanted = set(english) | (set(reference) if code != REFERENCE_CODE else set())
    return sorted(wanted - set(values))


def load_languages(lang_dir: Path) -> tuple[dict[str, dict[str, str]], list[str]]:
    """Parse every lang_<code>.json of lang_dir; returns (code to values, errors)."""
    languages: dict[str, dict[str, str]] = {}
    errors: list[str] = []
    for path in sorted(lang_dir.glob("lang_*.json")):
        try:
            languages[path.stem[len("lang_"):]] = load_language(path)
        except ValueError as e:
            errors.append(f"{path.name}: {e}")
    return languages, errors


def check_dir(lang_dir: Path) -> tuple[list[str], list[str]]:
    """Return (errors, warnings) for every language file of lang_dir."""
    english = english_strings()
    glyphs = renderable_chars()
    languages, errors = load_languages(lang_dir)
    reference = languages.get(REFERENCE_CODE, {})
    warnings: list[str] = []
    for code, values in languages.items():
        e, w = check_language(code, values, english, reference, glyphs)
        errors += e
        warnings += w
    return errors, warnings


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--lang-dir", type=Path, default=LANG_DIR,
                    help="Directory with lang_<code>.json files (default: assets/i18n)")
    ap.add_argument("--missing", action="store_true",
                    help="List the keys each file lacks instead of checking")
    args = ap.parse_args(argv)

    if args.missing:
        english = english_strings()
        languages, _ = load_languages(args.lang_dir)
        reference = languages.get(REFERENCE_CODE, {})
        for code, values in languages.items():
            keys = missing_keys(code, values, english, reference)
            print(f"lang_{code}.json: {len(keys)} missing")
            for key in keys:
                print(f"  {key}\t{english.get(key, reference.get(key, ''))}")
        return 0

    errors, warnings = check_dir(args.lang_dir)
    for w in warnings:
        print(f"warning: {w}")
    for e in errors:
        print(f"error: {e}")
    print(f"{len(list(args.lang_dir.glob('lang_*.json')))} files, {len(errors)} errors, {len(warnings)} warnings")
    return 1 if errors else 0

if __name__ == "__main__":
    sys.exit(main())
