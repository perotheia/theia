#!/usr/bin/env python3
"""Live smoke: StartChild starts what the manifest declares and nothing else; held, crashed, deleted.

  test_runtime_child.py <supervisor binary>

Needs AF_TIPC, artheia on the path. Runs its own supervisor on a two-branch
manifest; start it under `unshare -Urn` so its addresses meet no other stack.
"""
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tools"))
from tdb.tdb_client import SupervisorClient  # noqa: E402

failures = 0


def check(ok, what):
    global failures
    print(("ok   " if ok else "FAIL ") + "- " + what, flush=True)
    failures += not ok


def sup(name, *children):
    return {"name": name, "strategy": "one_for_one", "max_restarts": 3, "max_seconds": 5,
            "children": list(children)}


def main(binary):
    d = tempfile.mkdtemp()
    steady = {"name": "steady", "type": "worker", "restart": "permanent", "shutdown": 1000,
              "start_cmd": ["/bin/sleep", "1000"]}
    def late(name, *cmd, restart="permanent", shutdown=1000):
        return {"name": name, "type": "worker", "restart": restart, "shutdown": shutdown,
                "run_on_start": False, "start_cmd": list(cmd)}
    tree = sup("root", sup("services_sup", steady), sup("app_sup",
        late("declared", "/bin/sleep", "1000"),
        late("once", "/bin/sleep", "1000", restart="temporary"),
        # It ignores SIGTERM, so its own shutdown time decides.
        late("stubborn", "/bin/sh", "-c", "trap '' TERM; while :; do sleep 0.1; done", shutdown=300),
        late("looper", "/bin/sh", "-c", "sleep 0.1; exit 1")))
    marker = Path(d, "ran")
    Path(d, "executor.json").write_text(json.dumps({**tree, "machine": "m"}))
    log = open(Path(d, "log"), "w")
    proc = subprocess.Popen([binary], stdout=log, stderr=log, env={
        **os.environ, "THEIA_SUPERVISOR_MANIFEST": d + "/executor.json",
        "THEIA_INSTALL_DIR": d, "THEIA_ROOT_DIR": d})
    time.sleep(1)
    c = SupervisorClient.from_workspace(ROOT)

    def call(op, **kw):
        return int(c.probe.call(c._target, op, timeout=5.0, **kw).get("status") or 0)

    def start(name, *cmd):
        return call("StartChild", spec=dict(name=name, parent_supervisor="app_sup", type=0, start_cmd=list(cmd)))

    def pid(name):
        rows = [r for r in c.get_tree()["children"] if r.name == name]
        return rows[0].pid if rows else None

    def crash(name):
        os.kill(pid(name), signal.SIGKILL)
        time.sleep(0.7)

    try:
        p0 = pid("steady")
        check(start("stranger", "/bin/sh", "-c", f"touch {marker}; sleep 1000") == 7, "a child that is not declared is refused")
        check(pid("stranger") is None, "it is not in the tree")
        check(pid("declared") <= 0, "run_on_start=false: declared, not started at boot")
        check(start("declared", "/bin/sh", "-c", f"touch {marker}; sleep 1000") == 0 and pid("declared") > 0,
              "StartChild starts a declared child")
        check(Path(f"/proc/{pid('declared')}/cmdline").read_bytes().split(b"\0")[0] == b"/bin/sleep",
              "it runs its own command, not the message's")
        time.sleep(0.5)
        check(not marker.exists(), "no command of a message has run")
        check(start("declared") == 5, "one that runs is not started again")
        p = pid("declared")
        crash("declared")
        check(pid("declared") not in (p, 0, -1), "permanent: restarted after a crash")

        for op in ("RestartChild", "StartChild"):
            call("TerminateChild", name="declared", no_restart=True)
            time.sleep(0.3)
            check(pid("declared") <= 0, "TerminateChild(no_restart) holds it down")
            check((call(op, name="declared", no_restart=False) if op == "RestartChild"
                   else start("declared")) == 0, op + " starts the held child")
            p = pid("declared")
            crash("declared")
            check(pid("declared") not in (p, 0, -1), op + " cleared the hold: restarted after a crash")
            time.sleep(5)    # an empty restart window for the next round

        check(call("DeleteChild", name="declared") == 4, "a running child cannot be deleted")
        call("TerminateChild", name="declared", no_restart=True)
        time.sleep(0.3)
        check(call("DeleteChild", name="declared") == 0 and pid("declared") is None, "a stopped child is deleted")

        check(start("once") == 0, "a temporary child starts")
        crash("once")
        check(pid("once") <= 0, "temporary: stays down after a crash, still listed")

        start("stubborn")
        time.sleep(0.3)
        t = time.monotonic()
        call("TerminateChild", name="stubborn", no_restart=True)
        dt = time.monotonic() - t
        check(dt < 1.5, "the given shutdown time (0.3 s) is used: stopped in %.1f s" % dt)
        check(pid("steady") == p0 and proc.poll() is None, "the other children were not touched")

        start("looper")
        try:
            rc = proc.wait(10)
        except subprocess.TimeoutExpired:
            rc = None
        check(rc == 1, "a permanent child over the budget ends the supervisor, as for any child (exit %s)" % rc)
    finally:
        if proc.poll() is None:
            proc.kill()
        c.stop()
        if failures:
            print(Path(d, "log").read_text()[-3000:])
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
