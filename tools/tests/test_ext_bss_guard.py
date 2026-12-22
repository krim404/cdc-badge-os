"""Host-side tests for tools/pio_ext_bss_guard.py, the check that no object
file holds an initializer in .ext_ram.bss (zero-filled PSRAM, never loaded).

Covers:
  - an all-zero .ext_ram.bss section passes
  - a byte other than zero in it is reported (a member default that is not zero)
  - a relocation against it is reported (the vtable pointer of a
    constant-initialized object)
  - other sections and files that are not ELF32 are ignored

Run:  pytest tools/tests/
"""

import importlib.util
import struct
from pathlib import Path

_TOOLS = Path(__file__).resolve().parent.parent
_spec = importlib.util.spec_from_file_location("pio_ext_bss_guard", _TOOLS / "pio_ext_bss_guard.py")
guard = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(guard)

_EHDR_SIZE = 52
_SHDR_SIZE = 40


def _elf(sections):
    """Minimal little-endian ELF32 relocatable file with \\p sections, a list of (name, type, bytes)."""
    names = b"\0" + b"".join(n.encode() + b"\0" for n, _, _ in sections) + b".shstrtab\0"
    body = b"".join(data for _, _, data in sections) + names
    shoff = _EHDR_SIZE + len(body)
    headers = [struct.pack("<10I", *[0] * 10)]
    name_at, data_at = 1, _EHDR_SIZE
    for name, kind, data in sections:
        headers.append(struct.pack("<10I", name_at, kind, 0, 0, data_at, len(data), 0, 0, 4, 0))
        name_at += len(name) + 1
        data_at += len(data)
    headers.append(struct.pack("<10I", name_at, 3, 0, 0, data_at, len(names), 0, 0, 1, 0))
    ident = b"\x7fELF" + bytes([1, 1, 1]) + bytes(9)
    ehdr = ident + struct.pack("<HHIIIIIHHHHHH", 1, 94, 1, 0, 0, shoff, 0, _EHDR_SIZE, 0, 0,
                               _SHDR_SIZE, len(headers), len(headers) - 1)
    return ehdr + body + b"".join(headers)


def test_zero_section_passes():
    assert guard.initialized_ext_bss(_elf([(".ext_ram.bss.0", 1, bytes(16))])) == []


def test_non_zero_byte_is_reported():
    data = _elf([(".ext_ram.bss.3", 1, bytes(12) + b"\x01\0\0\0")])
    assert guard.initialized_ext_bss(data) == [".ext_ram.bss.3"]


def test_relocation_is_reported():
    data = _elf([(".ext_ram.bss.0", 1, bytes(8)), (".rela.ext_ram.bss.0", 4, bytes(12))])
    assert guard.initialized_ext_bss(data) == [".rela.ext_ram.bss.0"]


def test_other_sections_and_files_are_ignored(tmp_path):
    assert guard.initialized_ext_bss(_elf([(".data", 1, b"\x01"), (".rela.text", 4, bytes(12))])) == []
    assert guard.initialized_ext_bss(b"not an object") == []
    (tmp_path / "a.o").write_bytes(_elf([(".ext_ram.bss.1", 1, b"\x02")]))
    (tmp_path / "b.o").write_bytes(_elf([(".ext_ram.bss.1", 1, bytes(4))]))
    assert guard.scan(tmp_path) == [f"{tmp_path / 'a.o'}: .ext_ram.bss.1"]
