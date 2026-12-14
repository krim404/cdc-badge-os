"""Host tests for patches/apply_patch.cmake, run in CMake script mode.

Covers the contract of the configure-time submodule patching:
  - a patch that does not apply (empty submodule, changed file, missing
    patch file) stops the run and leaves the tree unchanged
  - a patch applies once; a later run finds it applied and succeeds
  - the failure message names a restore command that makes the patch apply:
    the git commands for a git work tree, removal for any other tree
  - a patch that only applies with fuzz does not apply

Run:  pytest tools/tests/
"""

import os
import shutil
import subprocess
from pathlib import Path

import pytest

_MODULE = Path(__file__).resolve().parents[2] / "patches" / "apply_patch.cmake"
_PATCH = """\
--- a/file.txt
+++ b/file.txt
@@ -1 +1 @@
-old
+new
"""


def _find_cmake():
    found = shutil.which("cmake")
    if found:
        return found
    core = Path(os.environ.get("PLATFORMIO_CORE_DIR", Path.home() / ".platformio"))
    bundled = core / "packages" / "tool-cmake" / "bin" / "cmake"
    return str(bundled) if bundled.is_file() else None


CMAKE = _find_cmake()
pytestmark = pytest.mark.skipif(CMAKE is None, reason="cmake not found")


@pytest.fixture
def patch_file(tmp_path):
    path = tmp_path / "change.patch"
    path.write_text(_PATCH)
    return path


def apply(tmp_path, tree, patch):
    script = tmp_path / "run.cmake"
    script.write_text(f'include("{_MODULE}")\napply_patch("{tree}" "{patch}")\n')
    return subprocess.run([CMAKE, "-P", str(script)], capture_output=True, text=True)


def make_tree(tmp_path, content=None):
    tree = tmp_path / "tree"
    tree.mkdir()
    if content is not None:
        (tree / "file.txt").write_text(content)
    return tree


def test_empty_tree_stops(tmp_path, patch_file):
    tree = make_tree(tmp_path)
    assert apply(tmp_path, tree, patch_file).returncode != 0
    assert list(tree.iterdir()) == []


def test_changed_file_stops_without_change(tmp_path, patch_file):
    tree = make_tree(tmp_path, "other\n")
    assert apply(tmp_path, tree, patch_file).returncode != 0
    assert sorted(p.name for p in tree.iterdir()) == ["file.txt"]
    assert (tree / "file.txt").read_text() == "other\n"


def test_missing_patch_stops(tmp_path):
    tree = make_tree(tmp_path, "old\n")
    assert apply(tmp_path, tree, tmp_path / "absent.patch").returncode != 0
    assert (tree / "file.txt").read_text() == "old\n"


def test_applies_once(tmp_path, patch_file):
    tree = make_tree(tmp_path, "old\n")
    assert apply(tmp_path, tree, patch_file).returncode == 0
    assert (tree / "file.txt").read_text() == "new\n"
    assert apply(tmp_path, tree, patch_file).returncode == 0
    assert (tree / "file.txt").read_text() == "new\n"
    assert sorted(p.name for p in tree.iterdir()) == ["file.txt"]


@pytest.mark.skipif(shutil.which("git") is None, reason="git not found")
def test_failure_names_working_restore_command(tmp_path, patch_file):
    tree = make_tree(tmp_path, "old\n")
    git = ["git", "-C", str(tree), "-c", "user.name=t", "-c", "user.email=t@t"]
    subprocess.run(git + ["init", "-q"], check=True)
    subprocess.run(git + ["add", "file.txt"], check=True)
    subprocess.run(git + ["commit", "-q", "-m", "base"], check=True)
    (tree / "file.txt").write_text("stale\n")

    failed = apply(tmp_path, tree, patch_file)
    assert failed.returncode != 0
    restore = [l.strip() for l in failed.stderr.splitlines() if "checkout -- ." in l]
    assert len(restore) == 1 and str(tree) in restore[0]

    subprocess.run(restore[0], shell=True, check=True)
    assert apply(tmp_path, tree, patch_file).returncode == 0
    assert (tree / "file.txt").read_text() == "new\n"


def test_failure_outside_git_names_removal(tmp_path, patch_file):
    tree = make_tree(tmp_path, "stale\n")
    failed = apply(tmp_path, tree, patch_file)
    assert failed.returncode != 0
    assert f'rm -rf "{tree}"' in failed.stderr
    assert "checkout -- ." not in failed.stderr


def test_fuzzy_context_stops(tmp_path):
    tree = make_tree(tmp_path)
    (tree / "file.txt").write_text("a\nb\nc\nold\nd\nx\nf\n")
    patch = tmp_path / "fuzzy.patch"
    patch.write_text(
        "--- a/file.txt\n+++ b/file.txt\n@@ -2,5 +2,5 @@\n b\n c\n-old\n+new\n d\n e\n")
    assert apply(tmp_path, tree, patch).returncode != 0
    assert (tree / "file.txt").read_text() == "a\nb\nc\nold\nd\nx\nf\n"
