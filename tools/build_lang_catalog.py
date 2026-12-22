#!/usr/bin/env python3
"""Publish the UI language files for the web flasher and for the badge.

Checks every `lang_<code>.json` of the language directory with
`i18n_check.py`, copies the files and writes their list:

  - web flasher (default): files to `<output-dir>/i18n/`, list
    `<output-dir>/languages.json`, which the flasher's "Install languages"
    section offers;
  - badge (`--device`): files and list `catalog.json` side by side in
    `<output-dir>`, the folder `i18n/<firmware version>/` of the site that the
    badge's language download reads (components/plugin_manager/include/
    plugin_manager/LanguageCatalog.h).

    {"languages": [{"code": "de", "name": "Deutsch", "file": "i18n/lang_de.json",
                    "size": 41234, "sha256": "<64 hex digits>",
                    "kbd": "i18n/kbd_de.json", "kbd_size": 2345,
                    "kbd_sha256": "<64 hex digits>"}, ...]}

`name` is the file's `core.lang_name` endonym, or the code when the file has
none; `file` is the path relative to the list; `size` and `sha256` (lowercase
hex) describe the file's bytes. `kbd`, `kbd_size` and `kbd_sha256` describe
the language's keyboard map `kbd_<code>.json` (kbd_maps.py) the same way and
are present only when the map exists. Nothing is written when a file fails
its check.

Run from the repo root:

    python tools/build_lang_catalog.py --lang-dir assets/i18n --output-dir _site/flasher
    python tools/build_lang_catalog.py --device --output-dir _site/i18n/0.9.2
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import sys
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import i18n_check  # noqa: E402
import kbd_maps  # noqa: E402

CATALOG_NAME = "languages.json"
FILES_DIR = "i18n"
DEVICE_CATALOG_NAME = "catalog.json"
# The firmware's language code rule (isValidLanguageCode in components/cdc_ui/src/I18n.cpp).
CODE_RE = re.compile(r"[a-z]{2,8}")
# Catalog keys of the language file and of the keyboard map (LanguageCatalog.h).
FILE_KEYS = ("file", "size", "sha256")
KBD_KEYS = ("kbd", "kbd_size", "kbd_sha256")


def file_fields(path: Path, files_dir: str | None, keys: tuple[str, str, str]) -> dict:
    """Catalog fields of one file under `keys` (path, size, SHA-256)."""
    data = path.read_bytes()
    path_key, size_key, sha_key = keys
    return {
        path_key: f"{files_dir}/{path.name}" if files_dir else path.name,
        size_key: len(data),
        sha_key: hashlib.sha256(data).hexdigest(),
    }


def build_catalog(lang_dir: Path, output_dir: Path, device: bool = False) -> dict:
    """Check, copy and list the language files; returns the written catalog.

    `device` writes the badge layout: the files next to catalog.json."""
    catalog_name, files_dir = (DEVICE_CATALOG_NAME, None) if device else (CATALOG_NAME, FILES_DIR)
    files = sorted(lang_dir.glob("lang_*.json"))
    if not files:
        raise FileNotFoundError(f"no lang_<code>.json files in: {lang_dir}")
    errors, _ = i18n_check.check_dir(lang_dir)
    if errors:
        raise ValueError(f"language files in {lang_dir} fail i18n_check.py:\n  " + "\n  ".join(errors))

    entries = []
    copies = []
    for path in files:
        code = path.stem[len("lang_"):]
        if not CODE_RE.fullmatch(code):
            raise ValueError(f"{path.name}: language code must be 2 to 8 letters a-z")
        name = i18n_check.load_language(path).get("core.lang_name", code)
        entry = {"code": code, "name": name, **file_fields(path, files_dir, FILE_KEYS)}
        copies.append(path)
        kbd = kbd_maps.map_path(path)
        if kbd.is_file():
            errors = kbd_maps.check_map(kbd.read_bytes())
            if errors:
                raise ValueError(f"{kbd.name}: " + "; ".join(errors))
            entry.update(file_fields(kbd, files_dir, KBD_KEYS))
            copies.append(kbd)
        entries.append(entry)

    target_dir = output_dir / files_dir if files_dir else output_dir
    target_dir.mkdir(parents=True, exist_ok=True)
    for path in copies:
        shutil.copyfile(path, target_dir / path.name)
    catalog = {"languages": entries}
    (output_dir / catalog_name).write_text(
        json.dumps(catalog, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"Wrote {output_dir / catalog_name}: {', '.join(e['code'] for e in entries)}")
    return catalog


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--lang-dir", type=Path, default=i18n_check.LANG_DIR,
                    help="Directory with lang_<code>.json files (default: assets/i18n)")
    ap.add_argument("--output-dir", type=Path, required=True,
                    help="Flasher directory that receives languages.json and i18n/, "
                         "or with --device the folder that receives catalog.json and the files")
    ap.add_argument("--device", action="store_true",
                    help="Write the badge's language catalog (catalog.json) instead of the flasher list")
    args = ap.parse_args(argv)
    try:
        build_catalog(args.lang_dir, args.output_dir, args.device)
    except (FileNotFoundError, ValueError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
