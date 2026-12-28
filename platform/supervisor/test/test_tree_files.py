#!/usr/bin/env python3
"""Live: theia-tree and tdb against a supervisor with a folder of the tree's files.

  test_tree_files.py SUPERVISOR THEIA_TREE

Needs AF_TIPC, artheia on the path. Not under `unshare -U`: there the programs of root belong to
nobody and are refused. The supervisor of the test is a machine of its own (instance 700 + ...).
"""
import contextlib
import io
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
from tdb.tdb_commands import cmd_ps  # noqa: E402

SUPERVISOR, TREE = (str(Path(a).resolve()) for a in sys.argv[1:3])
INSTANCE = 700 + os.getpid() % 200
failures = 0


def check(ok, what):
    global failures
    print(("ok   " if ok else "FAIL ") + "- " + what, flush=True)
    failures += not ok


def group(name, version, *cmd, more=None):
    child = {"name": "w_" + name, "type": "worker", "restart": "permanent", "shutdown": 1000, "start_cmd": list(cmd)}
    return {"name": name, "version": version, "strategy": "one_for_one", "max_restarts": 3, "max_seconds": 5,
            "children": [child, *(more or [])]}


d = Path(tempfile.mkdtemp(prefix="tree_files_"))
folder = d / "tree.d"
folder.mkdir(mode=0o755)
folder.chmod(0o755)


def lay(name, content):
    p = folder / f"{name}.json"
    p.write_text(content if isinstance(content, str) else json.dumps(content))
    p.chmod(0o644)


base = {"name": "root", "machine": "m", "strategy": "one_for_one", "max_restarts": 3, "max_seconds": 5,
        "children": [{"name": "services_sup", "strategy": "one_for_one", "max_restarts": 3, "max_seconds": 5,
                      "children": [{"name": "steady", "type": "worker", "restart": "permanent", "shutdown": 1000,
                                    "start_cmd": ["/bin/sleep", "1000"]}]}]}
(d / "executor.json").write_text(json.dumps(base))
env = {**os.environ, "THEIA_SUPERVISOR_MANIFEST": str(d / "executor.json"), "THEIA_INSTALL_DIR": str(d),
       "THEIA_ROOT_DIR": str(d), "THEIA_TREE_DIR": str(folder), "THEIA_MACHINE_INSTANCE": str(INSTANCE)}


def supervisor():
    out = open(d / "log", "a")
    p = subprocess.Popen([SUPERVISOR], env=env, cwd=d, stdout=out, stderr=out)
    time.sleep(1.5)
    return p


def tree(*args):
    r = subprocess.run([TREE, *args], env=env, capture_output=True, text=True, timeout=60)
    return r.returncode, (r.stdout + r.stderr).strip()


def pid(name):
    return next((r.pid for r in client.get_tree()["children"] if r.name == name), None)


check(tree("list")[0] == 3, "no supervisor: 3")
check(tree("reload", "--check")[0] == 2, "wrong use: 2")
lay("radio", group("radio", "1.0", "/bin/sleep", "1000"))
sup = supervisor()
client = SupervisorClient.from_workspace(ROOT, instance=INSTANCE)
try:
    steady, radio = pid("steady"), pid("w_radio")
    check(steady > 0 and radio > 0, "the base tree and the file's group run from the start")
    check(tree("list") == (0, "taken     radio.json 1.0"), "list: " + tree("list")[1])

    # Watched until its third new start, beside everything that follows.
    lay("restless", group("restless", "1", "/bin/sh", "-c", "sleep 4"))
    restless = subprocess.Popen([TREE, "reload", "--check", "restless"], env=env, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True)
    while (pid("w_restless") or 0) <= 0:     # its reload is done; the next files are not its own
        time.sleep(0.1)

    lay("video", group("video", "2.0", "/bin/sleep", "1000"))
    t = time.monotonic()
    rc, out = tree("reload", "--check", "video")
    dt = time.monotonic() - t
    check(rc == 0 and "started   video.json 2.0" in out and "video 2.0 runs" in out and dt >= 10,
          f"a new file, watched for {dt:.0f} s: {out!r}")
    check((pid("steady"), pid("w_radio")) == (steady, radio), "nobody else was touched")

    # A task that runs once, started again when a device comes (a udev rule's call).
    once = group("once", "1", "/bin/sh", "-c", f"echo x >> {d}/once")
    once["children"][0]["restart"] = "temporary"
    lay("once", once)
    tree("reload")
    time.sleep(1)
    check((d / "once").read_text() == "x\n", "a temporary child ran once")
    rc, out = tree("restart", "w_once")
    time.sleep(1)
    check(rc == 0 and (d / "once").read_text() == "x\nx\n", f"restart: it ran again: {out!r}")
    check(tree("restart", "nobody")[0] == 1 and tree("restart")[0] == 2, "restart of no child: 1; without a name: 2")
    (folder / "once.json").unlink()
    tree("reload")

    video = pid("w_video")
    rc, out = tree("reload", "--check", "video")
    check(rc == 0 and pid("w_video") not in (video, 0, None) and pid("w_radio") == radio,
          "the same file with --check: its group is started anew, for its programs may be new")

    lay("video", group("video", "2.1", "/bin/false"))
    t = time.monotonic()
    rc, out = tree("reload", "--check", "video")
    check(rc == 1 and "given up" in out and time.monotonic() - t < 10, f"a program that ends at once: {out!r}")
    check((pid("steady"), pid("w_radio")) == (steady, radio) and sup.poll() is None, "it took nobody with it")

    lay("video", group("video", "2.3", "/nowhere/video"))
    rc, out = tree("reload", "--check", "video")
    check(rc == 1 and "REFUSED   video.json 2.3" in out and pid("w_video") is None, f"a missing program: {out!r}")
    with contextlib.redirect_stdout(io.StringIO()) as ps:
        cmd_ps([], client, None)
    check("video.json 2.3  REFUSED: " in ps.getvalue() and "radio.json 1.0" in ps.getvalue(), "tdb ps says it")

    lay("video", group("video", "2.4", "/bin/sleep", "1000"))
    tree("reload")
    video = pid("w_video")
    (folder / "video.json").unlink()
    rc, out = tree("reload")
    check(rc == 0 and "removed   video.json" in out and pid("w_video") is None and not Path(f"/proc/{video}").exists(),
          "the file goes: its group is stopped and out of the tree")
    check(tree("reload", "--check", "video")[0] == 1, "--check of a file that is not there: 1")

    out = restless.communicate(timeout=40)[0].strip()
    check(restless.returncode == 1 and "was started again 3 times" in out, f"one that ends every 4 s: {out.splitlines()[-1]!r}")
    (folder / "restless.json").unlink()
    tree("reload")

    # A board under load: the supervisor gives no answer for longer than one question waits.
    lay("late", group("late", "1", "/bin/sleep", "1000"))
    late = subprocess.Popen([TREE, "reload", "--check", "late"], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    while (pid("w_late") or 0) <= 0:
        time.sleep(0.1)
    time.sleep(1)
    sup.send_signal(signal.SIGSTOP)
    time.sleep(13)
    sup.send_signal(signal.SIGCONT)
    out = late.communicate(timeout=40)[0].strip()
    check(late.returncode == 0 and "late 1 runs" in out, f"a supervisor that is silent for 13 s: {out!r}")

    lay("late", group("late", "2", "/bin/sleep", "1000"))
    late = subprocess.Popen([TREE, "reload", "--check", "late"], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    time.sleep(2)
    t = time.monotonic()
    sup.send_signal(signal.SIGKILL)
    sup.wait()
    out = late.communicate(timeout=40)[0].strip()
    check(late.returncode == 3 and time.monotonic() - t < 15, f"one that is killed meanwhile, told after {time.monotonic() - t:.0f} s: {out!r}")
    (folder / "late.json").unlink()
    time.sleep(1)
    sup = supervisor()
    client.stop()
    client = SupervisorClient.from_workspace(ROOT, instance=INSTANCE)
    check((pid("w_radio") or 0) > 0 and pid("w_radio") != radio and pid("w_video") is None,
          "killed and started anew: the tree of the files")
    check(str(folder) in (d / "log").read_text(), "the log names the folder that is not the default")
    rc, out = tree("check", str(d / "executor.json"), str(folder))
    check((rc, out) == (0, "taken     radio.json 1.0"), "check of a folder: " + out)
    lay("bad", "{")
    check(tree("check", str(d / "executor.json"), str(folder))[0] == 1, "check with a bad file: 1")
    check(tree("check", str(d / "executor.json"), str(d / "nowhere"))[0] == 1, "check of a folder that is not there: 1, not good")
    # A child of another user, and a supervisor without cap_kill: refused at its start, not hung at its stop.
    if os.geteuid() != 0:
        (folder / "bad.json").unlink()
        stranger = group("nobody", "1", "/bin/sleep", "1000")
        stranger["children"][0]["user"] = "nobody"
        lay("nobody", stranger)
        tree("reload")
        time.sleep(1)
        log = (d / "log").read_text()
        check((pid("w_nobody") or 0) <= 0 and "w_nobody is not started" in log and "no cap_kill" in log,
              "a child of another user is not started by a supervisor without cap_kill")
        check((pid("w_radio") or 0) > 0, "the others go on")
finally:
    if sup.poll() is None:
        sup.terminate()
        sup.wait(10)
    client.stop()
    if failures:
        print((d / "log").read_text()[-3000:])
print("FAIL" if failures else "PASS")
sys.exit(1 if failures else 0)
