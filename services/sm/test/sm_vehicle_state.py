#!/usr/bin/env python3
"""The vehicle's state in SM: PARKED / READY / DRIVING, live over TIPC.

Starts its own sm, so it needs no running stack. In a private namespace:

  unshare -Urn sh -c 'ip link set lo up && \\
      python services/sm/test/sm_vehicle_state.py bazel-bin/services/sm/main/sm bazel-bin/services/sm/ask/theia-state'

With theia-state, each state is asked by that program too.
"""
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "artheia"))
from artheia.gen_server.probe import ArtheiaContext  # noqa: E402

NAMES = "OFF STARTING RUNNING DEGRADED UPDATE SHUTDOWN PARKED READY DRIVING".split()
OFF, STARTING, RUNNING, DEGRADED, UPDATE, SHUTDOWN, PARKED, READY, DRIVING = range(9)
V_UNKNOWN, V_PARKED, V_READY, V_DRIVING = range(4)
fails = 0


def main():
    tmp = tempfile.mkdtemp(prefix="sm-vehicle.")
    log = open(f"{tmp}/sm.log", "w")
    sm = subprocess.Popen([os.path.abspath(sys.argv[1])], stdout=log, stderr=log, cwd=tmp)
    time.sleep(1.5)
    ctx = ArtheiaContext(str(REPO / "system/services/sm/package.art"),
                         proto_root=str(REPO / "platform/proto"))
    p = ctx.probe("SmTester").start()

    def state():
        r = p.call("SmDaemon", "GetState")
        return int(r.get("state") or 0), int(r.get("ts_ns") or 0)

    def expect(want, what):
        global fails
        time.sleep(0.2)
        got = state()[0]
        print("ok  " if got == want else "FAIL", "-", what, f"(state {got}, want {want})", flush=True)
        fails += got != want
        asked(NAMES[want], what)

    def asked(want, what):
        global fails
        if len(sys.argv) < 3:
            return
        ask = lambda *a: subprocess.run([os.path.abspath(sys.argv[2]), *a], capture_output=True, text=True, timeout=10)
        other = "DRIVING" if want == "PARKED" else "PARKED"
        got = (ask().stdout.strip(), ask("--is", want).returncode, ask("--is", other).returncode)
        if got != (want, 0, 1):
            fails += 1
            print("FAIL - theia-state:", what, got, flush=True)

    def send(msg, **kw):
        p.cast("SmGate", msg, **kw)

    try:
        expect(OFF, "GetState answers before any event")
        send("VehicleObserved", state=V_DRIVING)
        expect(OFF, "an observation does not boot the machine")
        send("SystemBoot")
        send("StartupComplete")
        expect(RUNNING, "booted, no vehicle source: RUNNING")

        send("VehicleObserved", state=V_PARKED)
        expect(PARKED, "parked")
        since = state()[1]
        for _ in range(4):                     # 4 s of repeats: longer than the timeout
            time.sleep(0.8)
            send("VehicleObserved", state=V_PARKED)
        expect(PARKED, "repeated observations keep it fresh past 3 s")
        if state()[1] != since:
            global fails
            fails += 1
            print("FAIL - a repeat must not move the change time")

        send("VehicleObserved", state=V_READY)
        expect(READY, "ready")
        send("VehicleObserved", state=V_DRIVING)
        expect(DRIVING, "driving")
        send("UpdateRequest")
        expect(DRIVING, "an update request while driving is refused")
        time.sleep(3.3)
        expect(RUNNING, "3 s without an observation: not known any more")

        send("VehicleObserved", state=V_DRIVING)
        send("VehicleObserved", state=V_UNKNOWN)
        expect(RUNNING, "the source reports unknown")
        send("VehicleObserved", state=V_PARKED)
        send("VehicleObserved", state=17)
        expect(RUNNING, "a value SM does not know is unknown, never parked")

        send("VehicleObserved", state=V_PARKED)
        send("UpdateRequest")
        expect(UPDATE, "an update starts from parked")
        send("VehicleObserved", state=V_DRIVING)
        expect(UPDATE, "an observation does not end an update")
        send("UpdateComplete")
        expect(RUNNING, "update done: not known until the next observation")
        send("VehicleObserved", state=V_DRIVING)
        send("ShutdownRequest")
        expect(SHUTDOWN, "shutdown from a vehicle state")
        if len(sys.argv) > 2:
            sm.terminate()
            sm.wait(10)
            for args, code in (((), 3), (("--is", "PARKED"), 3), (("--is", "parked"), 2), (("-i", "x"), 2), (("-i", "7", "--is", "PARKED"), 3)):
                got = subprocess.run([os.path.abspath(sys.argv[2]), *args], capture_output=True, timeout=10).returncode
                print("ok  " if got == code else "FAIL", "- without State Management: theia-state", *args, got, flush=True)
                fails += got != code
    finally:
        p.stop()
        sm.terminate()
        sm.wait(10)
        if fails:
            print(open(f"{tmp}/sm.log").read()[-2500:])
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
