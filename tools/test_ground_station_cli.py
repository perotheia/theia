"""What `theia` sends to the Ground Station, and what it makes of the answer.

The other side is ground-station's api/gs_api: auth.py takes the key as X-GS-Key;
BaseDeployRequest (routers/deployments.py) takes `runtime_version` and an `ip`
that may carry the ssh port; POST /api/deployments/base answers when colony has
FINISHED (up to 600 s), with {"deployment": {...}, "ok": bool}.
"""
import json
import re
import sys
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import theia  # noqa: E402

# The fields BaseDeployRequest declares; pydantic drops any other without a word.
BASE_FIELDS = {"rig", "kind", "schedule", "mirror", "ip", "device_id", "user",
               "role", "runtime_version", "scope"}


@pytest.fixture
def gs(monkeypatch):
    seen = {"answer": {"deployment": {"id": "d1", "status": "finished"}, "ok": True}}

    class H(BaseHTTPRequestHandler):
        def do_POST(self):
            n = int(self.headers.get("Content-Length") or 0)
            seen.update(path=self.path, headers=dict(self.headers), body=json.loads(self.rfile.read(n)))
            out = json.dumps(seen["answer"]).encode()
            self.send_response(200)
            self.end_headers()
            self.wfile.write(out)

        def log_message(self, *_a):
            pass

    srv = HTTPServer(("127.0.0.1", 0), H)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    monkeypatch.setattr(theia, "_GS_URL", f"http://127.0.0.1:{srv.server_port}")
    monkeypatch.setattr(theia, "_GS_KEY", "test-key")
    yield seen
    srv.shutdown()
    srv.server_close()


def test_the_key_goes_in_the_header_the_ground_station_reads(gs):
    theia._gs("POST", "/x", {})
    sent = {k.lower(): v for k, v in gs["headers"].items()}   # header names are case-blind
    assert sent.get("x-gs-key") == "test-key" and "x-api-key" not in sent


def test_provision_sends_only_fields_the_ground_station_knows(gs):
    assert theia.cmd_provision(["rig-a", "--version", "0.3.0-x", "--host", "192.0.2.7:2201"]) == 0
    assert gs["path"] == "/api/deployments/base"
    assert set(gs["body"]) <= BASE_FIELDS
    assert gs["body"]["runtime_version"] == "0.3.0-x"
    assert gs["body"]["ip"] == "192.0.2.7:2201"


def test_a_failed_install_is_a_failure(gs, capsys):
    gs["answer"] = {"deployment": {"id": "d1", "status": "finished",
                                   "progress": {"failed_msg": "no such build"}}, "ok": False}
    assert theia.cmd_provision(["rig-a"]) == 1
    assert "no such build" in capsys.readouterr().err


def test_provision_waits_as_long_as_the_ground_station_does(monkeypatch):
    got = {}

    def fake(method, path, body=None, *, timeout=120.0):
        got["timeout"] = timeout
        return 200, {"deployment": {"id": "d1", "status": "finished"}, "ok": True}

    monkeypatch.setattr(theia, "_gs", fake)
    assert theia.cmd_provision(["rig-a"]) == 0
    assert got["timeout"] > 600


def test_no_lab_address_is_built_in():
    src = Path(theia.__file__).read_text()
    assert not re.search(r"https?://(10|192\.168)\.", src)
    assert '"THEIA_GS_URL", "http://localhost:8088"' in src
