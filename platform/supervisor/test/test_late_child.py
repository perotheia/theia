#!/usr/bin/env python3
"""Live: a process that a running supervisor is told of only now (StartChild) is worth as much
as one of the manifest: it gets its addresses and its environment, tdb reaches its nodes by
name, and tdb decodes its messages from the .proto folder that came with it.

  test_late_child.py WORKSPACE NAME

WORKSPACE has the plugin NAME (`theia init --kind plugin`), built. It also needs
//services/log/main:log of this checkout. Runs in a network namespace of its own.
"""
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

if os.environ.get("IN_NAMESPACE") != "1":
    os.environ["IN_NAMESPACE"] = "1"
    os.execvp("unshare", ["unshare", "-Urn", sys.executable, *sys.argv])

ROOT = Path(__file__).resolve().parents[3]
WS, NAME = Path(sys.argv[1]).resolve(), sys.argv[2]
CAMEL = "".join(p.capitalize() for p in NAME.split("_"))
BUILT = WS / "bazel-bin/external/pero_theia+/platform"
sys.path.insert(0, str(ROOT / "tools"))
from tdb.tdb_client import SupervisorClient  # noqa: E402

art = (WS / f"system/{NAME}/package.art").read_text()
TYPE, ID = re.search(r"node atomic \w+Plugin \{\s*tipc type=(\w+) instance=(\d+)", art).groups()
failures = 0


def check(ok, what):
    global failures
    print(("ok   " if ok else "FAIL ") + "- " + what, flush=True)
    failures += not ok


def tdb(*args, timeout=15):
    r = subprocess.run([sys.executable, str(ROOT / "tools/tdb/tdb.py"), *args],
                       capture_output=True, text=True, timeout=timeout, cwd=tmp)
    return r.returncode, r.stdout + r.stderr


def records(*before):
    """Three traced answers of the plugin to its view, as tdb decodes them."""
    try:
        _, out = tdb(*before, "tracecat", "--json", "--count", "3")
    except subprocess.TimeoutExpired:
        return []
    return [json.loads(x) for x in out.splitlines() if x.startswith("{")]


tmp = Path(tempfile.mkdtemp(prefix="late_child_"))
log_child = {"name": "log", "type": "worker", "restart": "permanent", "shutdown": 1000,
             "start_cmd": [str(ROOT / "bazel-bin/services/log/main/log")]}
(tmp / "executor.json").write_text(json.dumps(
    {"name": "root", "machine": "m", "strategy": "one_for_one", "max_restarts": 3, "max_seconds": 5,
     "children": [{"name": "apps", "strategy": "one_for_one", "max_restarts": 3, "max_seconds": 5,
                   "children": [log_child]}]}))
env = {**os.environ, "THEIA_SUPERVISOR_MANIFEST": str(tmp / "executor.json"),
       "THEIA_INSTALL_DIR": str(tmp), "THEIA_ROOT_DIR": str(tmp)}


def supervisor():
    out = open(tmp / "log", "a")
    p = subprocess.Popen([str(BUILT / "supervisor/main/supervisor")], env=env, cwd=tmp, stdout=out, stderr=out)
    time.sleep(1.5)
    return p, SupervisorClient.from_workspace(ROOT)


def call(op, **kw):
    return int(client.probe.call(client._target, op, timeout=5.0, **kw).get("status") or 0)


def start():
    return call("StartChild", spec=dict(
        name=NAME, parent_supervisor="apps",
        start_cmd=[str(WS / f"bazel-bin/apps/{CAMEL}Plugin/main/{NAME}")],
        env=[dict(name="STATION", value="Radio Paradise")],
        nodes=[dict(name=f"{NAME}_plugin", tipc_type=int(TYPE, 0), tipc_instance=int(ID))]))


def pid():
    return next((r.pid for r in client.get_tree()["children"] if r.name == NAME), None)


sup, client = supervisor()
host = subprocess.Popen([str(BUILT / "runtime/node_host")], env=env, cwd=tmp, text=True, stdin=subprocess.PIPE,
                        stdout=open(tmp / "host", "w"), stderr=subprocess.STDOUT)
try:
    check(tdb("trace", f"{NAME}_plugin", "CALL_OUT")[0] != 0, "before: tdb does not know its node")
    check(start() == 0 and (pid() or 0) > 0, "StartChild starts it")
    time.sleep(1.5)
    check(f"--tipc={NAME}_plugin={int(TYPE, 0):#010X}:{ID}".replace("0X", "0x")
          in Path(f"/proc/{pid()}/cmdline").read_text(), "it gets its node's address")
    check("STATION=Radio Paradise" in Path(f"/proc/{pid()}/environ").read_text(), "it gets its environment")
    host.stdin.write(f"load {WS}/bazel-bin/apps/{CAMEL}View/library/lib{CAMEL}View.so {ID}\n")
    host.stdin.flush()

    rc, out = tdb("trace", f"{NAME}_plugin", "CALL_OUT")
    check(rc == 0, "tdb trace reaches its node by name: " + out.strip())
    check(tdb("loglevel", NAME, "debug")[0] == 0, "so does tdb loglevel, by the process's name")
    got = records("--proto", str(WS / "proto"))
    check(len(got) == 3 and all(r["src"] == f"{NAME}_plugin" and (r["content"] or {}).get("sent") for r in got),
          f"tdb --proto decodes its messages: {[(r['msg_type'], r['content']) for r in got[:1]]}")
    got = records()
    check(len(got) == 3 and not any(r["content"] for r in got), "without its folder they stay undecoded")

    old = pid()
    os.kill(old, signal.SIGKILL)
    time.sleep(4)
    check(pid() not in (None, old, 0, -1) and len(records("--proto", str(WS / "proto"))) == 3,
          "after a crash it is back, with address, environment and tracing")
    check("STATION=Radio Paradise" in Path(f"/proc/{pid()}/environ").read_text(), "the same environment")

    client.stop()
    sup.terminate()
    check(sup.wait(10) == 0, "the supervisor ends")
    check(f"forgetting the children added at run time: {NAME}" in (tmp / "log").read_text(), "and says what it forgets")
    sup, client = supervisor()
    check(pid() is None and call("RestartChild", name=NAME) == 1, "a new supervisor does not know it (status 1)")
    check(start() == 0 and start() == 5, "added again: 0, and 5 when it is there already")
    client.probe.call(client._target, "TerminateChild", timeout=5.0, name=NAME, no_restart=True)
    time.sleep(0.5)
    check(call("DeleteChild", name=NAME) == 0 and tdb("trace", f"{NAME}_plugin", "CALL_OUT")[0] != 0,
          "deleted: tdb does not know its node any more")
finally:
    for p in (host, sup):
        if p.poll() is None:
            p.kill()
    client.stop()
    if failures:
        print((tmp / "log").read_text()[-3500:], (tmp / "host").read_text()[-1500:], sep="\n--- host\n")
if not failures:
    shutil.rmtree(tmp)
print("FAIL" if failures else "PASS")
sys.exit(1 if failures else 0)
