#!/usr/bin/env python3
"""Publish the badge's language catalog of every release.

The badge's language download reads `i18n/<firmware version>/catalog.json` of
the documentation site (components/plugin_manager/include/plugin_manager/
LanguageCatalog.h). A Pages deployment replaces the whole site, so each one
publishes the catalog of every release tag `vX.Y.Z` whose firmware has the
language download (MARKER in its tree): it extracts the tag's language files
with the tools and sources its checks need, and runs that tag's own
`build_lang_catalog.py --device` into `<output-dir>/X.Y.Z/`.

Needs a clone with the tags and their history. Run from the repo root:

    python tools/publish_lang_catalogs.py --output-dir _site/i18n
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

# File that exists in the tree of every release with the language download.
MARKER = "components/plugin_manager/src/LanguageDownload.cpp"
# Paths of a tag the catalog build reads: the files, the tools, the English tables.
EXTRACT_PATHS = ("assets/i18n", "tools", "components", "main")
RELEASE_TAG_RE = re.compile(r"v(\d+\.\d+\.\d+)")


def release_version(tag: str) -> str | None:
    """Firmware version (APP_VERSION) of release tag `vX.Y.Z`, else None."""
    m = RELEASE_TAG_RE.fullmatch(tag)
    return m.group(1) if m else None


def git(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run(["git", *args], check=True, capture_output=True)


def has_marker(tag: str) -> bool:
    return subprocess.run(["git", "cat-file", "-e", f"{tag}:{MARKER}"], capture_output=True).returncode == 0


def publish_tag(tag: str, version: str, output_dir: Path) -> None:
    """Builds the catalog of `tag` with the tag's own build_lang_catalog.py."""
    with tempfile.TemporaryDirectory() as tmp:
        archive = git("archive", "--format=tar", tag, *EXTRACT_PATHS).stdout
        subprocess.run(["tar", "-x", "-C", tmp], input=archive, check=True)
        subprocess.run([sys.executable, str(Path(tmp) / "tools" / "build_lang_catalog.py"), "--device",
                        "--lang-dir", str(Path(tmp) / "assets" / "i18n"),
                        "--output-dir", str(output_dir / version)], check=True)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--output-dir", type=Path, required=True,
                    help="Site folder that receives one <version>/ folder per release, e.g. _site/i18n")
    args = ap.parse_args(argv)
    published = []
    for tag in git("tag", "--list", "v*").stdout.decode().split():
        version = release_version(tag)
        if version and has_marker(tag):
            publish_tag(tag, version, args.output_dir)
            published.append(version)
    print(f"Language catalogs: {', '.join(published) or 'none'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
