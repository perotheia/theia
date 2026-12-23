"""`theia init --kind plugin`: one command writes the model, the handlers and the build of a
process and a loadable node. ci/run.sh s6 builds and runs what it writes."""
import re
import shutil
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import theia  # noqa: E402  (tools/theia.py)

needs_artheia = pytest.mark.skipif(not shutil.which("artheia"), reason="artheia is not installed")


def _init(tmp_path, monkeypatch, *args):
    monkeypatch.setenv("THEIA_ROOT", str(Path(__file__).resolve().parents[1]))
    monkeypatch.setenv("THEIA_INVOCATION_CWD", str(tmp_path))
    return theia.cmd_init(["--kind", "plugin", *args])


@needs_artheia
def test_whole_in_one_command_and_a_second_run_keeps_what_is_yours(tmp_path, monkeypatch):
    assert _init(tmp_path, monkeypatch, "--name", "my-radio", "--id", "20") == 0
    art = (tmp_path / "system/my_radio/package.art").read_text()
    assert re.findall(r"tipc type=(\w+) instance=(\d+)", art) == [
        ("0xD0500001", "20"), ("0xD0500002", "20")]
    for f in ("apps/MyRadioPlugin/main/main.cc", "apps/MyRadioView/library/BUILD.bazel",
              "apps/MyRadioView/impl/MyRadioView_library.hh", "proto/system/my_radio/my_radio.proto"):
        assert (tmp_path / f).is_file(), f
    left = [p for p in tmp_path.rglob("*") if p.is_file()
            and re.search(r"@(NAME|CLS|ID|NTYPE|VTYPE|MODNAME)@", p.read_text())]
    assert not left

    mine = tmp_path / "apps/MyRadioView/impl/MyRadioView_handlers.cc"
    mine.write_text("// mine\n")
    generated = tmp_path / "apps/MyRadioView/library/library.cc"
    generated.unlink()
    assert _init(tmp_path, monkeypatch, "--name", "my-radio") == 0      # the id is in the model
    assert mine.read_text() == "// mine\n" and generated.is_file()


@needs_artheia
def test_the_role_addresses_are_the_systems_choice(tmp_path, monkeypatch):
    assert _init(tmp_path, monkeypatch, "--name", "x", "--id", "3",
                 "--node-type", "0xD0600001", "--view-type", "0xD0600002") == 0
    assert "0xD0600002u" in (tmp_path / "apps/XView/lib/XView.hh").read_text()


@pytest.mark.parametrize("args", [(), ("--id", "0"), ("--id", "x"), ("--id", "40000"),
                                  ("--id", "3", "--view-type", "0xD0500001"),
                                  ("--id", "3", "--node-type", "12")])
def test_refused_before_anything_is_written(tmp_path, monkeypatch, args):
    assert _init(tmp_path, monkeypatch, "--name", "x", *args) == 2
    assert not list(tmp_path.iterdir())
