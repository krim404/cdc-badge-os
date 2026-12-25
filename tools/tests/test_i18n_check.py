"""Host-side tests for tools/i18n_check.py, the check of the UI language files.

Covers:
  - every language file in assets/i18n passes the check
  - a character without a badge glyph, a changed printf conversion, a
    '%' outside a conversion and a changed edge space each fail the check
  - every entry of the firmware's list of security texts (SecurityTexts.h)
    names an English string, and the compiled-in German file has all of them
  - the glyph set read from the firmware codec is the CP437 upper half plus
    printable ASCII and the ellipsis

Run:  pytest tools/tests/
"""

import importlib.util
import json
import os
import re

_TOOLS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
_spec = importlib.util.spec_from_file_location("i18n_check", os.path.join(_TOOLS, "i18n_check.py"))
i18n_check = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(i18n_check)


def _run_on(tmp_path, values, code="xx"):
    (tmp_path / f"lang_{code}.json").write_text(json.dumps(values, ensure_ascii=False), encoding="utf-8")
    return i18n_check.main(["--lang-dir", str(tmp_path)])


def test_repo_language_files_pass(capsys):
    assert i18n_check.main([]) == 0, capsys.readouterr().out


def test_character_without_glyph_fails(tmp_path, capsys):
    assert _run_on(tmp_path, {"core.delete": "Usuń"}, code="pl") == 1
    assert "U+0144" in capsys.readouterr().out


def test_changed_conversion_fails(tmp_path, capsys):
    assert _run_on(tmp_path, {"mod_piv.touch_key": "Cle %s ?"}) == 1
    assert "conversions" in capsys.readouterr().out


def test_percent_outside_a_conversion_fails(tmp_path, capsys):
    for value in ("Tag %u%n", "Tag %u %.n", "Tag %u%5-x", "Tag %u% %%n", "Tag %u %"):
        assert _run_on(tmp_path, {"core.a11y_day": value}) == 1, value
        assert "'%' without" in capsys.readouterr().out


def test_dropped_edge_space_fails(tmp_path, capsys):
    assert _run_on(tmp_path, {"core.hw_charging_suffix": "(chg)"}) == 1
    assert "space" in capsys.readouterr().out


def test_valid_file_passes(tmp_path):
    assert _run_on(tmp_path, {"core.lang_name": "Français", "core.save": "Enreg."}) == 0


def test_security_texts_exist_in_english_and_german():
    header = (i18n_check.ROOT / "components" / "cdc_ui" / "src" / "SecurityTexts.h").read_text(encoding="utf-8")
    table = re.search(r"SECURITY_TEXT_KEYS\[\] = \{(.*?)\n\};", header, re.S).group(1)
    entries = re.findall(r'"([^"]+)"', table)
    english = i18n_check.english_strings()
    german = i18n_check.load_language(i18n_check.LANG_DIR / "lang_de.json")
    assert entries
    for entry in entries:
        keys = [k for k in english if (k.startswith(entry) if entry[-1] in "._" else k == entry)]
        assert keys, f"{entry} names no string"
        assert not [k for k in keys if k not in german], entry


def test_glyph_set_is_cp437():
    glyphs = i18n_check.renderable_chars()
    assert glyphs == ({chr(c) for c in range(0x20, 0x7F)}
                      | {bytes([b]).decode("cp437") for b in range(0x80, 0x100)}
                      | {"…"})
