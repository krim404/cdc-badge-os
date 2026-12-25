"""Host-side tests for tools/kbd_maps.py, the keyboard maps of the host layouts.

Covers:
  - every kbd_<code>.json of assets/i18n equals the map built from the
    vendored xkb data (tools/xkb) and passes the firmware's rules
  - the German map has y and z swapped, the AltGr symbols and ^ ` as dead keys,
    and its keypad decimal key types a comma
  - the rules refuse a broken map: size, JSON, name, decimal, characters,
    values, a character listed twice, a key and modifiers listed twice
  - the rules agree with the firmware's (cdc_keyboard/KeyMap.h): size, name, key
    count and the HID usages a map may name

Run:  pytest tools/tests/
"""

import importlib.util
import json
import re
import sys
from pathlib import Path

_TOOLS = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(_TOOLS))
_spec = importlib.util.spec_from_file_location("kbd_maps", _TOOLS / "kbd_maps.py")
kbd_maps = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(kbd_maps)


_KEYBOARD_INCLUDE = _TOOLS.parent / "components" / "cdc_keyboard" / "include" / "cdc_keyboard"


def _cpp_constant(text, name):
    """Value of `name = <integer expression>;` in C++ source, suffixes dropped."""
    expr = re.search(rf"\b{name}\s*=\s*([^;]+);", text).group(1)
    return eval(re.sub(r"(?<=\d)u\b", "", expr), {})


def _map(keys, name="X"):
    return json.dumps({"name": name, "keys": keys}).encode("utf-8")


def test_asset_maps_match_the_xkb_data():
    assert kbd_maps.main(["--check"]) == 0
    for code in kbd_maps.LAYOUTS:
        data = (kbd_maps.LANG_DIR / f"kbd_{code}.json").read_bytes()
        assert kbd_maps.check_map(data) == []
        assert json.loads(data)["source"].startswith(kbd_maps.XKB_RELEASE)


def test_german_map_from_xkb():
    keys = kbd_maps.build_map("de")["keys"]
    assert keys["y"] == "1d" and keys["z"] == "1c"
    assert keys["@"] == "a14" and keys["€"] == "a08" and keys["|"] == "a64"
    assert keys["^"] == "d35" and keys["`"] == "sd2e" and keys["´"] == "d2e"
    assert keys["ä"] == "34" and keys["ß"] == "2d"
    assert keys["²"] == "a1f" and keys["³"] == "a20" and keys["µ"] == "a10"
    assert kbd_maps.build_map("de")["decimal"] == ","
    assert kbd_maps.build_map("fr")["decimal"] == "."


def test_map_path_sits_next_to_the_language_file():
    assert kbd_maps.map_path(Path("a/lang_fr.json")) == Path("a/kbd_fr.json")


def test_rules_refuse_broken_maps():
    assert kbd_maps.check_map(_map({"a": "04", "A": "s04", "^": "sad35"})) == []
    assert kbd_maps.check_map(b" " * (kbd_maps.MAX_MAP_BYTES + 1))
    assert kbd_maps.check_map(b"{")
    assert kbd_maps.check_map(b"[]")
    assert kbd_maps.check_map(_map({"a": "04"}, name=""))
    assert kbd_maps.check_map(_map({"a": "04"}, name="x" * kbd_maps.MAX_MAP_NAME_BYTES)) == []
    assert kbd_maps.check_map(_map({"a": "04"}, name="x" * (kbd_maps.MAX_MAP_NAME_BYTES + 1)))
    assert kbd_maps.check_map(json.dumps({"name": "X"}).encode())
    for key, value in [("ab", "04"), (" ", "2c"), ("\x07", "04"), ("a", "0A"), ("a", "03"),
                       ("a", "66"), ("a", "as04"), ("a", 4)]:
        assert kbd_maps.check_map(_map({key: value})), (key, value)
    assert kbd_maps.check_map(b'{"name":"X","keys":{"a":"04","a":"05"}}')
    assert kbd_maps.check_map(b'{"name":"X","decimal":",","keys":{}}') == []
    for decimal in ["", ",.", " ", 4]:
        assert kbd_maps.check_map(json.dumps({"name": "X", "decimal": decimal, "keys": {}}).encode()), decimal
    many = {chr(0x100 + i): "04" for i in range(kbd_maps.MAX_MAP_KEYS + 1)}
    assert kbd_maps.check_map(_map(many))


def test_rules_agree_with_the_firmware():
    key_map = (_KEYBOARD_INCLUDE / "KeyMap.h").read_text(encoding="utf-8")
    layout = (_KEYBOARD_INCLUDE / "KeyboardLayout.h").read_text(encoding="utf-8")
    key_codes = {name: int(value, 16) for name, value in
                 re.findall(r"constexpr uint8_t (KEY_\w+) = (0x[0-9A-Fa-f]+);", layout)}
    ranges = re.search(r"kMapUsages\[\] = \{(.*?)\n\};", key_map, re.S).group(1)
    usages = set()
    for first, last in re.findall(r"\{KeyCode::(\w+), KeyCode::(\w+)\}", ranges):
        usages.update(range(key_codes[first], key_codes[last] + 1))
    assert usages == kbd_maps.MAP_USAGES
    assert _cpp_constant(key_map, "kMaxKeyMapBytes") == kbd_maps.MAX_MAP_BYTES
    assert _cpp_constant(key_map, "kMaxKeyMapNameBytes") == kbd_maps.MAX_MAP_NAME_BYTES
    assert _cpp_constant(key_map, "kMaxKeyMapKeys") == kbd_maps.MAX_MAP_KEYS


def test_rules_refuse_shared_keys_and_unlisted_characters():
    assert kbd_maps.check_map(_map({"a": "04", "b": "04"}))
    assert kbd_maps.check_map(_map({"a": "d04", "b": "04"}))
    assert kbd_maps.check_map(_map({"a": "04", "b": "s04", "c": "a04", "d": "sa04"})) == []
    for char in ["\u00a0", "\u00ad"]:
        assert kbd_maps.check_map(_map({char: "04"})), char
    for usage in [0x28, 0x2C, 0x32, 0x39, 0x3A, 0x4F, 0x58, 0x65]:
        assert kbd_maps.check_map(_map({"a": f"{usage:02x}"})), hex(usage)
