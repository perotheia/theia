"""`theia init --with-go`: the workspace's Go module builds on the framework's runtime."""
import re
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import theia  # noqa: E402  (tools/theia.py)

ROOT = Path(__file__).resolve().parents[1]


def _init(ws: Path, root: Path) -> None:
    def write(rel, text):
        if not (ws / rel).exists():
            (ws / rel).write_text(text)
    if not (ws / "MODULE.bazel").exists():
        (ws / "MODULE.bazel").write_text('module(name = "x")\n')
    theia._init_go(ws, root, "x", str(root), write)


def test_init_twice_changes_nothing_the_second_time(tmp_path):
    _init(tmp_path, ROOT)
    first = {p.name: p.read_text() for p in tmp_path.iterdir()}
    (tmp_path / "go.mod").write_text(first["go.mod"] + "// mine\n")
    _init(tmp_path, ROOT)
    assert (tmp_path / "go.mod").read_text().endswith("// mine\n")
    assert (tmp_path / "MODULE.bazel").read_text() == first["MODULE.bazel"]


def test_the_two_module_files_name_the_same_versions():
    def versions(p):
        return set(re.findall(r'"(rules_go|gazelle)", version = "([^"]+)"|go_sdk.download\(version = "([^"]+)"',
                              (ROOT / p).read_text()))
    want = versions("MODULE.bazel")
    assert len(want) == 3 and versions("packaging/theia/module/MODULE.bazel") == want
    assert {v for v in want if v[0]} == set(
        re.findall(r'"(rules_go|gazelle)", version = "([^"]+)"()', theia._INIT_GO_MODULE_BAZEL))


@pytest.mark.skipif(not shutil.which("go"), reason="no Go toolchain")
def test_a_workspace_compiles_against_the_installed_tree(tmp_path):
    opt, ws = tmp_path / "opt", tmp_path / "ws"
    ws.mkdir()
    theia._stage_go(ROOT / "go", opt / "go")
    assert not (opt / "go/interop").exists() and not list((opt / "go").rglob("*_test.go"))
    _init(ws, opt)
    (ws / "main.go").write_text(
        'package main\n\nimport (\n\ttheia "github.com/perotheia/theia/go"\n'
        '\tsmpb "github.com/perotheia/theia/go/msgs/system/services/sm"\n)\n\n'
        'func main() { _ = smpb.SmState(0); theia.NewProcess("x").Run() }\n')
    r = subprocess.run(["go", "build", "-o", "x", "."], cwd=ws, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
