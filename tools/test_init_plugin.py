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


SHARED = """// All plugins of one system.
package system.common
enum Why { UNKNOWN = 0  OK = 1 }
message Hello      { uint32 plugin  string name [max_size:32] }
message HelloReply { Why why }
message Changed    { uint32 plugin  uint64 revision }
interface clientServer   HostDoor { operation Attach(in r: Hello) returns HelloReply }
interface senderReceiver Changes  { data Changed changed }
"""


@needs_artheia
def test_a_shared_package_is_copied_and_gives_the_process_its_ports(tmp_path, monkeypatch):
    src, ws = tmp_path / "common.art", tmp_path / "ws"
    src.write_text(SHARED)
    ws.mkdir()
    assert _init(ws, monkeypatch, "--name", "radio", "--id", "4", "--shared", "../common.art") == 0
    copy = ws / "system/common/package.art"
    assert copy.read_bytes() == src.read_bytes()
    art = (ws / "system/radio/package.art").read_text()
    assert "\nimport system.common.*\n" in art
    process, view = art.split("node atomic RadioPlugin")[1].split("node atomic RadioView")
    assert re.search(r"client +host_door +requires HostDoor", process)
    assert re.search(r"sender +changes +provides Changes", process)
    assert "HostDoor" not in view and "Changes" not in view
    assert "message Hello" not in art and "message Changed" not in art
    assert (ws / "proto/system/common/common.proto").is_file()
    assert "broadcast_changes_changed" in (ws / "apps/RadioPlugin/lib/RadioPlugin.hh").read_text()

    # Its source changed: the copy follows, the plugin's own model stays.
    src.write_text(SHARED.replace("OK = 1", "OK = 1  NO = 2"))
    assert _init(ws, monkeypatch, "--name", "radio", "--shared", "../common.art") == 0
    assert copy.read_bytes() == src.read_bytes()
    assert (ws / "system/radio/package.art").read_text() == art
    assert "Why_NO = 2" in (ws / "proto/system/common/common.proto").read_text()


@needs_artheia
def test_a_plugin_that_was_there_is_told_what_to_add(tmp_path, monkeypatch, capsys):
    (tmp_path / "common.art").write_text(SHARED)
    assert _init(tmp_path, monkeypatch, "--name", "radio", "--id", "4") == 0
    art = (tmp_path / "system/radio/package.art").read_text()
    assert _init(tmp_path, monkeypatch, "--name", "radio", "--shared", "common.art") == 0
    err = capsys.readouterr().err
    assert "import system.common.*" in err and "client host_door requires HostDoor" in err
    assert (tmp_path / "system/radio/package.art").read_text() == art


@pytest.mark.parametrize("text", [
    None, "package system.common\nmessage A { }\n", SHARED.replace("system.common", "system.x"),
    SHARED.replace("enum", "import system.other.*\nenum")])
def test_a_shared_file_that_cannot_be_one_is_refused(tmp_path, monkeypatch, text):
    ws = tmp_path / "ws"
    ws.mkdir()
    if text:
        (tmp_path / "common.art").write_text(text)
    assert _init(ws, monkeypatch, "--name", "x", "--id", "3", "--shared", "../common.art") == 2
    assert not list(ws.iterdir())
