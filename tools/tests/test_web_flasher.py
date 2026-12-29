"""Runs the node tests of the web flasher and checks that the local flasher
serves every script of the page.

Run:  pytest tools/tests/
"""

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

_TOOLS = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(_TOOLS))
import start_webflasher  # noqa: E402

NODE = shutil.which("node")


@pytest.mark.skipif(NODE is None, reason="node not found")
def test_badge_dialogue():
    script = Path(__file__).parent / "web_flasher" / "web_flasher.test.mjs"
    result = subprocess.run([NODE, "--test", str(script)], capture_output=True, text=True, timeout=120)
    assert result.returncode == 0, result.stdout + result.stderr


def test_local_flasher_serves_every_script(tmp_path, monkeypatch):
    build = tmp_path / "build"
    build.mkdir()
    for name in ("bootloader", "partitions", "firmware"):
        (build / f"{name}.bin").write_bytes(b"x")
    monkeypatch.setattr(start_webflasher, "BUILD_DIR", build)
    webroot = tmp_path / "webroot"
    webroot.mkdir()
    start_webflasher.assemble_webroot(webroot, "test")
    scripts = {p.name for p in start_webflasher.WEB_FLASHER.glob("*.js")}
    assert scripts == {p.name for p in webroot.glob("*.js")}
    assert {"badge-shell.js", "bootloader.js", "lang-install.js"} <= scripts
