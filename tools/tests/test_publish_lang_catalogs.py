"""Host-side tests for tools/publish_lang_catalogs.py.

Covers:
  - only release tags vX.Y.Z map to a firmware version folder
  - a run publishes the catalog of each release tag with the language download
    and skips the others (temporary git repository)

Run:  pytest tools/tests/
"""

import importlib.util
import json
import shutil
import subprocess
from pathlib import Path

_TOOLS = Path(__file__).resolve().parent.parent
_spec = importlib.util.spec_from_file_location("publish_lang_catalogs", _TOOLS / "publish_lang_catalogs.py")
publish_lang_catalogs = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(publish_lang_catalogs)

ROOT = _TOOLS.parent


def test_release_version_takes_release_tags_only():
    assert publish_lang_catalogs.release_version("v0.9.2") == "0.9.2"
    assert publish_lang_catalogs.release_version("v1.10.0") == "1.10.0"
    assert publish_lang_catalogs.release_version("v0.9.2-rc1") is None
    assert publish_lang_catalogs.release_version("0.9.2") is None
    assert publish_lang_catalogs.release_version("vnext") is None


def _git(repo, *args):
    subprocess.run(["git", "-C", str(repo), *args], check=True, capture_output=True)


def test_publishes_tags_with_the_language_download(tmp_path, monkeypatch):
    repo = tmp_path / "repo"
    (repo / "tools").mkdir(parents=True)
    for name in ("build_lang_catalog.py", "i18n_check.py", "kbd_maps.py"):
        shutil.copy(_TOOLS / name, repo / "tools" / name)
    (repo / "assets" / "i18n").mkdir(parents=True)
    for name in ("lang_de.json", "kbd_de.json"):
        shutil.copy(ROOT / "assets" / "i18n" / name, repo / "assets" / "i18n" / name)
    shutil.copytree(ROOT / "components" / "cdc_ui", repo / "components" / "cdc_ui")
    cp437 = repo / "components" / "cdc_core" / "src"
    cp437.mkdir(parents=True)
    shutil.copy(ROOT / "components" / "cdc_core" / "src" / "Cp437.cpp", cp437 / "Cp437.cpp")
    (repo / "main").mkdir()
    (repo / "main" / "README").write_text("main\n")
    _git(repo, "init", "-q")
    _git(repo, "-c", "user.email=t@t", "-c", "user.name=t", "add", ".")
    _git(repo, "-c", "user.email=t@t", "-c", "user.name=t", "commit", "-qm", "old")
    _git(repo, "tag", "v0.1.0")
    marker = repo / publish_lang_catalogs.MARKER
    marker.parent.mkdir(parents=True)
    marker.write_text("// language download\n")
    _git(repo, "-c", "user.email=t@t", "-c", "user.name=t", "add", ".")
    _git(repo, "-c", "user.email=t@t", "-c", "user.name=t", "commit", "-qm", "new")
    _git(repo, "tag", "v0.2.0")
    _git(repo, "tag", "v0.2.0-rc1")

    out = tmp_path / "out"
    monkeypatch.chdir(repo)
    assert publish_lang_catalogs.main(["--output-dir", str(out)]) == 0

    assert sorted(p.name for p in out.iterdir()) == ["0.2.0"]
    catalog = json.loads((out / "0.2.0" / "catalog.json").read_text(encoding="utf-8"))
    assert [e["code"] for e in catalog["languages"]] == ["de"]
    for name in ("lang_de.json", "kbd_de.json"):
        assert (out / "0.2.0" / name).read_bytes() == (ROOT / "assets" / "i18n" / name).read_bytes()
    assert catalog["languages"][0]["kbd"] == "kbd_de.json"
