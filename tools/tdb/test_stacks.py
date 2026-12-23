#!/usr/bin/env python3
"""tdb's trace, loglevel, tracecat and logcat reach the stack that -i names.

Needs no running stack. In a private namespace, ~30 s:

  unshare -Urn python tools/tdb/test_stacks.py SUPERVISOR LOG SM

Two isolated stacks (0 and 7) side by side; then machine 1 of a rig, whose nodes join
the process groups of supervisor 0. The real supervisor starts the real log and sm.
"""
import atexit
import json
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(REPO / "tools/tdb"), str(REPO / "artheia")]
from tdb_client import SupervisorClient  # noqa: E402

SUP, LOG, SM = (os.path.abspath(a) for a in sys.argv[1:4])
# Unequal on purpose: when one stack's node gets both stacks' pushes and two collectors
# share an address, the records split evenly, and equal counts would look right.
PUSHES = {0: 2, 7: 8, 1: 5}
tmp = Path(tempfile.mkdtemp(prefix="tdb-stacks."))
fails = 0


def check(ok, what):
    global fails
    print(("ok   - " if ok else "FAIL - ") + what, flush=True)
    fails += not ok


def clean_env(**kw):
    env = {k: v for k, v in os.environ.items()
           if k not in ("THEIA_PG_SUPERVISOR_INSTANCE", "THEIA_MACHINE_INSTANCE", "THEIA_TRACE")}
    return dict(env, PYTHONUNBUFFERED="1", **kw)


def worker(name, argv, *nodes, **env):
    return dict(env=env, name=name, type="worker", restart="permanent", shutdown=1000, start_cmd=[argv],
                nodes=[dict(name=n, reporting=True, tipc_type=a, tipc_instance="0") for n, a in nodes])


def stack(name, n, isolated, nodes=True):
    d = tmp / name
    d.mkdir()
    children = [worker("sm", SM, ("sm_daemon", "0x8001000D"), ("sm_gate", "0x8001001D"),
                       ("fg_sm", "0x8001003D"), ("fg_gate", "0x8001004D"),
                       THEIA_LOGGER=f"file:{d}/sm.log")]
    if not nodes:
        children = []
    else:
        children.append(worker("log", LOG, ("log_daemon", "0x80010003"), ("log_pump", "0x80010023"),
                               ("trace_pump", "0x80010013")))
    (d / "executor.json").write_text(json.dumps(dict(
        name="root", machine=name, strategy="one_for_one", max_restarts=5, max_seconds=5,
        children=children)))
    env = clean_env(THEIA_SUPERVISOR_MANIFEST=str(d / "executor.json"), THEIA_INSTALL_DIR=str(d),
                    THEIA_ROOT_DIR=str(d), THEIA_LOGGER="stderr", THEIA_MACHINE_INSTANCE=str(n))
    if isolated and n:
        env["THEIA_PG_SUPERVISOR_INSTANCE"] = str(n)
    argv = [SUP] + ([f"--tipc=supervisor_ctl=:{n}"] if n else [])
    p = subprocess.Popen(argv, env=env, cwd=d, stdout=open(d / "sup.log", "w"),
                         stderr=subprocess.STDOUT)
    started.append(p)
    return p


def tdb(n, *args, **kw):
    return subprocess.Popen([sys.executable, str(REPO / "tools/tdb/tdb.py"), "-i", str(n), *args],
                            env=clean_env(), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, **kw)


class Follow:
    """A tracecat or logcat that has joined its group."""

    def __init__(self, n, cmd):
        self.path = tmp / f"{cmd}-{n}-{time.monotonic_ns()}"
        with open(self.path, "w") as f:
            self.p = subprocess.Popen(
                [sys.executable, str(REPO / "tools/tdb/tdb.py"), "-i", str(n), cmd],
                env=clean_env(), stdout=f, stderr=subprocess.STDOUT)
        started.append(self.p)

    def text(self):
        return self.path.read_text()

    def ready(self):
        wait(lambda: "Ctrl-C" in self.text() or self.p.poll() is not None, 40)
        time.sleep(1.5)   # the pump learns of its new member

    def stop(self):
        self.p.terminate()
        self.p.wait(10)
        return self.text()


def wait(cond, seconds):
    end = time.monotonic() + seconds
    while not cond() and time.monotonic() < end:
        time.sleep(0.05)


def loglevel(n, level):
    # One client per stack: every start of tdb parses the whole model (seconds).
    if n not in clients:
        clients[n] = SupervisorClient.from_workspace(REPO, instance=n)
    return clients[n].configure_log_level(target_node="fg_gate", level=level, timeout=10)


clients = {}


def pushes(text):
    return len(re.findall(r"fg_gate CAST_IN platform_runtime_LogLevelPush", text))


def traced(instances):
    """In each stack: tracecat, trace fg_gate, then PUSHES[stack] log-level pushes to it."""
    cats = {n: Follow(n, "tracecat") for n in instances}
    for c in cats.values():
        c.ready()
    replies = {n: tdb(n, "trace", "fg_gate", "CAST_IN") for n in instances}
    replies = {n: p.communicate(timeout=40)[0] for n, p in replies.items()}
    for i in range(max(PUSHES[n] for n in instances)):
        for n in instances:
            if i < PUSHES[n]:
                loglevel(n, "debug" if i % 2 else "info")
    wait(lambda: all(pushes(c.text()) >= PUSHES[n] for n, c in cats.items()), 5)
    time.sleep(0.5)       # and none too many
    return replies, {n: c.stop() for n, c in cats.items()}


def cleanup():
    for p in started:
        if p.poll() is None:
            p.terminate()      # a supervisor ends its children


started = []
atexit.register(cleanup)


def stop(*sups):
    for s in sups:
        s.terminate()
    for s in sups:
        s.wait(20)


sups = [stack("zero", 0, True), stack("seven", 7, True)]
time.sleep(3)
replies, seen = traced([0, 7])
for n in (0, 7):
    check("applied" in replies[n], f"stack {n}: {replies[n].strip()}")
    check(pushes(seen[n]) == PUSHES[n],
          f"stack {n}: {pushes(seen[n])} records in its tracecat, expected {PUSHES[n]}")
    if pushes(seen[n]) != PUSHES[n]:
        print(seen[n][-1500:])
gone = tdb(7, "trace", "nobody", "CAST_IN").communicate(timeout=40)[0]
check("FAILED" in gone, f"an unknown node: {gone.strip()}")
cats = {n: Follow(n, "logcat") for n in (0, 7)}
for c in cats.values():
    c.ready()
loglevel(7, "debug")
wait(lambda: "log level -> debug" in cats[7].text(), 5)
text = {n: c.stop() for n, c in cats.items()}
check("log level -> debug" in text[7], "logcat -i 7 shows a line of stack 7")
check("following" in text[0] and "log level -> debug" not in text[0], "and stack 0's does not")
if "log level -> debug" not in text[7]:
    print(text[7][-1500:], (tmp / "seven/sup.log").read_text()[-1500:])
stop(*sups)

sups = [stack("central", 0, False, nodes=False), stack("compute", 1, False)]
time.sleep(3)
replies, seen = traced([1])
check(pushes(seen[1]) == PUSHES[1],
      f"machine 1 of a rig: {pushes(seen[1])} records, expected {PUSHES[1]}")
if pushes(seen[1]) != PUSHES[1]:
    print(replies[1], seen[1][-1500:])
stop(*sups)
print("logs in", tmp)
sys.exit(1 if fails else 0)
