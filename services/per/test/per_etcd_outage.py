#!/usr/bin/env python3
"""PER must survive an etcd that is away, and work once it is back.

Starts its own per and etcd, so it needs no running stack. Run it in a private
network namespace (TIPC addresses and ports are per namespace):

  unshare -Urn sh -c 'ip link set lo up && \\
      python services/per/test/per_etcd_outage.py bazel-bin/services/per/main/per /usr/bin/etcd'

 1. per starts with no etcd: it stays up.
 2. etcd comes up later: a change reaches a subscriber that registered before.
 3. etcd goes away: per stays up.
 4. a key changed while per could not see it: the subscriber gets it on return.
 5. the watch is live again.
"""
import base64
import json
import os
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "artheia"))
from artheia.gen_server.probe import ArtheiaContext  # noqa: E402

KEY = "/theia/config/supervisor_ctl"
fails = 0


def check(ok, what):
    global fails
    print("ok  " if ok else "FAIL", "-", what, flush=True)
    fails += not ok


def etcd(binary, data, port):
    log = open(f"{data}.log", "a")
    p = subprocess.Popen(
        [binary, "--data-dir", data,
         "--listen-client-urls", f"http://127.0.0.1:{port}",
         "--advertise-client-urls", f"http://127.0.0.1:{port}"],
        stdout=log, stderr=log)
    for _ in range(100):
        try:
            urllib.request.urlopen(f"http://127.0.0.1:{port}/health", timeout=1).read()
            return p
        except OSError:
            time.sleep(0.1)
    raise SystemExit("etcd did not start: " + open(f"{data}.log").read()[-800:])


def put(port, digest, config):
    b = lambda s: base64.b64encode(s).decode()  # noqa: E731
    body = json.dumps({"key": b(KEY.encode()), "value": b(digest + b"\0" + config)})
    urllib.request.urlopen(urllib.request.Request(
        f"http://127.0.0.1:{port}/v3/kv/put", data=body.encode()), timeout=3).read()


def stop(p):
    p.terminate()
    p.wait(10)


def main():
    per_bin, etcd_bin = map(os.path.abspath, sys.argv[1:3])
    tmp = tempfile.mkdtemp(prefix="per-outage.")
    log = open(f"{tmp}/per.log", "w")
    env = dict(os.environ, THEIA_NETGRAPH=str(REPO / "services/per/test/per_netgraph.json"))
    per = subprocess.Popen([per_bin], stdout=log, stderr=log, env=env, cwd=tmp)
    e = probe = None

    def pushed(want, timeout, what):
        t = time.time()
        try:
            got = probe.await_cast("ConfigUpdated", timeout=timeout).get("config")
        except Exception as x:  # noqa: BLE001 - a timeout is the failure tested for
            got = repr(x)
        check(got == want, f"{what} ({time.time() - t:.1f} s) got={got!r}")

    try:
        time.sleep(3)
        check(per.poll() is None, "per runs without etcd")
        if per.poll() is not None:
            return 1
        ctx = ArtheiaContext(str(REPO / "system/services/per/package.art"),
                             proto_root=str(REPO / "platform/proto"))
        probe = ctx.probe_external(0x800100FF, 0, name="test_sub").start()
        probe.arm_cast("ConfigUpdated")
        probe.call("PerClient", "WatchConfig", target_node="supervisor_ctl",
                   subscriber_node="test_sub", want_digest="")

        e = etcd(etcd_bin, f"{tmp}/data", 2379)
        put(2379, b"v1", b"one")
        pushed(b"one", 30, "etcd started late: the change is delivered")

        stop(e)
        time.sleep(3)
        check(per.poll() is None, "per survives the loss of etcd")

        e = etcd(etcd_bin, f"{tmp}/data", 12379)     # where per cannot see it
        put(12379, b"v1", b"two")
        stop(e)
        e = etcd(etcd_bin, f"{tmp}/data", 2379)
        pushed(b"two", 40, "a change made during the outage is delivered")

        put(2379, b"v1", b"three")
        pushed(b"three", 5, "the watch is live again")

        per.terminate()
        try:
            check(per.wait(10) == 0, "per stops cleanly on SIGTERM")
        except subprocess.TimeoutExpired:
            check(False, "per stops within 10 s of SIGTERM")
    finally:
        if probe:
            probe.stop()
        for p in (per, e):
            if p and p.poll() is None:
                p.kill()
        if fails:
            print(open(f"{tmp}/per.log").read()[-3000:])
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
