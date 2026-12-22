"""Build check: no object file of the firmware holds an initializer in .ext_ram.bss.

EXT_RAM_BSS_ATTR places an object in .ext_ram.bss, which the linker puts in
PSRAM that is zero-filled at boot and never loaded from the image. An
initializer the compiler emits there (a vtable pointer of a constant-
initialized object, a member default that is not zero) is lost without a
warning, so the object starts all zero. Such an object must be valid when all
zero or be constructed at run time.

The check reads the ELF32 section headers of every *.o below a build
directory and reports each .ext_ram.bss section that holds a byte other than
zero or a relocation. PlatformIO runs it after the firmware link and fails the
build on a finding; `python tools/pio_ext_bss_guard.py <build dir>` runs it
alone.
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path

EXT_BSS = ".ext_ram.bss"
ELF_MAGIC = b"\x7fELF"
ELFCLASS32 = 1
SHT_PROGBITS = 1
SHT_RELA = 4
SHT_REL = 9
# ELF32 header fields: e_shoff, then e_shentsize, e_shnum, e_shstrndx.
E_SHOFF = 0x20
E_SHENTSIZE = 0x2E
SECTION_HEADER = struct.Struct("<10I")


def _sections(data: bytes) -> list[tuple[str, int, int, int]]:
    """(name, type, offset, size) of every section of a little-endian ELF32 file."""
    (shoff,) = struct.unpack_from("<I", data, E_SHOFF)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, E_SHENTSIZE)
    headers = [SECTION_HEADER.unpack_from(data, shoff + i * shentsize) for i in range(shnum)]
    names = headers[shstrndx][4]
    out = []
    for h in headers:
        start = names + h[0]
        out.append((data[start:data.index(b"\0", start)].decode(), h[1], h[4], h[5]))
    return out


def initialized_ext_bss(data: bytes) -> list[str]:
    """Names of the .ext_ram.bss sections of an object file that hold an initializer."""
    if data[:4] != ELF_MAGIC or data[4] != ELFCLASS32:
        return []
    found = []
    for name, kind, offset, size in _sections(data):
        if kind == SHT_PROGBITS and name.startswith(EXT_BSS) and any(data[offset:offset + size]):
            found.append(name)
        elif kind in (SHT_RELA, SHT_REL) and size and name.split(".", 2)[-1].startswith(EXT_BSS[1:]):
            found.append(name)
    return found


def scan(build_dir: Path) -> list[str]:
    """One line "<object>: <section>" per finding below \\p build_dir."""
    return [f"{obj}: {name}" for obj in sorted(build_dir.rglob("*.o"))
            for name in initialized_ext_bss(obj.read_bytes())]


def report(build_dir: Path) -> int:
    findings = scan(build_dir)
    for line in findings:
        print(f"[ext_bss_guard] initializer lost in PSRAM .bss: {line}", file=sys.stderr)
    return 1 if findings else 0


try:
    Import("env")  # noqa: F821 - provided by the PlatformIO/SCons runtime
except NameError:
    env = None

if env is not None:
    env.AddPostAction("$BUILD_DIR/${PROGNAME}.elf", env.VerboseAction(  # noqa: F821
        lambda target, source, env: report(Path(env.subst("$BUILD_DIR"))), "Checking .ext_ram.bss initializers"))
elif __name__ == "__main__":
    sys.exit(report(Path(sys.argv[1])))
