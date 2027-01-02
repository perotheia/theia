"""release-swp says which params stay behind: an SWP carries no config/<process>.json."""
import json

import pytest

import theia
from test_release_swp_app_json import _payload, wc_ws  # noqa: F401

HEAD = "On the board the app runs on the defaults of its code"


def _params(ws, proc, nodes, art=None, **more):
    """config/<proc>.json as `theia manifest` writes it; `art`: what the generated manifest module says."""
    d = ws / "dist" / "manifest" / "master" / "config"
    d.mkdir(exist_ok=True)
    (d / f"{proc}.json").write_text(json.dumps({"package": "system.wc", "nodes": nodes, **more}))
    if art is not None:
        m = ws / "manifest" / "wc" / "manifest.py"
        m.parent.mkdir(parents=True, exist_ok=True)
        m.write_text(f"import no_such_module\nPROCESS_PARAMS = {({proc: {'package': 'system.wc', 'nodes': art}})!r}\n")


def _release(capsys):
    assert theia.cmd_release_swp(["wc", "--swp-version", "0.1.0"]) == 0     # said, never refused
    return capsys.readouterr().err


def test_a_value_of_the_rig_is_named(wc_ws, capsys):  # noqa: F811
    _params(wc_ws, "ingest", {"reader": {"rate_ms": 20, "port": "can1", "on": True, "enabled": False}},
            {"reader": {"rate_ms": 20, "port": "can0", "on": 1}})
    err = _release(capsys)
    assert HEAD in err
    assert 'master/ingest: reader.port = "can1" (the .art says "can0")' in err
    assert "master/ingest: reader.enabled = false (the .art says nothing)" in err
    assert "rate_ms" not in err
    assert not [m for m in _payload(wc_ws)[1] if "config" in m]


def test_a_node_under_two_names_is_said_once(wc_ws, capsys):  # noqa: F811
    _params(wc_ws, "link", {"sem": {"n": 2}, "road_sem": {"n": 2}}, {"sem": {"n": 1}, "road_sem": {"n": 1}},
            aliases={"sem": "road_sem"})
    err = _release(capsys)
    assert err.count("n = 2") == 1 and "link: sem.n = 2" in err


def test_all_as_the_art_says_names_the_file(wc_ws, capsys):  # noqa: F811
    _params(wc_ws, "ingest", {"reader": {"rate_ms": 20}}, {"reader": {"rate_ms": 20}})
    err = _release(capsys)
    assert HEAD in err and "config/ingest.json (all as the .art says)" in err


@pytest.mark.parametrize("module", [None, "PROCESS_PARAMS = {", "PROCESS_PARAMS = open('x')"])
def test_without_the_art_defaults_the_file_is_named(wc_ws, capsys, module):  # noqa: F811
    _params(wc_ws, "ingest", {"reader": {"rate_ms": 5}})
    if module:
        (wc_ws / "manifest").mkdir()
        (wc_ws / "manifest" / "manifest.py").write_text(module)
    err = _release(capsys)
    assert HEAD in err and "config/ingest.json (its .art defaults are not known here)" in err


@pytest.mark.parametrize("text", ["{", "[]", '{"nodes": {"reader": 3}}'])
def test_a_file_that_cannot_be_read_is_named(wc_ws, capsys, text):  # noqa: F811
    _params(wc_ws, "ingest", {})
    (wc_ws / "dist/manifest/master/config/ingest.json").write_text(text)
    err = _release(capsys)
    assert HEAD in err and "config/ingest.json (cannot be read)" in err


def test_nothing_to_say(wc_ws, capsys):  # noqa: F811
    assert HEAD not in _release(capsys)                          # no config at all
    _params(wc_ws, "ingest", {"reader": {}})                     # a process without params
    _params(wc_ws, "com", {"com_daemon": {"port": 1}})           # a service: not of this package
    _params(wc_ws, "executor", {"x": {"y": 1}})
    assert HEAD not in _release(capsys)
