"""Static check: the agent debug key injection exists only in the agent build.

Covers the contract that the productive builds have no input path but the
physical keypad:
  - no PlatformIO environment except cdc_badge_agent (and environments that
    extend it) enables FEATURE_AGENT_DEBUG or the CDC_AGENT_DEBUG CMake option
  - every source line that names the injection primitives (debugPress,
    debugInjectActive, debugAllowInject) is inside an `#if FEATURE_AGENT_DEBUG` block or in a
    file that refuses to compile without FEATURE_AGENT_DEBUG

Run:  pytest tools/tests/
"""

import configparser
import re
from pathlib import Path

_ROOT = Path(__file__).resolve().parents[2]
_AGENT_ENV = "env:cdc_badge_agent"
_PRIMITIVES = re.compile(r"\b(debugPress|debugInjectActive|debugAllowInject)\b")
_FILE_GUARD = re.compile(r"#if\s+!FEATURE_AGENT_DEBUG\s*\n\s*#error")


def _environments():
    parser = configparser.ConfigParser(interpolation=None, strict=False)
    parser.read(_ROOT / "platformio.ini")
    return parser


def _extends_agent(parser, section):
    seen = set()
    while section and section not in seen:
        if section == _AGENT_ENV:
            return True
        seen.add(section)
        parent = parser.get(section, "extends", fallback="").strip()
        section = parent if parent.startswith("env:") else ""
    return False


def _resolved(parser, section, option, depth=0):
    value = parser.get(section, option, fallback="")
    parent = parser.get(section, "extends", fallback="").strip()
    if not value and parent.startswith("env:") and depth < 8:
        value = _resolved(parser, parent, option, depth + 1)

    def expand(match):
        return _resolved(parser, match.group(1), match.group(2), depth + 1)

    return re.sub(r"\$\{(env:[\w-]+)\.([\w.-]+)\}", expand, value)


def test_only_agent_environment_enables_agent_debug():
    parser = _environments()
    for section in parser.sections():
        if not section.startswith("env:") or _extends_agent(parser, section):
            continue
        flags = _resolved(parser, section, "build_flags")
        cmake = _resolved(parser, section, "board_build.cmake_extra_args")
        assert not re.search(r"FEATURE_AGENT_DEBUG\s*=\s*1", flags), section
        assert "CDC_AGENT_DEBUG=ON" not in cmake, section


def _inside_agent_block(lines, index):
    depth_agent = []
    for line in lines[:index]:
        stripped = line.strip()
        if stripped.startswith("#if"):
            depth_agent.append(bool(re.match(r"#if\s+FEATURE_AGENT_DEBUG\b", stripped)))
        elif stripped.startswith(("#else", "#elif")) and depth_agent:
            depth_agent[-1] = False
        elif stripped.startswith("#endif") and depth_agent:
            depth_agent.pop()
    return any(depth_agent)


def test_injection_primitives_only_in_agent_code():
    sources = [p for p in (_ROOT / "components").rglob("*")
               if p.suffix in {".c", ".cpp", ".h"} and "wasm-micro-runtime" not in p.parts]
    sources += [p for p in (_ROOT / "main").rglob("*") if p.suffix in {".c", ".cpp", ".h"}]
    for path in sources:
        text = path.read_text(errors="replace")
        if not _PRIMITIVES.search(text) or _FILE_GUARD.search(text):
            continue
        lines = text.splitlines()
        for index, line in enumerate(lines):
            if _PRIMITIVES.search(line):
                assert _inside_agent_block(lines, index), f"{path}:{index + 1}"
