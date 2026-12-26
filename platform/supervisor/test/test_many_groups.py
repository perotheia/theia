#!/usr/bin/env python3
"""Live: an update of the application starts all of a board's groups anew at the same moment.

  test_many_groups.py SUPERVISOR THEIA_TREE HANG_NODE [ROUNDS [SECONDS]]

SECONDS: between one group and the next, for a supervisor that cannot bear them at once.
Twelve programs with a heartbeat, one each second as on a board, stand in the base tree, and ten groups come from the tree's files. Each
group's program does not end on SIGTERM, so each new start holds the supervisor for a second. All ten
must run afterwards, nobody of the twelve may be ended for it, and the supervisor stays the same process.
Needs AF_TIPC. The supervisor of the test is a machine of its own (instance 700 + ...).
"""
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

SUPERVISOR, TREE, NODE = (str(Path(a).resolve()) for a in sys.argv[1:4])
ROUNDS = int(sys.argv[4]) if len(sys.argv) > 4 else 1
APART = float(sys.argv[5]) if len(sys.argv) > 5 else 0
STEADY, GROUPS = 12, 10
failures = 0


def check(ok, what):
    global failures
    print(("ok   " if ok else "FAIL ") + "- " + what, flush=True)
    failures += not ok


def worker(name, *cmd):
    return {"name": name, "type": "worker", "restart": "permanent", "shutdown": 1000, "start_cmd": list(cmd)}


d = Path(tempfile.mkdtemp(prefix="many_groups_"))
folder = d / "tree.d"
folder.mkdir()
folder.chmod(0o755)
limits = {"strategy": "one_for_one", "max_restarts": 3, "max_seconds": 5}
base = {"name": "root", "machine": "m", **limits, "children": [
    {"name": "services_sup", **limits, "children": [worker(f"calm{i}", NODE, f"calm{i}", "0", "1000") for i in range(STEADY)]}]}
(d / "executor.json").write_text(json.dumps(base))
names = [f"g{i}" for i in range(GROUPS)]
for n in names:
    f = folder / f"{n}.json"
    slow = worker("w_" + n, "/bin/sh", "-c", 'trap "" TERM; while :; do sleep 0.2; done')
    f.write_text(json.dumps({"name": n, "version": "1", "strategy": "one_for_all", "max_restarts": 3, "max_seconds": 5, "children": [slow]}))
    f.chmod(0o644)
instance = str(700 + os.getpid() % 200)
env = {**os.environ, "THEIA_PG_SUPERVISOR_INSTANCE": instance, "THEIA_SUPERVISOR_MANIFEST": str(d / "executor.json"), "THEIA_INSTALL_DIR": str(d), "THEIA_ROOT_DIR": str(d),
       "THEIA_TREE_DIR": str(folder), "THEIA_MACHINE_INSTANCE": instance, "THEIA_LOGGER": "stderr"}
log = d / "log"
with open(log, "a") as out:
    sup = subprocess.Popen([SUPERVISOR], env=env, cwd=d, stdout=out, stderr=out)
try:
    until = time.monotonic() + 20
    while log.read_text().count(" started pid=") < STEADY and time.monotonic() < until:
        time.sleep(0.2)
    check(log.read_text().count(" started pid=") == STEADY, f"{STEADY} programs with a heartbeat run")
    time.sleep(4)           # each has been heard
    for r in range(ROUNDS):
        t = time.monotonic()
        asked = {}
        for n in names:
            asked[n] = subprocess.Popen([TREE, "reload", "--check", n], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            time.sleep(APART)
        said = {n: p.communicate(timeout=240)[0].strip().splitlines()[-1:] for n, p in asked.items()}
        bad = {n: said[n] for n, p in asked.items() if p.returncode}
        check(not bad, f"all {GROUPS} groups started anew {f'{APART:g} s apart' if APART else 'at once'} run, after {time.monotonic() - t:.0f} s" + (f": {bad}" if bad else ""))
        time.sleep(4)       # what the wait made late would be judged now
        text = log.read_text()
        check(text.count(" started pid=") == STEADY and "missed heartbeats" not in text, "nobody else was ended for it")
        check(sup.poll() is None, "the supervisor is the same process")
        if failures:
            break
    if not failures:        # the heartbeats are heard at all: one that is silent alone is replaced
        first = int(log.read_text().split(" started pid=", 1)[1].split()[0])
        os.kill(first, signal.SIGSTOP)
        until = time.monotonic() + 10
        while "missed heartbeats" not in log.read_text() and time.monotonic() < until:
            time.sleep(0.2)
        check("missed heartbeats" in log.read_text(), "one that is silent alone is replaced")
        os.kill(first, signal.SIGCONT)
finally:
    if sup.poll() is None:
        sup.terminate()
        try:
            sup.wait(20)
        except subprocess.TimeoutExpired:
            sup.kill()
    if failures:
        print("\n".join(line for line in log.read_text().splitlines() if "WARN" in line or "ERROR" in line)[-3000:])
print("FAIL" if failures else "PASS")
sys.exit(1 if failures else 0)
