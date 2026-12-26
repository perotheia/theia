#!/usr/bin/env python3
"""Live: theia-update over small boards in temporary folders, each with a real supervisor.

  [PER=…/per] [UCM=…/ucm UCM_TRY=…/ucm-try] test_theia_update.py SUPERVISOR THEIA_UPDATE [NAME ...]
  without PER the cases of the shared store are left out, without UCM those of UCM itself

Needs AF_TIPC. Every case has a board of its own (a machine number of its own), and they run side by side.
"""
import io
import json
import os
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import traceback
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

SUPERVISOR, UPDATE = (str(Path(a).resolve()) for a in sys.argv[1:3])
TOP = Path(tempfile.mkdtemp(prefix="theia_update_"))
STORE_TRY = str(Path(UPDATE).with_name("store-try"))
MODULES = Path(__file__).resolve().parents[1] / "modules"
BASE = 1000 + os.getpid() % 500 * 100
lock = threading.Lock()
failures, passed, number = [], 0, 0
SLEEP = Path("/bin/sleep").resolve().read_bytes()


def tree(*programs, machine="m", **more):
    """executor.json: a child per name, the program bin/NAME."""
    kids = [{"name": n, "type": "worker", "restart": "permanent", "shutdown": 1000, "start_cmd": [f"bin/{n}", "1000"]}
            for n in programs]
    return {"name": "root", "machine": machine, "strategy": "one_for_one", "max_restarts": 3, "max_seconds": 5,
            "children": [{"name": "apps_sup", "strategy": "one_for_one", "max_restarts": 3, "max_seconds": 5,
                          "on_limit": "stop_group", "children": kids, **more}]}


def archive(path, files, mode=0o755, extra=()):
    with tarfile.open(path, "w:gz") as t:
        for name, content in files.items():
            data = json.dumps(content).encode() if isinstance(content, dict) else \
                content.encode() if isinstance(content, str) else content
            m = tarfile.TarInfo(name)
            m.size, m.mode = len(data), mode
            t.addfile(m, io.BytesIO(data))
        for m in extra:
            t.addfile(m)


class Board:
    def __init__(self, name):
        global number
        with lock:
            number += 1
            self.n = BASE + number
        self.d = TOP / name.replace(" ", "_")
        self.root, self.state = self.d / "theia", self.d / "state"
        (self.root / "bin").mkdir(parents=True)
        (self.root / "config").mkdir()
        (self.root / "releases").mkdir()
        (self.d / "tree.d").mkdir()
        os.link(TOP / "supervisor", self.root / "bin/supervisor")
        self.program(self.root / "bin/com")
        (self.root / "config/executor.json").write_text(json.dumps(tree("com")))
        (self.root / "config/machine_instance").write_text(str(self.n))
        run = self.root / "bin/theia-run"
        run.write_text(f"#!/bin/sh\nexport THEIA_SUPERVISOR_MANIFEST={self.root}/current/config/executor.json "
                       f"THEIA_INSTALL_DIR={self.root}/current THEIA_TREE_DIR={self.d}/tree.d "
                       f"THEIA_MACHINE_INSTANCE={self.n}\ncd {self.root}/current && exec {self.root}/bin/supervisor\n")
        run.chmod(0o755)
        self.env = {**os.environ, "THEIA_ROOT": str(self.root), "THEIA_UPDATE_DIR": str(self.state),
                    "THEIA_OTA_HEALTH_WAIT_S": "12", "THEIA_OTA_APP_STABLE_S": "2"}
        self.env.pop("THEIA_MACHINE_INSTANCE", None)
        self.out, self.rc, self.tree = "", 0, None
        self.call("first", "runtime-1.0")
        assert self.rc == 0, self.out

    @staticmethod
    def program(path, content=SLEEP):
        path.write_bytes(content if isinstance(content, bytes) else content.encode())
        path.chmod(0o755)

    def start(self):
        subprocess.Popen([self.root / "bin/theia-run"], stdout=open(self.d / "log", "a"), stderr=subprocess.STDOUT,
                         start_new_session=True)
        end = time.monotonic() + 10
        while self.runs("com") is None:
            assert time.monotonic() < end, "the board's own services do not start"
            time.sleep(0.1)

    def stop(self):
        for p in self.processes():
            try:
                os.kill(p, signal.SIGKILL)
            except ProcessLookupError:
                pass

    def processes(self):
        out = {}
        for p in Path("/proc").iterdir():
            if p.name.isdigit():
                try:
                    exe = os.readlink(p / "exe")
                except OSError:
                    continue
                if exe.startswith(str(self.root) + "/"):
                    out[int(p.name)] = exe[len(str(self.root)) + 1:]
        return out

    def runs(self, name):
        """The folder that NAME's process was started from."""
        return next((e.rsplit("/bin/", 1)[0] if "/bin/" in e else "" for e in self.processes().values()
                     if e.endswith("bin/" + name)), None)

    def supervisor(self):
        return next((p for p, e in self.processes().items() if e == "bin/supervisor"), None)

    def call(self, *args, **env):
        r = subprocess.run([UPDATE, *map(str, args)], env={**self.env, **env}, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True, timeout=120)
        self.out, self.rc = r.stdout, r.returncode
        with open(self.d / "calls", "a") as f:
            f.write(f"$ {args} {env}\n{r.stdout}-> {r.returncode}\n")
        return r.returncode

    def package(self, version, files=None, kind="theia-swp", name="p.tar.gz", raw=None, **more):
        self.kind = kind
        self.tree = self.d / f"payload{time.monotonic_ns()}"
        (self.tree / "files").mkdir(parents=True)
        (self.tree / "files/version.txt").write_text(version + "\n")
        if raw is not None:
            (self.tree / "files" / name).write_bytes(raw)
        else:
            archive(self.tree / "files" / name, app() if files is None else files, **more)

    def do(self, state, **env):
        return self.call(self.kind, state, self.tree, **env)

    @property
    def current(self):
        return os.readlink(self.root / "current")

    @property
    def previous(self):
        p = self.root / "previous"
        return os.readlink(p) if p.is_symlink() else None

    @property
    def record(self):
        return json.loads((self.state / "record.json").read_text())

    def releases(self):
        return sorted(p.name for p in (self.root / "releases").iterdir())


def app(name="app", program=SLEEP, **more):
    return {f"./bin/{name}": program, "./manifest/m/executor.json": tree("com", name),
            "./app.json": {"name": "demo", "processes": [{"name": name, "exe": name}]}, **more}


CASES = {}


def case(f):
    CASES[f.__name__] = f
    return f


def check(ok, what, b=None):
    global passed
    with lock:
        if ok:
            passed += 1
        else:
            failures.append(what)
        print(("ok   " if ok else "FAIL ") + what, flush=True)
        if not ok and b:
            print("     | " + b.out.replace("\n", "\n     | "), flush=True)


def per(b, started):
    """A shared store for this board: per, its keys in memory."""
    p = subprocess.Popen([str(Path(os.environ["PER"]).resolve()), f"--tipc=per_client=:{b.n}|per_manager=:{b.n}"], cwd=b.d,
                         stdout=open(b.d / "per.log", "a"), stderr=subprocess.STDOUT, env={**b.env, "THEIA_PER_BACKEND": "mem"})
    started.append(p)
    end = time.monotonic() + 10
    while b.call("record") and "no record" not in b.out:
        assert time.monotonic() < end and p.poll() is None, "per does not answer: " + b.out
        time.sleep(0.1)
    return p


@case
def store(b):
    """The record in the shared store: at each end, and later when the store was away. The store here is per, in memory."""
    if not os.environ.get("PER"):
        print("SKIP store: PER is not set", flush=True)
        return

    def there(*board):
        return json.loads(b.out) if b.call("record", *board) == 0 else {}

    started = []
    b.start()
    try:
        p = per(b, started)
        check(there() == {}, "store: a board that never reported is not there", b)
        check(b.call("report") == 0 and there()["board"] == f"m-{b.n}" and there()["step"] == "done" and there()["result"] == "",
              "store: a board without an update says that it is there, and what it runs", b)
        b.package("demo-1.0")
        b.do("ArtifactInstall")
        check(there() == {**b.record, "board": f"m-{b.n}", "runs": "demo-1.0"} and there()["step"] == "checked", "store: checked, under update/<machine>-<number>", b)
        b.do("ArtifactCommit")
        check(there(f"m-{b.n}")["result"] == "good", "store: good", b)
        check(there("other") == {} and "no record of 'other'" in b.out, "store: nothing of a board that never wrote", b)
        b.package("../bad")
        b.do("ArtifactInstall")
        check(b.rc == 1 and "REFUSED" in b.out.strip().splitlines()[-1], "store: the reason stays the last line", b)
        b.do("ArtifactRollback")
        check(there()["result"] == "refused" and "invalid release name" in there()["reason"], "store: refused, with the reason", b)
        check(b.call("board") == 0 and b.out == f"m-{b.n}\n", "store: the board says its name", b)
        renamed = app()
        renamed["./manifest/m/executor.json"]["machine"] = "n"
        b.package("demo-2.0", renamed)
        b.do("ArtifactInstall")
        check(b.call("board") == 0 and b.out == f"m-{b.n}\n" and there(f"m-{b.n}")["step"] == "checked",
              "store: one update, one name, though the new tree calls the machine otherwise", b)
        b.do("ArtifactRollback")
        rev = (b.d / "per.log").read_text().count("PutConfig")
        check(b.call("report") == 0 and (b.d / "per.log").read_text().count("PutConfig") == rev, "store: nothing new, nothing sent", b)
        p.kill()
        p.wait()
        b.package("demo-1.1", app(program="#!/bin/sh\nexit 1\n"))
        b.do("ArtifactInstall")
        check(b.do("ArtifactRollback") == 0 and b.runs("app") == "releases/demo-1.0" and "not in the shared store yet" in b.out,
              "store: away: the update goes its way all the same, and says it", b)
        check(b.call("report") == 1, "store: away: report says so", b)
        p = per(b, started)
        check(there() == {} and b.call("report") == 0 and there()["result"] == "back" and "ends again" in there()["reason"],
              "store: there again: what it missed is written", b)
    finally:
        for p in started:
            p.kill()


@case
def together(b):
    """One of several boards: laid only for an open campaign, kept only by its go."""
    if not os.environ.get("PER"):
        print("SKIP together: PER is not set", flush=True)
        return
    b.start()
    sup, started = b.supervisor(), []
    me = f"m-{b.n}"

    def say(state, art="demo-1.0", nr=1, name="spring", who=me, **more):
        v = json.dumps({"name": name, "try": nr, "state": state, "boards": {who: art, "zonal-1": "x"}, **more})
        assert subprocess.run([STORE_TRY, str(b.n), "update/campaign", v]).returncode == 0

    def pack(version="demo-1.0", kind="theia-swp", word=True):
        f = app()
        f["./app.json"]["together"] = word
        if kind == "theia-release":
            f = {"./bin/com": SLEEP, "./bin/app": SLEEP, "./config/executor.json": tree("com", "app"), "./app.json": f["./app.json"]}
        b.package(version, f, kind=kind, name="release.tar.gz" if kind == "theia-release" else "p.tar.gz")

    def no(what, word):
        b.do("ArtifactInstall")
        first = b.rc == 1 and "REFUSED" in b.out and word in b.out
        b.do("ArtifactRollback")
        check(first and b.rc == 0, f"together: refused: {what}", b)
        undisturbed(b, sup, what)

    def lay(**more):
        say("open", **more)
        b.do("ArtifactInstall")
        assert b.rc == 0 and b.record["step"] == "checked", b.out

    try:
        pack()
        no("the store does not answer", "shared store does not answer")
        p = per(b, started)
        no("no campaign", "none is open for " + me)
        for what, more in (("one for other boards", {"who": "other-7"}), ("another release", {"art": "demo-9"})):
            say("open", **more)
            no(what, "none is open for " + me)
        for state in ("go", "back", "done", "broken"):
            say(state)
            no(f"one that is at '{state}'", "none is open for " + me)
        pack(word="yes")
        no("a word that is none", "'together' is true or false")
        pack(kind="theia-release")
        say("done")
        no("a theia-release without a campaign", "none is open for " + me)

        lay()
        sup = b.supervisor()
        check([b.call("hold") for _ in range(2)] == [21, 21] and b.record["campaign"] == "spring" and b.supervisor() == sup,
              "together: a theia-release, checked and held", b)
        check(b.do("ArtifactCommit") == 1 and "nobody said go" in b.out, "together: no commit without the word, script or no script", b)
        say("go", nr=2)
        check(b.call("hold") == 1 and "is over" in b.out, "together: the go of the second try is none for the first", b)
        b.do("ArtifactRollback")
        check(b.current == "releases/runtime-1.0" and b.record["result"] == "back", "together: back", b)

        pack()
        lay(nr=2)
        p.kill()
        p.wait()
        check(b.call("hold") == 21, "together: the store is away while held: asked again", b)
        p = per(b, started)
        say("back", nr=2, reason="zonal-1: CHECK FAILED")
        check(b.call("hold") == 1 and "zonal-1: CHECK FAILED" in b.out, "together: back, and why", b)
        b.do("ArtifactRollback")
        check(b.rc == 0 and b.current == "releases/runtime-1.0" and "zonal-1: CHECK FAILED" in b.record["reason"],
              "together: the record keeps the other board's reason", b)

        part = {"./migration/migration.json": {"artifact": "demo", "steps": []}}
        b.program(b.root / "bin/theia-migrate", f"#!/bin/sh\necho $1 >> {b.d}/migrate\n")
        files = app(**part)
        files["./app.json"]["together"] = True
        b.package("demo-1.0", files)
        first, twin = "other-0", {"boards": {me: "demo-1.0", "other-0": "demo-1.0"}}
        lay(nr=2, **twin)
        b.do("ArtifactRollback")
        check(not (b.d / "migrate").exists() and first in b.record.get("migrated_by", ""),
              "together: the settings are migrated by the lowest number, once", b)
        lay(nr=2, boards={me: "demo-1.0", "other-0": "another-1.0"})
        b.do("ArtifactRollback")
        check((b.d / "migrate").read_text() == "forward\nrollback\n", "together: another board's release does not migrate for this one", b)
        pack()

        lay(nr=2)
        say("done", nr=2)
        check(b.call("hold") == 0 and b.record["go"] is True, "together: done of the same try: the others kept it by the same go", b)
        b.do("ArtifactRollback")
        check(b.current == "releases/runtime-1.0" and b.record["result"] == "back", "together: the power goes between go and commit: back", b)
        check(b.record["reason"] == "it held, and Mender gave up or was started anew", f"together: why: {b.record['reason']}", b)
        lay(nr=2)
        (b.state / "record.json").write_text(json.dumps({**b.record, "boot": "another"}))
        b.do("ArtifactRollback")
        check(b.record["reason"] == "the board was restarted while it held", f"together: a board that was off: {b.record['reason']}", b)

        lay(nr=3)
        say("go", nr=3)
        check(b.call("hold") == 0 and b.record["go"] is True, "together: go", b)
        p.kill()
        check(b.do("ArtifactCommit") == 0 and b.record["result"] == "good" and b.runs("app") == "releases/demo-1.0",
              "together: and committed, also when the store goes away just then", b)
        check(b.call("hold") == 0, "together: nothing held any more", b)
        p.wait()
        pack("demo-1.1", word=False)
        check(b.do("ArtifactInstall") == 0 and b.call("hold") == 0 and b.do("ArtifactCommit") == 0,
              "together: false: a board alone waits for nobody", b)
    finally:
        for p in started:
            p.kill()


@case
def ucm(b):
    """UCM itself over a real store: this board is real, zonal-1 a record written by hand."""
    if not (os.environ.get("PER") and os.environ.get("UCM")):
        print("SKIP ucm: PER and UCM are not set", flush=True)
        return
    me, started, env = f"m-{b.n}", [], {**b.env, "THEIA_PG_SUPERVISOR_INSTANCE": str(b.n)}

    def daemon(**params):
        config = b.d / "ucm-config"
        config.mkdir(exist_ok=True)
        (config / "ucm.json").write_text(json.dumps({"package": "system.services.ucm", "nodes": {"ucm_daemon": params}}))
        p = subprocess.Popen([str(Path(os.environ["UCM"]).resolve()), f"--tipc=ucm_daemon=:{b.n}"], cwd=b.d, stdout=open(b.d / "ucm.log", "a"),
                             stderr=subprocess.STDOUT, env={**env, "THEIA_CONFIG_DIR": str(config)})
        started.append(p)
        return p

    def ask(*args):
        r = subprocess.run([os.environ["UCM_TRY"], *map(str, args)], env=env, capture_output=True, text=True, timeout=60)
        return json.loads(r.stdout) if r.returncode == 0 else {"silent": True}

    def state(want, wait=12):
        end = time.monotonic() + wait
        while (c := ask("show")).get("state") != want and time.monotonic() < end:
            time.sleep(0.3)
        return c if c.get("state") == want else {"not": want, **c}

    begun, asks = [7], [0]

    def zonal(step, result="", nr=1, reason="", release="demo-1.0", name="spring", runs="demo-0.9"):
        asks[0] += 1
        v = json.dumps({"board": "zonal-1", "artifact": release, "campaign": name, "try": nr, "step": step, "result": result, "reason": reason,
                        "started": begun[0], "asked": asks[0] if step == "checked" else 0, "runs": runs, "from": "releases/demo-0.9"})
        assert subprocess.run([STORE_TRY, str(b.n), "update/zonal-1", v]).returncode == 0

    def alive(want, wait=20, **held):
        """Both boards hold and ask on, as Mender lets them, until UCM is at `want`."""
        end = time.monotonic() + wait
        while time.monotonic() < end:
            zonal("checked", **held)
            b.call("hold")
            if (c := ask("show")).get("state") == want:
                return c
            time.sleep(1)
        return {"not": want, **c}

    def start(name="spring", release="demo-1.0"):
        return ask("start", name, f"{me}={release}=dev-a", f"zonal-1={release}=dev-b")

    def pack(version="demo-1.0"):
        f = app()
        f["./app.json"]["together"] = True
        b.package(version, f)

    b.start()
    try:
        d = daemon()
        end = time.monotonic() + 10
        while (a := start()).get("silent") and time.monotonic() < end:
            time.sleep(0.2)
        check(a.get("accepted") is False and "store does not answer" in a["reason"], f"ucm: no store, no campaign: {a}", b)
        check(ask("show")["valid"] is False, "ucm: and it says that it does not know", b)
        p = per(b, started)
        check(ask("show").get("state") == 0, "ucm: there never was one", b)
        check(f"no board '{me}'" in start()["reason"], "ucm: a board that never reported is none", b)
        b.call("report")
        check("no board 'zonal-1'" in start()["reason"], "ucm: nor is the other", b)
        zonal("done", release="demo-0.9")
        begun[0] = 8
        a = start()
        check(a == {"accepted": True, "reason": "", "try": 1}, f"ucm: opened: {a}", b)
        check("is not over" in start("summer")["reason"], "ucm: one at a time", b)
        pack()
        check(b.do("ArtifactInstall") == 0 and b.call("hold") == 21, "ucm: the board lays it and holds", b)
        d.kill()
        d.wait()
        d = daemon()
        check(state(1)["boards"][0]["step"] == "checked", "ucm: started anew in the middle, it knows it all", b)
        c = alive(3)
        check(c.get("state") == 3 and [x["device"] for x in c["boards"]] == ["dev-a", "dev-b"], f"ucm: all held: go, by itself: {c}", b)
        check("too late" in ask("back", "spring", 1, "no")["reason"], "ucm: no way back after the go", b)
        check(b.call("hold") == 0 and b.do("ArtifactCommit") == 0, "ucm: the board commits", b)
        time.sleep(4)
        check(state(3, 1).get("state") == 3, "ucm: go stands while a board has not said its word", b)
        p.kill()                                                     # the store is away, and comes back empty
        p.wait()
        time.sleep(3)
        check(ask("show")["valid"] is False, "ucm: the store is away: it says so, and lives", b)
        p = per(b, started)

        d.kill()
        d.wait()
        d = daemon(require_user_confirm=1, open_budget_s=60)
        check(b.call("report") == 0 and ask("board", me)["release"] == "demo-1.0", "ucm: a store that lost everything is told again", b)
        zonal("done", release="demo-0.9")
        begun[0] = 9
        a = start("x", "demo-1.5")
        check(a["accepted"] and a["try"] == 1, f"ucm: and a campaign opens in it: {a}", b)
        zonal("checked", name="x", release="demo-1.5")
        ask("back", "x", 1, "wrong day")
        c = state(5)
        check(c.get("reason") == "wrong day", f"ucm: a person says back, and why: {c}", b)
        zonal("done", "good", name="x", release="demo-1.5")
        zonal("done", "good", name="x", release="demo-1.0", runs="demo-1.0")
        check("every board of it runs its release already" in start()["reason"], "ucm: nothing would change", b)
        zonal("laying", release="demo-1.1")
        check("in the middle of an update" in start(release="demo-1.1")["reason"], "ucm: a board in the middle of one", b)
        zonal("done", "back", reason="old", release="demo-1.1")
        a = start(release="demo-1.1")
        nr, begun[0] = a["try"], 10
        check(a["accepted"] and nr == 2, f"ucm: the number runs on, though the name was there before: {a}", b)
        time.sleep(3)
        check(ask("show").get("state") == 1, "ucm: what zonal-1 wrote before the opening is no word", b)
        pack("demo-1.1")
        b.do("ArtifactInstall")
        no = ask("go", "spring", nr)
        check(no["accepted"] is False and "'zonal-1' does not run it yet" in no["reason"], f"ucm: a person's go, too early: {no}", b)
        check(alive(2, release="demo-1.1", nr=nr).get("state") == 2, "ucm: held, a person is asked", b)
        end = time.monotonic() + 17                                  # zonal-1 loses its power while the person looks
        while time.monotonic() < end:
            b.call("hold")
            time.sleep(2)
        c = ask("show")
        quiet = {x["board"]: x["silent_s"] for x in c["boards"]}
        check(c["state"] == 1 and quiet["zonal-1"] > 15 and quiet[me] == 0, f"ucm: a board that fell silent is not held, and is named: {c}", b)
        no = ask("go", "spring", nr)
        check(no["accepted"] is False and "'zonal-1' has not been heard of for" in no["reason"], f"ucm: no go without it: {no}", b)
        check(alive(2, release="demo-1.1", nr=nr).get("state") == 2, "ucm: it is there again", b)
        check("the open one" in ask("go", "spring", 1)["reason"], "ucm: the go of another try", b)
        check(ask("go", "spring", nr)["accepted"], "ucm: a person's go", b)
        time.sleep(3)
        c = ask("show")
        check(c["state"] == 2 and "asked once more" in c["reason"], f"ucm: each board shows itself once more: {c}", b)
        check(alive(3, release="demo-1.1", nr=nr).get("state") == 3 and b.call("hold") == 0 and b.do("ArtifactCommit") == 0, "ucm: then it is said", b)
        zonal("done", "back", reason="ends again", release="demo-1.1", nr=nr)
        c = state(6)
        check("zonal-1: ends again" in c.get("reason", "") and f"kept by {me}" in c["reason"], f"ucm: one kept it, one did not: broken, named: {c}", b)

        begun[0] = 11                                                # made whole: this board keeps demo-1.1, zonal-1 comes to it
        a = start("whole", release="demo-1.1")
        check(a["accepted"] and a["try"] == nr + 1, f"ucm: a broken vehicle: the board that changes is enough: {a}", b)
        rows = {x["board"]: x for x in ask("show")["boards"]}
        check(rows[me]["result"] == "good" and rows[me]["runs"] == "demo-1.1" and rows["zonal-1"]["result"] == "", f"ucm: this one is good at once: {rows}", b)
        check(alive(2, name="whole", release="demo-1.1", nr=nr + 1).get("state") == 2 and ask("go", "whole", nr + 1)["accepted"]
              and alive(3, name="whole", release="demo-1.1", nr=nr + 1).get("state") == 3, "ucm: and go", b)
        zonal("done", "good", name="whole", release="demo-1.1", nr=nr + 1, runs="demo-1.1")
        check(state(4).get("state") == 4 and b.current == "releases/demo-1.1", "ucm: whole again", b)
        nr += 1
        d.kill()
        d.wait()
        d = daemon(require_user_confirm=1, open_budget_s=25)
        while ask("show").get("silent"):
            time.sleep(0.2)
        a = start(release="demo-1.2")
        c = state(5, 32)
        check(a["try"] == nr + 1 and "the time is over" in c.get("reason", "") and "zonal-1" in c["reason"], f"ucm: nobody reports: over by itself: {a} {c}", b)

        d.kill()
        d.wait()
        d = daemon(enforce_sm=1)
        while (a := start(release="demo-1.2")).get("silent"):
            time.sleep(0.2)
        check(a["accepted"] is False and "(SM) does not answer" in a["reason"], f"ucm: no state machine to ask: not now: {a}", b)
    finally:
        for p in started:
            p.kill()


def undisturbed(b, sup, what):
    check(b.current == "releases/runtime-1.0" and b.previous is None and b.supervisor() == sup and
          b.releases() == ["runtime-1.0"], f"{what}: nothing on the board was changed, nothing started anew", b)


@case
def good_update(b):
    b.start()
    (b.root / "config/sm.json").write_text("the board's")
    (b.root / "config/per.json").write_text("the board's")
    b.package("demo-1.0", app(**{"./psp/driver.txt": "x", "./config/executor.json": "{}", "./manifest/m/per.json": "the package's"}))
    b.do("ArtifactInstall")
    check(b.rc == 0 and b.runs("app") == "releases/demo-1.0" and "check OK" in b.out,
          "good: checked in the install step, before anybody is asked for the commit", b)
    check(b.record["step"] == "checked" and b.current == "releases/demo-1.0" and b.previous == "releases/runtime-1.0",
          "good: the record says checked", b)
    sup = b.supervisor()
    check(b.do("ArtifactCommit") == 0 and b.record["result"] == "good" and b.supervisor() == sup,
          "good: the commit writes it down and starts nothing anew", b)
    check(b.do("ArtifactCommit") == 0, "good: a second commit is no harm", b)
    check(b.call("first", "runtime-1.0") == 0 and "unchanged" in b.out and b.current == "releases/demo-1.0",
          "good: the same runtime laid once more leaves the package where it is", b)
    check((b.root / "releases/demo-1.0/psp/driver.txt").read_text() == "x" and
          json.loads((b.root / "releases/demo-1.0/config/executor.json").read_text()) == tree("com", "app"),
          "good: its other folders come along, but no config/ that nobody judged", b)
    laid = b.root / "releases/demo-1.0/config"
    check((laid / "sm.json").read_text() == "the board's" and (laid / "per.json").read_text() == "the package's",
          "good: the services' settings come along from the runtime, the package's own go first", b)
    check(b.do("Cleanup") == 0 and b.runs("com") == "releases/demo-1.0", "good: com came along from the runtime", b)
    b.package("other-1.0", app("other"))
    check("is not started by" not in b.out, "good: nothing was taken away, nothing is said", b)
    b.do("ArtifactInstall")
    check("WARNING: runs with demo-1.0 and is not started by other-1.0: 'app'\n" in b.out, "good: a program that the next tree leaves out is named", b)
    check(b.rc == 0 and not (b.root / "releases/other-1.0/bin/app").exists() and b.runs("com") == "releases/other-1.0",
          "good: the next package stands on the runtime, not on the leftovers of the one before", b)
    b.do("ArtifactRollback")
    check(b.rc == 0 and b.current == "releases/demo-1.0" and b.previous == "releases/runtime-1.0" and
          b.runs("app") == "releases/demo-1.0" and b.record["result"] == "back",
          "good: back from there is the one before, and `previous` is again what it was", b)
    check(b.do("ArtifactRollback") == 0 and b.current == "releases/demo-1.0", "good: a second way back changes nothing", b)


@case
def after_commit(b):
    b.start()
    b.package("demo-1.0")
    b.do("ArtifactInstall")
    b.do("ArtifactCommit")
    b.do("ArtifactRollback")
    check(b.rc == 0 and b.current == "releases/runtime-1.0" and b.runs("app") is None and b.runs("com") == "",
          "after commit: Mender lost its word for it in a power cut: back all the same", b)


def bad(name, program, word, stable="2"):
    def run(b):
        b.start()
        b.env["THEIA_OTA_APP_STABLE_S"] = stable
        files = app(program=program)
        b.package("demo-1.1", files)
        b.do("ArtifactInstall")
        check(b.rc == 1 and word in b.out and "'app'" in b.out, f"{name}: fails and names the process: {word}", b)
        why = b.record["reason"]
        b.do("ArtifactRollback")
        r = b.record
        check(b.rc == 0 and b.current == "releases/runtime-1.0" and b.runs("com") == "" and r["result"] == "back" and
              r["reason"] == why and word in why, f"{name}: back on the runtime, checked, the reason kept", b)
        check(b.do("ArtifactCommit") == 1, f"{name}: no commit after that", b)
    CASES[name] = run


bad("ends_at_once", "#!/bin/sh\nexit 1\n", "ends again and again")
bad("restarts", "#!/bin/sh\n/bin/sleep 1.7\n", "RESTARTING", stable="3")     # below the supervisor's own limit, which would say "again and again"


@case
def missing_process(b):
    b.start()
    files = app()
    files["./manifest/m/executor.json"] = tree("com")
    b.package("demo-1.1", files)
    check(b.do("ArtifactInstall") == 1 and "process 'app' MISSING" in b.out, "missing: app.json promises more than the tree starts", b)
    check(b.do("ArtifactRollback") == 0 and b.runs("com") == "", "missing: back", b)


@case
def of_another_machine(b):
    b.start()
    files = app()
    files["./manifest/z/executor.json"] = tree("far", machine="z")
    files["./app.json"]["processes"].append({"name": "far", "exe": "app"})
    b.package("demo-1.1", files)
    check(b.do("ArtifactInstall") == 0 and "'far' runs on another machine" in b.out and b.runs("app") == "releases/demo-1.1",
          "another machine's process is not missing here", b)
    files["./app.json"]["processes"].append({"name": "nowhere", "exe": "app"})
    b.do("ArtifactCommit")
    b.package("demo-1.2", files)
    check(b.do("ArtifactInstall") == 1 and "process 'nowhere' MISSING" in b.out, "one that no machine starts is", b)
    b.do("ArtifactRollback")


@case
def health(b):
    b.start()
    say = '#!/bin/sh\necho first\necho "at $(pwd) $THEIA_ARTIFACT $LD_LIBRARY_PATH"\n'
    b.package("demo-1.0", app(**{"./health": say}))
    b.do("ArtifactInstall")
    r = str(b.root / "releases/demo-1.0")
    check(b.rc == 0 and f"health check said: at {r} demo-1.0 {r}/lib" in b.out and "said: first" not in b.out,
          "health: run in the release, its last line told", b)
    b.do("ArtifactCommit")
    b.package("demo-1.1", app(**{"./health": "#!/bin/sh\necho no heartbeat\nexit 3\n"}))
    check(b.do("ArtifactInstall") == 1 and "said: no heartbeat" in b.out and "ended with 3" in b.out, "health: its no is a no", b)
    check(b.do("ArtifactRollback") == 0 and b.runs("app") == "releases/demo-1.0", "health: back on 1.0", b)
    b.package("demo-1.2", app(**{"./health": "#!/bin/sh\n/bin/sleep 60\n"}))
    t = time.monotonic()
    check(b.do("ArtifactInstall", THEIA_OTA_HOOK_TIMEOUT_S="1") == 1 and "longer than 1 s" in b.out and time.monotonic() - t < 15,
          "health: one that hangs is ended", b)


@case
def refused(b):
    """Every one of them before anything is touched: the board's services never notice."""
    b.start()
    sup = b.supervisor()

    def no(what, word):
        b.do("ArtifactInstall")
        first = b.rc == 1 and "REFUSED" in b.out and word in b.out
        b.do("ArtifactRollback")
        check(first and b.rc == 0 and b.record["result"] == "refused", f"refused: {what}", b)
        undisturbed(b, sup, what)

    for v in ("../..", "..", ".", "a/b", "/etc", "-rf", "a b", "a;b", "x$(id)", "a" * 65, ""):
        b.package(v)
        no(f"the name {v[:20]!r}", "invalid release name")
    b.package("runtime-1.0")
    no("the running release", "currently running release")
    b.package("runtime-9")
    no("a package with a runtime's name", "runtime's name")
    link = tarfile.TarInfo("bin/l")
    link.type, link.linkname = tarfile.SYMTYPE, "/etc/passwd"
    hard = tarfile.TarInfo("bin/h")
    hard.type, hard.linkname = tarfile.LNKTYPE, "bin/app"
    pipe = tarfile.TarInfo("bin/p")
    pipe.type = tarfile.FIFOTYPE
    for what, m in (("a link", link), ("a hard link", hard), ("a pipe", pipe)):
        b.package("demo-2", extra=[m])
        no(f"an archive with {what}", "symlink/hardlink/device")
    for name in ("/tmp/theia_update_evil", "../evil", "bin/../../evil", "x" * 120 + "/../../../evil"):
        b.package("demo-2", {**app(), name: "x"})
        no(f"an archive with {name[:30]}", "absolute path or a '..'")
    check(not Path("/tmp/theia_update_evil").exists() and not list(b.d.rglob("evil")), "refused: and nothing of them was written")
    b.package("demo-2")
    whole = (b.tree / "files/p.tar.gz").read_bytes()
    b.package("demo-2", raw=whole[:len(whole) // 2])
    no("half an archive", "archive")
    b.package("demo-2", raw=b"no archive at all" * 100)
    no("no archive", "archive")
    f = app()
    f["./manifest/m/executor.json"] = "{ this is not JSON"
    b.package("demo-2", f)
    no("a tree that cannot be read", "tree cannot be read")
    f = app()
    del f["./bin/app"]
    b.package("demo-2", f)
    no("a program that is not there", "bin/app is not in the release")
    b.package("demo-2", mode=0o644)
    no("a program that may not run", "bin/app is not in the release")
    f = app()
    f["./app.json"]["processes"][0]["exe"] = "../../bin/sh"
    b.package("demo-2", f)
    no("a process name that is a path", "invalid process name")
    f = app()
    f["./manifest/x/executor.json"] = f["./manifest/y/executor.json"] = f.pop("./manifest/m/executor.json")
    b.package("demo-2", f)
    no("a package for other machines", "for other machines than 'm'")
    b.package("demo-2", app(**{"./requires_runtime.txt": "9.9.0\n"}))
    no("a runtime that is not here", "requires '9.9.0'")
    (b.root / "VERSION").write_text("9.8.3\n")                     # what the runtime's package lays, deb or rpm alike
    b.package("demo-2", app(**{"./requires_runtime.txt": "9.9.0\n"}))
    no("a runtime of another minor, read from ROOT/VERSION", "installed '9.8.3'")
    (b.root / "VERSION").write_text("9.9.4\n")
    b.package("demo-2", app(**{"./requires_runtime.txt": "9.9.0\n"}))
    b.do("ArtifactInstall")
    fits = b.rc == 0 and "installed '9.9.4'" in b.out
    b.do("ArtifactRollback")
    check(fits and b.rc == 0, "a runtime of the same minor, read from ROOT/VERSION and no package manager, fits", b)
    (b.root / "VERSION").unlink()


@case
def cut(b):
    """The power goes at each step; Mender's next word is the way back."""
    b.start()
    for step in ("judging", "laying", "switching", "checking", "checked"):
        sup = b.supervisor()
        b.package("demo-1.1")
        b.do("ArtifactInstall", THEIA_UPDATE_CUT_AT=step)
        check(b.rc == -signal.SIGKILL and b.record["step"] == step, f"cut at {step}: it was cut there", b)
        b.do("ArtifactRollback")
        same = b.supervisor() == sup
        check(b.rc == 0 and b.current == "releases/runtime-1.0" and b.previous is None and b.runs("com") == "" and
              b.runs("app") is None and same == (step in ("judging", "laying", "switching")),
              f"cut at {step}: back; services were started anew only when it was needed", b)
        check(not [r for r in b.releases() if r.startswith(".")], f"cut at {step}: nothing half laid stays", b)
    b.package("demo-1.1")
    b.do("ArtifactInstall", THEIA_UPDATE_CUT_AT="checking")
    b.do("ArtifactRollback", THEIA_UPDATE_CUT_AT="done")
    check(b.rc == -signal.SIGKILL and b.do("ArtifactRollback") == 0 and b.current == "releases/runtime-1.0" and b.runs("com") == "",
          "cut on the way back: the next one goes the way to its end", b)
    b.package("demo-1.2")
    b.do("ArtifactInstall", THEIA_UPDATE_CUT_AT="checking")
    b.package("demo-1.3")
    check(b.do("ArtifactInstall") == 0 and "taking it back first" in b.out and b.record["from"] == "releases/runtime-1.0" and
          b.runs("app") == "releases/demo-1.3", "cut, and nobody asked for the way back: the next update does it first", b)


@case
def way_back_fails(b):
    b.start()
    b.package("demo-1.0")
    b.do("ArtifactInstall")
    b.do("ArtifactCommit")
    b.package("demo-1.1", app(program="#!/bin/sh\nexit 1\n"))
    b.do("ArtifactInstall")
    good = b.root / "releases/demo-1.0/bin/app"
    good.unlink()
    b.program(good, "#!/bin/sh\nexit 1\n")
    b.do("ArtifactRollback")
    check(b.rc == 1 and "ROLLBACK FAILED" in b.out and b.record["result"] == "back failed", "way back fails: said, not hidden", b)
    good.unlink()
    b.program(good)
    check(b.do("ArtifactRollback") == 0 and b.record["result"] == "back" and b.runs("app") == "releases/demo-1.0",
          "way back fails: asked again, it is tried again", b)
    b.package("demo-1.2")
    b.do("ArtifactInstall")
    shutil.rmtree(b.root / "releases/demo-1.0")
    check(b.do("ArtifactRollback") == 1 and "no previous release to roll back to" in b.out, "way back fails: nothing to go back to", b)


@case
def record_lost(b):
    b.start()
    b.package("demo-1.0")
    b.do("ArtifactInstall")
    b.do("ArtifactCommit")
    b.package("demo-1.1")
    b.state.chmod(0o500)                     # the record cannot be written
    first = b.do("ArtifactInstall")
    if os.geteuid() != 0:
        check(first == 1 and "cannot write" in b.out and b.current == "releases/demo-1.0", "no record can be written: no update", b)
    check(os.geteuid() == 0 or (b.do("ArtifactRollback") == 0 and b.current == "releases/demo-1.0" and b.runs("app") == "releases/demo-1.0"),
          "no record can be written: the way back leaves the good release of before alone", b)
    b.state.chmod(0o755)
    (b.state / "record.json").write_text("{")
    check(b.do("ArtifactRollback") == 1 and "cannot be read" in b.out, "a broken record: no 'nothing to do'", b)


@case
def migration(b):
    b.start()
    tool = b.root / "bin/theia-migrate"
    said = b.d / "migrate"
    part = {"./migration/migration.json": {"artifact": "demo", "steps": []}}

    def answers(forward, back=0):
        b.program(tool, f'#!/bin/sh\necho "$1 $(readlink {b.root}/current)" >> {said}\n[ "$1" = forward ] && exit {forward}\nexit {back}\n')

    answers(0)
    b.package("demo-1.1", app(**part))
    b.do("ArtifactInstall")
    b.do("ArtifactRollback")
    check(b.rc == 0 and said.read_text() == "forward releases/runtime-1.0\nrollback releases/runtime-1.0\n",
          "migration: before the switch, and undone on the way back", b)
    said.unlink()
    answers(1)
    b.package("demo-1.2", app(**part))
    check(b.do("ArtifactInstall") == 1 and b.current == "releases/runtime-1.0", "migration: it stops halfway: no switch", b)
    check(b.do("ArtifactRollback") == 0 and "rollback" in said.read_text(), "migration: ... the settings are restored", b)
    said.unlink()
    answers(3)
    sup = b.supervisor()
    b.package("demo-1.3", app(**part))
    b.do("ArtifactInstall")
    check(b.do("ArtifactRollback") == 0 and "rollback" not in said.read_text() and b.supervisor() == sup,
          "migration: no copy was taken: nothing to restore, nothing started anew", b)


@case
def runtime_as_update(b):
    b.start()
    rel = {"./bin/com": SLEEP, "./config/executor.json": tree("com")}
    b.package("runtime-2.0", rel, kind="theia-release", name="release.tar.gz")
    b.do("ArtifactInstall")
    b.do("ArtifactCommit")
    check(b.rc == 0 and b.runs("com") == "releases/runtime-2.0", "release: taken as it is", b)
    for n in (1, 2):
        b.package(f"demo-1.{n}")
        b.do("ArtifactInstall")
        b.do("ArtifactCommit")
        check(b.rc == 0 and (b.root / f"releases/demo-1.{n}/.base").read_text() == "runtime-2.0\n",
              f"release: package {n} stands on it", b)
    b.package("runtime-3.0", {"./bin/com": SLEEP}, kind="theia-release", name="release.tar.gz")
    check(b.do("ArtifactInstall") == 1 and "no config/executor.json" in b.out, "release: one without a tree is refused", b)
    b.do("ArtifactRollback")
    check(b.do("Cleanup", THEIA_SWP_RETAIN="0") == 0 and b.releases() == ["demo-1.1", "demo-1.2", "runtime-1.0", "runtime-2.0"],
          "prune: never current, previous or a runtime", b)
    for n in (3, 4, 5):
        (b.root / f"releases/old-{n}").mkdir()
        os.utime(b.root / f"releases/old-{n}", (n * 1e6, n * 1e6))
    b.do("Cleanup", THEIA_SWP_RETAIN="1")
    check([r for r in b.releases() if r.startswith("old")] == ["old-5"], "prune: the oldest first", b)


@case
def plugins_stay(b):
    """A plugin's file of the tree lies outside the release: an update of the whole release and the way back leave it."""
    home = b.root / "plugins/radio/bin"
    home.mkdir(parents=True)
    b.program(home / "radio")
    group = tree()["children"][0]
    group.update(name="radio", version="1.2.0", children=[{**tree("radio_daemon")["children"][0]["children"][0],
                                                           "start_cmd": [str(home / "radio"), "1000"]}])
    (b.d / "tree.d/radio.json").write_text(json.dumps(group))
    for p in (b.d, b.d / "tree.d", b.d / "tree.d/radio.json", b.root, b.root / "plugins", home.parent, home):
        p.chmod(0o755)                    # the supervisor refuses what a group may write
    b.start()

    def there(what):
        end = time.monotonic() + 5
        while b.runs("radio") is None and time.monotonic() < end:
            time.sleep(0.1)
        check(b.rc == 0 and b.runs("radio") == "plugins/radio", f"plugins: {what}", b)

    there("a file of the tree runs beside the release")
    old = b.supervisor()
    b.package("runtime-2.0", {"./bin/com": SLEEP, "./config/executor.json": tree("com")}, kind="theia-release", name="release.tar.gz")
    b.do("ArtifactInstall")
    check(b.supervisor() != old and b.runs("com") == "releases/runtime-2.0", "plugins: another release, another supervisor", b)
    there("it comes back with the supervisor of a new whole release")
    b.do("ArtifactRollback")
    check(b.current == "releases/runtime-1.0", "plugins: the former release", b)
    there("and with that of the way back")


@case
def small_things(b):
    """No supervisor needed: the lab's opt-out, long names, first, wrong use, the shims."""
    b.package("demo-1.0", {**app(), "./share/" + "long/" * 40 + "name": "x"})
    slow = b.env.copy()
    b.do("ArtifactInstall", THEIA_OTA_HEALTH_WAIT_S="0")
    check(b.rc == 0 and "DISABLED" in b.out, "the lab's opt-out is loud", b)
    b.do("ArtifactRollback", THEIA_OTA_HEALTH_WAIT_S="0")
    f = app()
    f["./app.json"]["gate"] = {"wait_s": 900, "stable_s": 0}
    f["./bin/app"] = "#!/bin/sh\nexit 1\n"
    b.package("demo-1.4", f)
    for k in ("THEIA_OTA_HEALTH_WAIT_S", "THEIA_OTA_APP_STABLE_S"):
        b.env.pop(k)
    b.do("ArtifactInstall")
    check(b.rc == 1 and "CLAMPED to the board's cap 300" in b.out and "wait 300 s, stable 1 s" in b.out,
          "a package's own times are capped, and it cannot switch the check off", b)
    b.env = slow
    b.do("ArtifactRollback")
    check(b.call("first", "runtime-1.0") == 0 and "unchanged" in b.out, "first: a second time changes nothing", b)
    check(b.call("first", "runtime-1.1") == 0 and b.current == "releases/runtime-1.1" and
          "runtime-1.0" not in b.releases() and b.previous is None,
          "first: a new runtime, and no name of the old one that lay in the same folder", b)
    check(b.call("first", "demo-1.0") == 1 and b.call("first", "../x") == 1 and b.current == "releases/runtime-1.1", "first: only runtimes", b)
    check(b.call("theia-app", "ArtifactInstall", "x") == 2 and b.call() == 2, "wrong use: 2", b)
    no = subprocess.run(["sh", MODULES / "theia-swp", "ArtifactInstall", "x"], env=b.env, capture_output=True, text=True)
    check(no.returncode == 1 and "comes with the package theia-runtime" in no.stderr, f"a module without theia-update names the package: {no.stderr}")
    os.link(UPDATE, b.root / "bin/theia-update") if os.stat(UPDATE).st_dev == os.stat(b.root).st_dev else \
        shutil.copy(UPDATE, b.root / "bin/theia-update")
    for m in ("theia-swp", "theia-release"):
        said = [subprocess.run(["sh", MODULES / m, s], env=b.env, capture_output=True, text=True).stdout.strip()
                for s in ("SupportsRollback", "NeedsArtifactReboot", "Download")]
        check(said == ["Yes", "No", ""], f"the module {m} answers Mender: {said}")
    check(sorted(p.name for p in MODULES.iterdir()) == ["theia-release", "theia-swp"], "and there is no third module")


def run(name):
    b = None
    try:
        b = Board(name)
        CASES[name](b)
    except Exception:
        check(False, f"{name}: {traceback.format_exc()}", b)
    finally:
        if b:
            b.stop()


shutil.copy(SUPERVISOR, TOP / "supervisor")
t0 = time.monotonic()
with ThreadPoolExecutor(6) as pool:
    list(pool.map(run, sys.argv[3:] or CASES))
print(f"test_theia_update.py: {passed} passed, {len(failures)} failed, {time.monotonic() - t0:.0f} s")
if failures:
    print(f"kept: {TOP}")
else:
    shutil.rmtree(TOP)
sys.exit(1 if failures else 0)
