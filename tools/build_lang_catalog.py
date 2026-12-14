#!/usr/bin/env python3
"""Publish the UI language files for the web flasher.

Checks every `lang_<code>.json` of the language directory with
`i18n_check.py`, copies the files to `<output-dir>/i18n/` and writes
`<output-dir>/languages.json`, the list the flasher's "Install languages"
section offers:

    {"languages": [{"code": "de", "name": "Deutsch", "file": "i18n/lang_de.json"}, ...]}

`name` is the file's `core.lang_name` endonym, or the code when the file has
none. Nothing is written when a file fails the check.

Run from the repo root:

    python tools/build_lang_catalog.py --lang-dir assets/i18n --output-dir _site/flasher
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import sys
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import i18n_check  # noqa: E402

CATALOG_NAME = "languages.json"
FILES_DIR = "i18n"
# The firmware's language code rule (isValidLanguageCode in components/cdc_ui/src/I18n.cpp).
CODE_RE = re.compile(r"[a-z]{2,8}")


def build_catalog(lang_dir: Path, output_dir: Path) -> dict:
    """Check, copy and list the language files; returns the written catalog."""
    files = sorted(lang_dir.glob("lang_*.json"))
    if not files:
        raise FileNotFoundError(f"no lang_<code>.json files in: {lang_dir}")
    errors, _ = i18n_check.check_dir(lang_dir)
    if errors:
        raise ValueError(f"language files in {lang_dir} fail i18n_check.py:\n  " + "\n  ".join(errors))

    entries = []
    for path in files:
        code = path.stem[len("lang_"):]
        if not CODE_RE.fullmatch(code):
            raise ValueError(f"{path.name}: language code must be 2 to 8 letters a-z")
        name = i18n_check.load_language(path).get("core.lang_name", code)
        entries.append({"code": code, "name": name, "file": f"{FILES_DIR}/{path.name}"})

    (output_dir / FILES_DIR).mkdir(parents=True, exist_ok=True)
    for path in files:
        shutil.copyfile(path, output_dir / FILES_DIR / path.name)
    catalog = {"languages": entries}
    (output_dir / CATALOG_NAME).write_text(
        json.dumps(catalog, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"Wrote {output_dir / CATALOG_NAME}: {', '.join(e['code'] for e in entries)}")
    return catalog


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--lang-dir", type=Path, default=i18n_check.LANG_DIR,
                    help="Directory with lang_<code>.json files (default: assets/i18n)")
    ap.add_argument("--output-dir", type=Path, required=True,
                    help="Flasher directory that receives languages.json and i18n/")
    args = ap.parse_args(argv)
    try:
        build_catalog(args.lang_dir, args.output_dir)
    except (FileNotFoundError, ValueError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
