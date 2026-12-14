"""Host-side tests for tools/i18n_check.py, the check of the UI language files.

Covers:
  - every language file in assets/i18n passes the check
  - a character without a badge glyph, a changed printf conversion and a
    changed edge space each fail the check
  - the glyph set read from the firmware codec is the CP437 upper half plus
    printable ASCII and the ellipsis

Run:  pytest tools/tests/
"""

import importlib.util
import json
import os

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


def test_dropped_edge_space_fails(tmp_path, capsys):
    assert _run_on(tmp_path, {"core.hw_charging_suffix": "(chg)"}) == 1
    assert "space" in capsys.readouterr().out


def test_valid_file_passes(tmp_path):
    assert _run_on(tmp_path, {"core.lang_name": "Français", "core.save": "Enreg."}) == 0


def test_glyph_set_is_cp437():
    glyphs = i18n_check.renderable_chars()
    assert glyphs == ({chr(c) for c in range(0x20, 0x7F)}
                      | {bytes([b]).decode("cp437") for b in range(0x80, 0x100)}
                      | {"…"})
