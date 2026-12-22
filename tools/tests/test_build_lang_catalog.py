"""Host-side tests for tools/build_lang_catalog.py, the language lists of the
web flasher and of the badge's language download.

Covers:
  - every lang_<code>.json of assets/i18n is listed with its endonym, size and
    SHA-256 and copied unchanged next to languages.json, with its keyboard map
    kbd_<code>.json the same way
  - --device writes catalog.json with the files beside it
  - a file that fails the i18n check, an invalid code or a broken keyboard map
    stops the build before anything is written

Run:  pytest tools/tests/
"""

import hashlib
import importlib.util
import json
from pathlib import Path

_TOOLS = Path(__file__).resolve().parent.parent
_spec = importlib.util.spec_from_file_location("build_lang_catalog", _TOOLS / "build_lang_catalog.py")
build_lang_catalog = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(build_lang_catalog)

LANG_DIR = build_lang_catalog.i18n_check.LANG_DIR
map_path = build_lang_catalog.kbd_maps.map_path


def test_repo_catalog_lists_every_language_file(tmp_path):
    assert build_lang_catalog.main(["--output-dir", str(tmp_path)]) == 0

    catalog = json.loads((tmp_path / "languages.json").read_text(encoding="utf-8"))
    sources = sorted(LANG_DIR.glob("lang_*.json"))
    assert [e["code"] for e in catalog["languages"]] == [p.stem[len("lang_"):] for p in sources]
    for entry, source in zip(catalog["languages"], sources):
        assert entry["file"] == f"i18n/{source.name}"
        assert entry["name"] == json.loads(source.read_text(encoding="utf-8"))["core.lang_name"]
        assert (tmp_path / entry["file"]).read_bytes() == source.read_bytes()
        assert entry["size"] == len(source.read_bytes())
        assert entry["sha256"] == hashlib.sha256(source.read_bytes()).hexdigest()
        kbd = map_path(source)
        assert entry["kbd"] == f"i18n/{kbd.name}"
        assert (tmp_path / entry["kbd"]).read_bytes() == kbd.read_bytes()
        assert entry["kbd_size"] == len(kbd.read_bytes())
        assert entry["kbd_sha256"] == hashlib.sha256(kbd.read_bytes()).hexdigest()


def test_language_without_map_has_no_kbd_fields(tmp_path):
    src = tmp_path / "src"
    src.mkdir()
    (src / "lang_de.json").write_bytes((LANG_DIR / "lang_de.json").read_bytes())
    out = tmp_path / "out"
    assert build_lang_catalog.main(["--lang-dir", str(src), "--output-dir", str(out)]) == 0
    entry = json.loads((out / "languages.json").read_text(encoding="utf-8"))["languages"][0]
    assert "kbd" not in entry and "kbd_size" not in entry


def test_broken_map_writes_nothing(tmp_path):
    src = tmp_path / "src"
    src.mkdir()
    (src / "lang_de.json").write_bytes((LANG_DIR / "lang_de.json").read_bytes())
    (src / "kbd_de.json").write_text(json.dumps({"name": "German", "keys": {"a": "04", "b": "0A"}}))
    out = tmp_path / "out"
    assert build_lang_catalog.main(["--lang-dir", str(src), "--output-dir", str(out)]) == 1
    assert not out.exists()


def test_device_catalog_lists_files_beside_it(tmp_path):
    assert build_lang_catalog.main(["--device", "--output-dir", str(tmp_path)]) == 0

    catalog = json.loads((tmp_path / "catalog.json").read_text(encoding="utf-8"))
    sources = sorted(LANG_DIR.glob("lang_*.json"))
    assert [e["code"] for e in catalog["languages"]] == [p.stem[len("lang_"):] for p in sources]
    for entry, source in zip(catalog["languages"], sources):
        data = source.read_bytes()
        assert entry["file"] == source.name
        assert (tmp_path / entry["file"]).read_bytes() == data
        assert entry["size"] == len(data)
        assert entry["sha256"] == hashlib.sha256(data).hexdigest()
    assert not (tmp_path / "languages.json").exists()


def test_file_failing_the_check_writes_nothing(tmp_path):
    src = tmp_path / "src"
    src.mkdir()
    (src / "lang_pl.json").write_text(json.dumps({"core.delete": "Usuń"}, ensure_ascii=False), encoding="utf-8")
    out = tmp_path / "out"
    assert build_lang_catalog.main(["--lang-dir", str(src), "--output-dir", str(out)]) == 1
    assert not out.exists()


def test_invalid_code_writes_nothing(tmp_path):
    src = tmp_path / "src"
    src.mkdir()
    (src / "lang_de-AT.json").write_text(json.dumps({"core.lang_name": "Deutsch"}), encoding="utf-8")
    out = tmp_path / "out"
    assert build_lang_catalog.main(["--lang-dir", str(src), "--output-dir", str(out)]) == 1
    assert not out.exists()
