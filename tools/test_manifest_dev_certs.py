"""`theia manifest` stages the development mTLS set (private keys included) only for the local loop:
the default dist/manifest/, or when --dev-certs asks. With --out elsewhere it writes none."""
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import theia  # noqa: E402


def _manifest(monkeypatch, tmp_path, args):
    staged = []
    monkeypatch.setattr(theia, "_check_tipc_addresses", lambda: 0)

    def run(cmd, *a, **k):
        out = Path(cmd[cmd.index("--out") + 1])
        out.mkdir(parents=True, exist_ok=True)
        (out / "machines.json").write_text(json.dumps({"machines": []}))
        return 0

    monkeypatch.setattr(theia, "_run", run)
    monkeypatch.setattr(theia, "WORKSPACE", tmp_path / "ws")
    monkeypatch.setattr(theia, "_stage_certs", lambda machines, out: staged.append(out) or 0)
    theia.cmd_manifest(args)
    return staged


def test_elsewhere_no_development_keys_are_written(monkeypatch, tmp_path, capsys):
    assert _manifest(monkeypatch, tmp_path, ["services", "--out", str(tmp_path / "image")]) == []
    assert "no development certificates" in capsys.readouterr().err


def test_asked_for_they_are_staged_there(monkeypatch, tmp_path):
    out = tmp_path / "image"
    assert _manifest(monkeypatch, tmp_path, ["services", "--out", str(out), "--dev-certs"]) == [out]


def test_the_local_loop_keeps_them(monkeypatch, tmp_path):
    assert len(_manifest(monkeypatch, tmp_path, ["services"])) == 1
