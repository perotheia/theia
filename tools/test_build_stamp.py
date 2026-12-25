"""The commit a release names (`tdb info`) is the one it was built from: tools/workspace_status.sh, and `theia` asks
Bazel for the stamp in every build of its own."""
import shutil
import subprocess
from pathlib import Path

import pytest

from tools import theia

SCRIPT = Path(__file__).with_name("workspace_status.sh")


@pytest.fixture
def checkout(tmp_path):
    root = tmp_path / "theia"
    (root / "tools").mkdir(parents=True)
    shutil.copy(SCRIPT, root / "tools")
    return root


def _git(root, *args):
    return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", *args], cwd=root, check=True,
                          capture_output=True, text=True).stdout.strip()


def _status(root, cwd):
    return subprocess.run([root / "tools" / "workspace_status.sh"], cwd=cwd, check=True, capture_output=True, text=True).stdout


def test_the_commit_of_this_checkout_wherever_it_is_called(checkout, tmp_path):
    _git(checkout, "init", "-q")
    _git(checkout, "add", ".")
    _git(checkout, "commit", "-qm", "one")
    one = _git(checkout, "rev-parse", "--short=12", "HEAD")
    assert _status(checkout, tmp_path) == f"STABLE_THEIA_GIT_SHA {one}\n"
    (checkout / "new.txt").write_text("not known to git: no change of what is built")
    assert _status(checkout, tmp_path) == f"STABLE_THEIA_GIT_SHA {one}\n"
    with open(checkout / "tools" / "workspace_status.sh", "a") as f:
        f.write("# changed\n")
    assert _status(checkout, tmp_path) == f"STABLE_THEIA_GIT_SHA {one}-changed\n"
    _git(checkout, "commit", "-qam", "two")
    two = _git(checkout, "rev-parse", "--short=12", "HEAD")
    assert two != one and _status(checkout, tmp_path) == f"STABLE_THEIA_GIT_SHA {two}\n"


def test_without_git_it_says_nothing_and_does_not_fail(checkout, tmp_path, monkeypatch):
    monkeypatch.setenv("GIT_CEILING_DIRECTORIES", str(tmp_path))
    assert _status(checkout, tmp_path) == ""


def test_theia_asks_for_the_stamp_in_its_builds_and_only_there(monkeypatch):
    calls = []
    monkeypatch.setattr(theia.subprocess, "call", lambda argv, **kw: calls.append(argv) or 0)
    theia._run(["bazel", "build", "--config=linux", "//x"])
    theia._run(["bazel", "clean"])
    assert calls[0][:3] == ["bazel", "build", "--stamp"] and calls[0][-2:] == ["--config=linux", "//x"]
    script = calls[0][3].removeprefix("--workspace_status_command=")
    assert Path(script).samefile(SCRIPT)
    assert calls[1] == ["bazel", "clean"]
