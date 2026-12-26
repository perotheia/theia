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
               "role", "runtime_version", "scope", "run"}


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


def test_the_run_goes_in_the_body_and_is_never_printed(gs, tmp_path, capsys):
    f = tmp_path / "run"
    f.write_text("eyJ0ZXh0Ijoi.c2lnbmF0dXJl.Y2VydA\n")
    assert theia.cmd_provision(["rig-a", "--run-file", str(f)]) == 0
    assert gs["body"]["run"] == "eyJ0ZXh0Ijoi.c2lnbmF0dXJl.Y2VydA"
    out = capsys.readouterr()
    assert "c2lnbmF0dXJl" not in out.out + out.err


def test_a_run_file_that_cannot_be_read_sends_nothing(gs, tmp_path, capsys):
    assert theia.cmd_provision(["rig-a", "--run-file", str(tmp_path / "none")]) == 2
    (tmp_path / "empty").write_text("\n")
    assert theia.cmd_provision(["rig-a", "--run-file", str(tmp_path / "empty")]) == 2
    assert "path" not in gs


def test_without_a_run_the_refusal_says_how_to_get_one(monkeypatch, capsys):
    monkeypatch.setattr(theia, "_gs", lambda *a, **k: (403, {"detail": "provisioning is a station's deed"}))
    assert theia.cmd_provision(["rig-a"]) == 1
    assert "tools/station.py run rig-a" in capsys.readouterr().err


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


# ── the ground station's two doors ────────────────────────────────────────────────────────────────────────
# The page's port (https) lets a call in for an operator's certificate of the fleet; the host's door
# (http on the host's loopback) for the key. The fleet CA and the certificates below are made here, with
# openssl, for this test only.

def _openssl(*args, cwd):
    import subprocess
    subprocess.run(["openssl", *args], cwd=cwd, check=True, capture_output=True)


def _test_fleet(d: Path) -> None:
    """ca.crt, a server certificate for localhost, and an operator's certificate with its key."""
    _openssl("req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-days", "2",
             "-keyout", "ca.key", "-out", "ca.crt", "-subj", "/CN=test fleet CA",
             "-addext", "keyUsage=critical,keyCertSign,cRLSign", cwd=d)
    for name, subj, ext in (("server", "/CN=gs-web/OU=gs", "subjectAltName=DNS:localhost,IP:127.0.0.1"),
                            ("operator", "/CN=alice/OU=operator", "subjectAltName=URI:theia:operator:alice")):
        # Python 3.13 verifies strictly (VERIFY_X509_STRICT): a CA with its key usage, a leaf with its issuer's key id.
        (d / f"{name}.ext").write_text(ext + "\nauthorityKeyIdentifier=keyid,issuer\n")
        _openssl("req", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes",
                 "-keyout", f"{name}.key", "-out", f"{name}.csr", "-subj", subj, cwd=d)
        _openssl("x509", "-req", "-in", f"{name}.csr", "-CA", "ca.crt", "-CAkey", "ca.key", "-CAcreateserial",
                 "-days", "2", "-extfile", f"{name}.ext", "-out", f"{name}.crt", cwd=d)


@pytest.fixture
def page(tmp_path, monkeypatch):
    """A stand-in for the page's port: TLS, a client certificate of the test fleet required."""
    import shutil
    import ssl
    if not shutil.which("openssl"):
        pytest.skip("NOT RUN: the page's cases need the openssl command to make a test fleet")
    _test_fleet(tmp_path)
    seen = {}

    class H(BaseHTTPRequestHandler):
        def do_GET(self):
            seen.update(path=self.path, headers={k.lower(): v for k, v in self.headers.items()},
                        who=dict(x[0] for x in self.connection.getpeercert()["subject"]))
            out = json.dumps({"ok": True}).encode()
            self.send_response(200)
            self.end_headers()
            self.wfile.write(out)

        def log_message(self, *_a):
            pass

    srv = HTTPServer(("127.0.0.1", 0), H)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(tmp_path / "server.crt", tmp_path / "server.key")
    ctx.load_verify_locations(tmp_path / "ca.crt")
    ctx.verify_mode = ssl.CERT_REQUIRED
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    for v in ("THEIA_GS_CA", "THEIA_GS_CERT", "THEIA_GS_CERT_KEY", "THEIA_GS_KEY_FILE", "THEIA_FLEET_DIR"):
        monkeypatch.delenv(v, raising=False)
    monkeypatch.setattr(theia, "_GS_URL", f"https://localhost:{srv.server_port}")
    monkeypatch.setattr(theia, "_GS_KEY", "the-hosts-key")
    yield {"seen": seen, "dir": tmp_path}
    srv.shutdown()
    srv.server_close()


def test_at_the_page_the_cli_shows_an_operators_certificate_and_sends_no_key(page, monkeypatch):
    monkeypatch.setenv("THEIA_FLEET_DIR", str(page["dir"]))      # ca.crt, operator.crt, operator.key: the default names
    assert theia._gs("GET", "/api/devices") == (200, {"ok": True})
    assert page["seen"]["who"] == {"commonName": "alice", "organizationalUnitName": "operator"}
    assert "x-gs-key" not in page["seen"]["headers"]


def test_the_three_variables_name_the_certificate(page, monkeypatch):
    monkeypatch.setenv("THEIA_FLEET_DIR", str(page["dir"] / "nothing-here"))
    monkeypatch.setenv("THEIA_GS_CA", str(page["dir"] / "ca.crt"))
    monkeypatch.setenv("THEIA_GS_CERT", str(page["dir"] / "operator.crt"))
    monkeypatch.setenv("THEIA_GS_CERT_KEY", str(page["dir"] / "operator.key"))
    assert theia._gs("GET", "/api/devices")[0] == 200


def test_at_the_page_without_a_certificate_the_cli_says_what_is_missing(page, monkeypatch):
    monkeypatch.setenv("THEIA_FLEET_DIR", str(page["dir"] / "nothing-here"))
    code, text = theia._gs("GET", "/api/devices")
    assert code == 0 and "operator-cert.sh" in text and "operator.crt" in text
    assert "path" not in page["seen"]                            # nothing was sent


def test_the_cli_does_not_take_a_page_that_is_not_of_the_fleet(page, monkeypatch, tmp_path_factory):
    other = tmp_path_factory.mktemp("another-fleet")
    _test_fleet(other)
    monkeypatch.setenv("THEIA_FLEET_DIR", str(page["dir"]))
    monkeypatch.setenv("THEIA_GS_CA", str(other / "ca.crt"))     # the CLI trusts another CA
    code, text = theia._gs("GET", "/api/devices")
    assert code == 0 and "CERTIFICATE_VERIFY_FAILED" in text and "path" not in page["seen"]


def test_at_the_hosts_door_the_key_comes_from_its_file(gs, monkeypatch, tmp_path):
    f = tmp_path / "key"
    f.write_text("from-the-file\n")
    monkeypatch.setattr(theia, "_GS_KEY", "")
    monkeypatch.setenv("THEIA_GS_KEY_FILE", str(f))
    theia._gs("POST", "/x", {})
    assert {k.lower(): v for k, v in gs["headers"].items()}.get("x-gs-key") == "from-the-file"


@pytest.mark.parametrize("url, sent", [("http://127.0.0.1:8090", "k"), ("http://localhost:8090", "k"), ("http://[::1]:8090", "k"),
                                       ("http://192.0.2.10:8090", ""), ("http://127.0.0.1.example.test:8090", ""),
                                       ("http://127.0.0.1@example.test:8090", "")])
def test_the_hosts_key_goes_over_no_network(url, sent, monkeypatch):
    monkeypatch.delenv("THEIA_GS_KEY_FILE", raising=False)
    monkeypatch.setattr(theia, "_GS_KEY", "k")
    assert theia._gs_door(url) == (None, sent)
