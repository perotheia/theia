#!/usr/bin/env python3
"""The supervisor boots State Management: the real supervisor starts the real sm.

Needs no running stack. In a private namespace, one case per call:

  unshare -Urn sh -c 'ip link set lo up && \\
      python platform/supervisor/test/sm_boot.py SUPERVISOR SM [PHM]'

Without PHM: sm reaches RUNNING, and again after sm was killed (~5 s).
With PHM, which here comes up only after 33 s: sm is DEGRADED, then RUNNING (~40 s).
"""
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "artheia"))
from artheia.gen_server.probe import ArtheiaContext  # noqa: E402

OFF, STARTING, RUNNING, DEGRADED = range(4)
SUP, SM = (os.path.abspath(a) for a in sys.argv[1:3])
LATE = os.path.abspath(sys.argv[3]) if len(sys.argv) > 3 else None
fails = 0


def worker(name, argv, nodes=(), **kw):
    return dict(name=name, type="worker", restart="permanent", shutdown=2000,
                start_cmd=argv, nodes=list(nodes), **kw)


def node(name, addr):
    return dict(name=name, reporting=True, tipc_type=addr, tipc_instance="0")


def main():
    tmp = Path(tempfile.mkdtemp(prefix="sm-boot."))
    children = [
        worker("sm", [SM], [node("sm_daemon", "0x8001000D"), node("sm_gate", "0x8001001D"),
                            node("fg_sm", "0x8001003D"), node("fg_gate", "0x8001004D")]),
        # Ran and ended well: done, not missing.
        dict(worker("once", ["/bin/true"]), restart="transient"),
        # Not booted on this machine: not missing either.
        worker("optional", ["/bin/sleep", "1000"], run_on_start=False),
    ]
    if LATE:               # a running process at once, but no beat before 33 s
        children.append(worker("slow", ["/bin/sh", "-c", f"sleep 33; exec {LATE}"],
                               [node("phm_fsm", "0x80010065")]))
    (tmp / "executor.json").write_text(json.dumps(dict(
        name="root", machine="m", strategy="one_for_one", max_restarts=5, max_seconds=5,
        children=children)))
    env = dict(os.environ, THEIA_SUPERVISOR_MANIFEST=str(tmp / "executor.json"),
               THEIA_INSTALL_DIR=str(tmp), THEIA_ROOT_DIR=str(tmp), THEIA_LOGGER="stderr")
    log = open(tmp / "sup.log", "w")
    sup = subprocess.Popen([SUP], stdout=log, stderr=log, env=env, cwd=tmp)
    ctx = ArtheiaContext(str(REPO / "system/services/sm/package.art"),
                         proto_root=str(REPO / "platform/proto"))
    probe = ctx.probe("SmTester").start()

    def state():
        nonlocal probe
        try:
            return int(probe.call("SmDaemon", "GetState", timeout=1).get("state") or 0)
        except Exception:      # sm is not up now, or this connection is to a dead sm
            probe.stop()
            probe = ctx.probe("SmTester").start()
            return None

    def reach(want, seconds, what):
        global fails
        t0, got = time.time(), None
        while time.time() - t0 < seconds:
            got = state()
            if got == want:
                break
            time.sleep(0.2)
        print("ok  " if got == want else "FAIL", "-", what,
              f"(state {got}, want {want}, {time.time() - t0:.1f} s)", flush=True)
        fails += got != want

    def count(text):
        return len(re.findall(re.escape(text), (tmp / "sup.log").read_text()))

    def check(ok, what):
        global fails
        print("ok  " if ok else "FAIL", "-", what, flush=True)
        fails += not ok

    def child(name):
        out = subprocess.run(["pgrep", "-P", str(sup.pid), "-f", name],
                             capture_output=True, text=True).stdout.split()
        return int(out[0]) if out else None

    try:
        if not LATE:
            reach(RUNNING, 8, "sm is RUNNING, nobody but the supervisor told it")
            old = child(SM)
            os.kill(old, signal.SIGKILL)
            time.sleep(0.5)
            reach(RUNNING, 8, "sm was killed: the new process is RUNNING again")
            check(child(SM) not in (None, old), "it is a new process")
            time.sleep(3)
            check(count("sm: SystemBoot sent") == 2 and count("sm: StartupComplete sent") == 2,
                  "each sm process was told once")
        else:
            reach(STARTING, 8, "a component does not beat: sm waits in STARTING")
            reach(DEGRADED, 34, "30 s later sm is DEGRADED")
            time.sleep(2)
            check(count("still waiting for slow") == 1, "the log names the component")
            reach(RUNNING, 10, "it came up late: sm is RUNNING")
    finally:
        probe.stop()
        sup.terminate()
        try:
            sup.wait(10)
        except subprocess.TimeoutExpired:
            sup.kill()
        if fails:
            print((tmp / "sup.log").read_text()[-6000:])
    print("FAILED" if fails else "PASSED")
    return bool(fails)


if __name__ == "__main__":
    sys.exit(main())
