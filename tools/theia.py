#!/usr/bin/env python3
"""`theia` — the workspace command dispatcher.

Modeled on Mosaic's `moz` (up/mosaic-eng-ref/vehicle_os/mosaic.py): a flat
command map of name → external command, dispatched by argparse-style
matching. Self-contained — no dependencies beyond the stdlib, no click. The
`.art` / codegen surface stays on `artheia`; this wrapper is only for the
workspace-level lifecycle verbs that aren't artheia subcommands.

Commands:

    theia rig up          docker compose up   (the two-host deploy stack)
    theia rig down        docker compose down
    theia provision       ansible-playbook — Phase 1 (os pkgs + Mender client)
    theia orchestrate     ansible-playbook — Phase 2 (app rollout, no restart)
                          (both agentless over SSH)
    theia manifest        rig.py → dist/manifest/*.json (the SOLE rig entry)
    theia dist            per-host .deb from dist/manifest/ JSON (no rig.py)
    theia install         build + populate install/<machine>/ (local host)
                          + manifests → install/manifest/<machine>/
    theia compdb          regen compile_commands.json from bazel (for clangd)

Extra args after the verb pass through (e.g. `theia rig up central`,
`theia install compute`).
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

# THEIA_ROOT — the framework checkout (whose tools/ holds this script, or
# $THEIA_ROOT when a consuming workspace sourced env.sh / the deb's setup.sh).
# Framework assets
# (deploy/, rules/) resolve against it. This file lives at <root>/tools/theia.py,
# so the checkout root is its parent's parent.
THEIA_ROOT = Path(os.environ.get("THEIA_ROOT") or Path(__file__).resolve().parent.parent)

# WORKSPACE — the directory the user RAN `theia` from. For a consuming workspace
# (an integration workspace) that's the workspace itself; the rig, dist/manifest, and
# install/ live HERE, not in the framework. THEIA_INVOCATION_CWD is set by main()
# before it chdir's; falls back to THEIA_ROOT when run inside the framework repo.
# The consuming workspace root. $THEIA_WORKSPACE (set authoritatively by the
# ws's setup_local.sh — it knows its own location) wins; else the invocation cwd
# (the older $PWD-at-source-time path). All deploy DATA (dist/manifest, deploy/
# {registry,config}) roots here, NOT the framework.
WORKSPACE = Path(
    os.environ.get("THEIA_WORKSPACE")
    or os.environ.get("THEIA_INVOCATION_CWD")
    or os.getcwd()
).resolve()
# Running inside the framework checkout itself → workspace IS the framework.
if not (WORKSPACE / "manifest").is_dir() and not (WORKSPACE / ".theia").is_file() \
        and (THEIA_ROOT / "apps").is_dir():
    # No consuming-workspace markers here and the framework tree is under us:
    # treat the framework as the workspace (the in-repo dev path, unchanged).
    if WORKSPACE == THEIA_ROOT or str(WORKSPACE).startswith(str(THEIA_ROOT)):
        WORKSPACE = THEIA_ROOT

COMPOSE = THEIA_ROOT / "deploy" / "docker-compose.yml"

# ── SWP signing material (app-plane authenticity) ────────────────────────────
# The operator generates an RSA keypair with `theia cert generate`; release-swp
# signs the .mender with the PRIVATE key; colony ships the PUBLIC key to each rig
# (`theia cert copy` uploads it to the S3 provisioning plane) where mender.conf's
# ArtifactVerifyKey points at it and mender-update REFUSES anything not signed by
# it. NEITHER key is ever committed — deploy/signing/ is gitignored and the pair
# is regenerated per deployment/nightly (an ephemeral dir via THEIA_SIGNING_DIR).
SIGNING_DIR = Path(os.environ.get("THEIA_SIGNING_DIR")
                   or (WORKSPACE / "deploy" / "signing"))
SWP_SIGN_KEY = SIGNING_DIR / "theia-swp-signing.key"     # PRIVATE (never leaves)
SWP_VERIFY_KEY = SIGNING_DIR / "theia-swp-verify.pub"    # PUBLIC (shipped to rigs)
# Where colony's provision pulls the verify key from, and drops it on the rig.
SWP_VERIFY_S3_KEY = "provisioning/artifact-verify-key.pem"
SWP_VERIFY_RIG_PATH = "/etc/mender/artifact-verify-key.pem"
# provision/orchestrate/cleanup moved OUT to the `colony` repo (the deploy adapter):
# theia's deploy surface is now `manifest`/`dist`/`release` (emit the per-rig
# bundle to S3 — theia release <svc> --s3 ships the runtime debs + manifest+config;
# release-swp ships the app SWP). colony pulls the manifest FROM S3 (no local
# workspace) and resolves the host from Mender — the deploy/registry is GONE
# (registry-free). See docs/tasks/BACKLOG/repo-separation.md. (COMPOSE stays.)


def _run(argv: list[str], cwd: "Path | None" = None) -> int:
    """Run a command (default cwd = WORKSPACE), streaming output; return rc.

    Injects WORKSPACE onto PYTHONPATH so a subprocess (`artheia
    generate-manifest manifest.rig`) can import the workspace's own rig +
    generated manifest modules (manifest.rig imports manifest.apps.manifest). Python
    doesn't put cwd on sys.path for console-script entry points, so we do it.

    `cwd` overrides the working dir — e.g. a framework bazel build runs from
    THEIA_ROOT when the consuming workspace has no MODULE.bazel of its own."""
    if argv[:2] == ["bazel", "build"]:
        # what is built to be laid somewhere says which commit it is (tdb info)
        argv = [*argv[:2], "--stamp", f"--workspace_status_command={THEIA_ROOT / 'tools' / 'workspace_status.sh'}", *argv[2:]]
    print(f"$ {' '.join(argv)}", file=sys.stderr)
    env = os.environ.copy()
    ws = str(WORKSPACE)
    # Build the PYTHONPATH prefix. WORKSPACE lets a subprocess (`artheia
    # generate-manifest manifest.rig`) import the workspace's rig + generated
    # manifest modules. BUT: when the subprocess runs with cwd=WORKSPACE (the
    # framework checkout), Python auto-adds cwd to sys.path, and the source-tree
    # `artheia/` DIRECTORY there shadows the editable-installed `artheia` PACKAGE
    # as a bare namespace portion — so `from artheia import __version__` fails
    # (the real artheia/artheia/__init__.py never runs). Prepend the package's
    # real parent (THEIA_ROOT/artheia) so the installed package wins. Absent in a
    # pip-installed consuming workspace (no source tree) → harmless no-op.
    prefix = [ws]
    # THEIA_ROOT on the path too, for the source-tree standalone services rig
    # (manifest/services/rig.py) which imports `manifest.services.*` relative to
    # the framework checkout. The generated consuming-workspace rig no longer
    # relies on this — it loads the framework's services manifest BY PATH from
    # $THEIA_ROOT/manifest/ (theia.py `_load_services_manifest` in the rig
    # template), so no generic top-level `manifest` package leaks onto the user's
    # PYTHONPATH via the deb. Skipped when ws IS the framework (already on cwd).
    if str(THEIA_ROOT) != ws:
        prefix.append(str(THEIA_ROOT))
    artheia_parent = THEIA_ROOT / "artheia"
    if (artheia_parent / "artheia" / "__init__.py").is_file():
        prefix.insert(0, str(artheia_parent))
    env["PYTHONPATH"] = os.pathsep.join(
        prefix + ([env["PYTHONPATH"]] if env.get("PYTHONPATH") else []))
    # The generators walk sets of names: with Python's random hash seed the same model gave files in another order at each run,
    # and a package built twice from one commit had other checksums. One seed, so a build can be checked by building it again.
    env.setdefault("PYTHONHASHSEED", "0")
    try:
        return subprocess.call(argv, env=env,
                               cwd=str(cwd) if cwd is not None else None)
    except FileNotFoundError as e:
        print(f"theia: {e}", file=sys.stderr)
        return 127
    except KeyboardInterrupt:
        return 130


# TIPC address-collision gate. The .art aggregators that, followed recursively,
# union the WIDEST cross-FC node set for the deploy — so a duplicate (type,
# instance) across DIFFERENT FCs (e.g. com's ComDaemon vs per's PerManager both
# claiming 0x80010008) is caught here, before manifests/dist are built. TIPC
# routes purely by address, so a collision is a silent runtime mis-wire.
_ADDRESS_CHECK_ARTS = (
    "system/services/cluster.art",   # all platform FCs (com + per + …)
    "system/system.art",             # demo + supervisor (+ whatever the ws adds)
)


def _check_tipc_addresses() -> int:
    """Run `artheia check-addresses` over the deploy aggregators before any
    manifest/dist generation. Returns 0 if all node TIPC addresses are
    distinct system-wide; non-zero (and prints the clash) otherwise — the
    caller MUST abort generation on a non-zero return."""
    for art in _ADDRESS_CHECK_ARTS:
        if not (WORKSPACE / art).is_file():
            continue                       # aggregator absent in this layout
        if (rc := _run(["artheia", "check-addresses", art])) != 0:
            print(f"theia: TIPC address collision in {art} — fix the .art "
                  "(pick a distinct `tipc type=…`) before generating "
                  "manifests.", file=sys.stderr)
            return rc
    return 0


# --- commands: each takes pass-through args, returns an exit code -----------

def cmd_rig(args: list[str]) -> int:
    """docker compose {up|down|status} the deploy stack.

      theia rig up [args…]     docker compose up -d the stack
      theia rig down [args…]   docker compose down the stack
      theia rig status         the stack's containers + the LIVE cluster (rtdb)
    """
    if not args or args[0] not in ("up", "down", "status"):
        print("usage: theia rig {up|down|status} [compose-args...]",
              file=sys.stderr)
        return 2
    if args[0] == "status":
        return _rig_status(args[1:])
    action, extra = args[0], list(args[1:])
    # `up` detaches by default so the shell returns; pass -d/--detach to keep.
    if action == "up" and not any(a in ("-d", "--detach") for a in extra):
        extra = ["-d", *extra]
    return _run(["docker", "compose", "-f", str(COMPOSE), action, *extra])


def _rig_status(args: list[str]) -> int:
    """`theia rig status` — the deploy stack's containers + the LIVE cluster.

    Two views:
      1. DOCKER: the compose stack's containers (name / state / uptime), from
         `docker compose ps` — so you see which theia-<machine> boards are up.
      2. CLUSTER: the running system pulled from rtdb over com's gRPC (:7700):
         the machines (instance/name/host/present) and a per-machine FC count.
    Best-effort: a view that can't be reached (no docker / com not up yet) is
    reported, not fatal. `--target host:port` overrides com's endpoint for rtdb.
    """
    import json as _json

    target = None
    for i, a in enumerate(args):
        if a == "--target" and i + 1 < len(args):
            target = args[i + 1]

    # ── 1. DOCKER: the compose stack ──────────────────────────────────────────
    print("── docker stack ──────────────────────────────────────────────")
    if not shutil.which("docker"):
        print("  docker not found — skipping the container view")
    else:
        # JSON so we render a stable table regardless of the docker CLI version.
        r = subprocess.run(
            ["docker", "compose", "-f", str(COMPOSE), "ps", "--all",
             "--format", "json"],
            capture_output=True, text=True)
        rows = []
        if r.returncode == 0 and r.stdout.strip():
            # `compose ps --format json` emits either a JSON array or NDJSON
            # (one object per line) depending on the version — handle both.
            txt = r.stdout.strip()
            try:
                rows = _json.loads(txt)
                if isinstance(rows, dict):
                    rows = [rows]
            except _json.JSONDecodeError:
                rows = [_json.loads(ln) for ln in txt.splitlines() if ln.strip()]
        if not rows:
            print("  (no stack containers — `theia rig up` to start them)")
        else:
            print(f"  {'CONTAINER':<20} {'STATE':<10} {'STATUS'}")
            for c in rows:
                name = c.get("Name") or c.get("name") or "?"
                state = c.get("State") or c.get("state") or "?"
                status = c.get("Status") or c.get("status") or ""
                print(f"  {name:<20} {state:<10} {status}")

    # ── 2. CLUSTER: the live system via rtdb (com gRPC :7700) ─────────────────
    print("\n── live cluster (rtdb → com :7700) ───────────────────────────")
    rtdb = shutil.which("rtdb") or str(WORKSPACE / ".venv" / "bin" / "rtdb")
    if not Path(rtdb).exists():
        print("  rtdb not on PATH / .venv — skipping the cluster view")
        return 0

    def _rtdb(sub: list[str]) -> "tuple[int, str]":
        cmd = [rtdb, *(["--target", target] if target else []), *sub]
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=20)
        return p.returncode, (p.stdout or p.stderr)

    try:
        rc, out = _rtdb(["machines"])
    except Exception as e:  # noqa: BLE001 — com not up / no route
        print(f"  com not reachable ({e}) — is the stack up + com listening?")
        return 0
    if rc != 0 or "INST" not in out:
        print("  com not reachable — is the stack up + com listening on :7700?")
        if out.strip():
            print("  " + out.strip().splitlines()[-1])
        return 0
    # Echo the machines table (rtdb already formats INST/MACHINE/PRESENT/HOST).
    for ln in out.strip().splitlines():
        print("  " + ln)

    # Per-machine FC count. Pull the AGGREGATE `ps` ONCE and bucket the rows by
    # their machine-name prefix (com name-prefixes every node in the merged tree:
    # "master/com", "compute/shwa", …). This is robust regardless of whether a
    # per-machine selector resolves on this stack — one call, correct counts.
    try:
        _rc, pout = _rtdb(["ps"])
    except Exception:  # noqa: BLE001
        return 0
    counts: "dict[str, int]" = {}
    for ln in pout.strip().splitlines()[1:]:          # skip the header row
        # the NAME column carries "<machine>/<fc>"; find it (the token with a '/').
        tok = next((t for t in ln.split() if "/" in t), None)
        if tok:
            counts[tok.split("/", 1)[0]] = counts.get(tok.split("/", 1)[0], 0) + 1
    if counts:
        print("\n  FCs per machine:")
        for name in sorted(counts):
            print(f"    {name:<12} {counts[name]} FC(s)")
    return 0



def _is_framework_target(target: str) -> bool:
    """A bazel label OWNED by the framework (built in THEIA_ROOT), vs the
    workspace's own app targets. //platform/... and //services/... are the
    framework; //apps/... (and anything else) is the workspace's."""
    pkg = target.lstrip("/").split(":", 1)[0]
    return pkg.startswith(("platform/", "services/"))


def _bazel_bin(target: str) -> Path:
    """//pkg/dir:name -> <root>/bazel-bin/pkg/dir/name. Framework targets read
    from THEIA_ROOT's bazel-bin; the workspace's own app targets from WORKSPACE's
    (or THEIA_ROOT's when the workspace has no MODULE.bazel)."""
    pkg, name = target.lstrip("/").split(":", 1)
    if _is_framework_target(target):
        root = THEIA_ROOT
    else:
        root = WORKSPACE if (WORKSPACE / "MODULE.bazel").is_file() else THEIA_ROOT
    return root / "bazel-bin" / pkg / name


def _pero_theia_root() -> "Path | None":
    """Resolve the local path for the `pero_theia` bazel module from the
    workspace MODULE.bazel's `local_path_override`. Returns None when the
    workspace has no MODULE.bazel or no such override (registry dep)."""
    mod = WORKSPACE / "MODULE.bazel"
    if not mod.is_file():
        return None
    import re as _re
    text = mod.read_text()
    m = _re.search(
        r'local_path_override\s*\(\s*module_name\s*=\s*"pero_theia"\s*,\s*'
        r'path\s*=\s*"([^"]+)"', text)
    if not m:
        return None
    p = Path(m.group(1))
    return p if p.is_absolute() else (WORKSPACE / p).resolve()


def _deb_mode() -> bool:
    """True when the pero_theia bazel module (or THEIA_ROOT) is an INSTALLED
    prefix (the debs), not a full source checkout.

    Two cases:
    - THEIA_ROOT has a prebuilt supervisor under bin/ → installed deb, no source.
    - The workspace MODULE.bazel has a local_path_override for pero_theia that
      points to an installed prefix (lacks platform/supervisor/main/BUILD.bazel).
      This is the consuming-workspace-alongside-source-checkout case: THEIA_ROOT
      points to the source tree but @pero_theia is the deb at /opt/theia."""
    if (THEIA_ROOT / "bin" / "supervisor").is_file():
        return True
    proot = _pero_theia_root()
    if proot and not (proot / "platform" / "supervisor" / "main").is_dir():
        return True
    return False


def _prebuilt_bin(name: str) -> "Path | None":
    """The prebuilt framework binary <name> under the installed prefix
    (THEIA_ROOT/bin/<name>), or None if absent. The deb-mode source for the
    supervisor + the ARA service FCs (com/per/sm/ucm/log/shwa)."""
    p = THEIA_ROOT / "bin" / name
    return p if p.is_file() else None


#: The framework supervisor runtime binary. It is the platform runtime, NOT a
#: process in any rig's manifest — `serialize-manifest` never emits it — so the
#: install path carries it as a fixed target. It is built/staged separately and
#: lands at install/<machine>/supervisor (not bin/).
_SUPERVISOR_TARGET = "//platform/supervisor/main:supervisor"


def _load_install_components(manifest_root: Path, machine: str):
    """Read the generated AUTOSAR execution.json and return what to build/stage.

    The deploy MANIFEST is the single source of truth — no hardcoded binary
    list. `artheia serialize-manifest` writes
    ``<manifest_root>/<machine>/execution.json`` whose ``processes[]`` each carry
    ``name`` (the staged ``bin/<name>`` leaf), ``executable`` (the bazel label),
    ``machine`` and ``start_cmd`` (``bin/<name>``).

    Returns ``(supervisor_target, {name: target})`` over the processes ON THIS
    machine (install stages one machine at a time). The supervisor is the fixed
    framework runtime (`_SUPERVISOR_TARGET`) — it is not in the manifest, so it's
    returned split out (it lands at ``<dest>/supervisor``, not ``bin/``).

    Returns ``(_SUPERVISOR_TARGET, {})`` for a host/admin machine (no processes
    on it) — the caller stages just machines.json, no supervisor tree. Raises if
    the per-machine execution.json is missing."""
    import json

    execjson = manifest_root / machine / "execution.json"
    if not execjson.is_file():
        raise FileNotFoundError(
            f"no execution.json at {execjson} — "
            f"`artheia serialize-manifest` must run first")
    data = json.loads(execjson.read_text())
    binaries: dict[str, str] = {}
    for p in data.get("processes", []):
        if p.get("machine") != machine:
            continue
        if not p.get("bazel_buildable", True):
            continue
        name, target = p.get("name"), p.get("executable")
        if not name or not target:
            continue
        binaries[name] = target
    return _SUPERVISOR_TARGET, binaries


def _install_dir(args: list[str]) -> Path:
    """install/<machine>/ — the machine from the arg, else $THEIA_MACHINE, else
    the single staged machine under install/ (a single-host workspace needs no
    name), else 'central'."""
    # The first POSITIONAL arg. Skip the values of value-taking options, or
    # `theia start -d --instance 2` would take "2" as the machine name.
    _valued = {"--instance", "--machine", "--timeout", "--data"}
    machine, skip = None, False
    for a in args:
        if skip:
            skip = False
            continue
        if a in _valued:
            skip = True
            continue
        if not a.startswith("-"):
            machine = a
            break
    if machine is None:
        machine = os.environ.get("THEIA_MACHINE")
    if machine is None:
        root = WORKSPACE / "install"
        staged = [d.name for d in root.iterdir()
                  if (d / "supervisor").is_file()] if root.is_dir() else []
        machine = staged[0] if len(staged) == 1 else "central"
    return WORKSPACE / "install" / machine


def _sup_pidfile(dest: Path) -> Path:
    return dest / "supervisor.pid"


def _tipc_addr_bound(tipc_type: int, instance: int) -> bool:
    """True if a TIPC name (type, instance) is currently published on this host.

    Reads `tipc nametable show` and checks for any row whose Type matches and
    whose [Lower, Upper] range covers `instance`. Used by `theia start` to detect
    a cross-workspace supervisor already bound at the same address (the pidfile
    guard is per-workspace and can't see it). Best-effort: if `tipc` is missing or
    errors, returns False (don't block a start on a tooling gap)."""
    try:
        out = subprocess.run(["tipc", "nametable", "show"],
                             capture_output=True, text=True, timeout=5).stdout
    except (FileNotFoundError, subprocess.SubprocessError):
        return False
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 3 or not parts[0].isdigit():
            continue          # header / malformed
        try:
            row_type, lower, upper = int(parts[0]), int(parts[1]), int(parts[2])
        except ValueError:
            continue
        if row_type == tipc_type and lower <= instance <= upper:
            return True
    return False


def cmd_start(args: list[str]) -> int:
    """Run the staged supervisor from install/<machine>/ (default central).

    The supervisor forks every child from executor.json; bring the whole stack
    up with one verb instead of the hand-typed
    `THEIA_SUPERVISOR_MANIFEST=… ./supervisor`.

    FOREGROUND by default: the supervisor's output streams to THIS terminal and
    `theia start` blocks until it exits (Ctrl-C stops the whole stack cleanly).
    Pass -d / --detach to run it in the BACKGROUND instead — setsid'd so it
    outlives this shell, output → install/<machine>/supervisor.log, `theia stop`
    brings it down. Either way a pidfile is written; idempotent (refuses if one
    is already up).

    Pass an INSTANCE via `--instance N` (default 0)."""
    if "-h" in args or "--help" in args:
        print(cmd_start.__doc__, file=sys.stderr)
        return 0
    detach = "-d" in args or "--detach" in args
    dest = _install_dir(args)
    sup = dest / "supervisor"
    if not sup.is_file():
        print(f"theia: {sup} not found — run `theia install` first.",
              file=sys.stderr)
        return 1

    pidfile = _sup_pidfile(dest)
    if pidfile.is_file():
        try:
            old = int(pidfile.read_text().strip())
            os.kill(old, 0)  # still alive?
            print(f"theia: supervisor already running (pid {old}); "
                  f"`theia stop` first.", file=sys.stderr)
            return 1
        except (ValueError, ProcessLookupError, PermissionError):
            pidfile.unlink(missing_ok=True)  # stale

    instance = "0"
    for i, a in enumerate(args):
        if a == "--instance" and i + 1 < len(args):
            instance = args[i + 1]

    # Machine instance = the TIPC instance every node on this machine binds
    # (central=0, compute=1, …). Resolve it from this machine's machine.json
    # (Machine.machine_index), so the supervisor binds its ctl at supervisor:N and
    # sets THEIA_NODE_TIPC per child shifted to N. An explicit --instance arg wins;
    # else machine.json's index; else 0 (single-machine / legacy — unchanged).
    machine_instance = instance
    _manifest_idx = None   # this machine's index in the rig's manifest, if any
    mname = dest.name
    for mj in (WORKSPACE / "install" / "manifest" / mname / "machine.json",
               dest / "machine.json"):
        try:
            import json as _json
            _m = _json.loads(mj.read_text())
            idx = (_m.get("machine") or _m).get("machine_index")
            if idx is not None:
                _manifest_idx = int(idx)
                break
        except (OSError, ValueError, KeyError, TypeError):
            continue
    if instance == "0" and _manifest_idx is not None:  # no explicit override
        machine_instance = str(_manifest_idx)
    # ISOLATED stack: an explicit --instance N on a machine the rig itself calls
    # 0 (or a rig with no index) is a second, independent dev stack on this host,
    # not machine N of a multi-machine rig. Its processes must PG-join and
    # heartbeat to THEIR OWN supervisor (:N), not whichever stack holds :0.
    # Machine N of a real rig keeps the master (:0) as its PG registry.
    _isolated = instance != "0" and not _manifest_idx

    # FAIL-FAST on a cross-workspace TIPC address collision. The supervisor's ctl
    # binds a FIXED TIPC address 0x80020001:<machine_instance>. The pidfile guard
    # above only sees THIS workspace's supervisor — a supervisor from a DIFFERENT
    # workspace (its own pidfile) that co-binds the same address is invisible to
    # it. Since TIPC name binds are SEQPACKET-anycast, two co-bound supervisors
    # make a probe (tdb ps / GetTree) land nondeterministically on either one (or
    # time out if one is crash-looping). One host = one supervisor per address:
    # two dev stacks that must coexist need distinct TIPC NETIDs — the netid is
    # per network namespace, so a distinct netid puts each stack in its own TIPC
    # cluster and the addresses stop colliding. Refuse to start rather than
    # silently co-bind.
    _sup_bound = _tipc_addr_bound(0x80020001, int(machine_instance))
    if _sup_bound:
        print(f"theia: a supervisor is ALREADY bound at TIPC 0x80020001:"
              f"{machine_instance} on this host (not from this workspace — its "
              f"pidfile is separate).\n"
              f"  Two supervisors sharing one TIPC address anycast-collide: "
              f"`tdb ps` / probes hit the wrong one or time out.\n"
              f"  Fix: stop the other stack (`theia stop` in its workspace).\n"
              f"  To run both at once they need separate TIPC clusters — the "
              f"netid is per NETWORK NAMESPACE, so either give each stack its "
              f"own netns, or move one to a distinct netid "
              f"(`sudo tipc node set netid <n>`, only settable while no TIPC "
              f"sockets/bearers are up; the deploy path passes THEIA_TIPC_NETID "
              f"— see platform/runtime/ota/theia-run.sh).",
              file=sys.stderr)
        return 1

    log = dest / "supervisor.log"
    # THEIA_INSTALL_DIR: colon-separated list of dirs the supervisor scans to
    # resolve each child's relative start_cmd (e.g. "bin/crypto"). First match
    # wins. In deb mode the framework FCs (com/per/etc.) are under /opt/theia/bin,
    # and the local user app bins are under <dest>/current/bin — list both so a
    # mixed rig (deb framework + local app) works without a `current` flip.
    # In source mode everything was staged to <dest>/current/bin by theia install.
    _dest_abs = str(dest.resolve())
    _install_dirs = _dest_abs + "/current"
    if _deb_mode():
        _install_dirs = str(THEIA_ROOT.resolve()) + ":" + _install_dirs
    env = {
        **os.environ,
        "THEIA_SUPERVISOR_MANIFEST": "config/executor.json",
        "THEIA_INSTALL_DIR": _install_dirs,
        # Per-FC config is read THROUGH current: a forked FC (cwd=releases/local)
        # with the executor's relative THEIA_CONFIG_DIR=config resolves to
        # releases/local/config → ../../config = <dest>/config (the symlink
        # _stage_local lays). No $ROOT anchoring — matches the two-plane OTA model
        # (init_config resolves relative config against CWD=current).
        "THEIA_ROOT_DIR": _dest_abs,
        # The cluster machine index — a supervisor BOOT knob (not a node address):
        # the supervisor reads it to shift each CHILD's --tipc instance by N when
        # it builds the child's argv. The supervisor's OWN ctl address is passed
        # via --tipc below (ARG-only, like every node).
        "THEIA_MACHINE_INSTANCE": machine_instance,
    }
    if _isolated:
        # Read by PgClient + HeartbeatPublisher (inherited by every child).
        env["THEIA_PG_SUPERVISOR_INSTANCE"] = instance
    # The cluster manifest ROOT (machines.json + per-machine machine.json). The
    # supervisor passes it down to every child it forks; com reads it to map a
    # TIPC instance back to a machine NAME (central/compute) for per-machine
    # telemetry labels. Only set when a cluster manifest exists next to the
    # install (a single-machine dev stack has none → com falls back to "mN").
    for _mroot in (WORKSPACE / "install" / "manifest", dest.parent):
        if (_mroot / "machines.json").is_file():
            env["THEIA_MACHINE_MANIFEST"] = str(_mroot)
            break
    # mTLS opt-in (mirrors platform/runtime/ota/theia-run.sh): when this machine's certs
    # are staged (install/<machine>/certs or dist/manifest/<machine>/certs),
    # export THEIA_COM_TLS_* so the forked com children SERVE mutual TLS. The
    # supervisor inherits + passes it down. No certs → com stays plaintext (the
    # local dev default). `theia observer` REQUIRES these, so staging certs is
    # how you flip the whole loop (com server + GUI/rtdb clients) to TLS.
    for _cdir in (dest / "certs", WORKSPACE / "dist" / "manifest" / dest.name / "certs"):
        if (_cdir / "server.crt").is_file() and (_cdir / "server.key").is_file():
            env["THEIA_COM_TLS_CERT"] = str(_cdir / "server.crt")
            env["THEIA_COM_TLS_KEY"] = str(_cdir / "server.key")
            if (_cdir / "ca.crt").is_file():
                env["THEIA_COM_TLS_CA"] = str(_cdir / "ca.crt")
            print(f"theia start: mTLS on — com serves TLS from {_cdir}",
                  file=sys.stderr)
            break
    # Bundled shared libs the FCs link at runtime (per → libetcd-cpp-api.so). In
    # sibling-source mode the .so lives under THEIA_ROOT (not on the loader path
    # + the bazel binary's RPATH breaks once staged to install/bin/); in deb mode
    # /opt/theia/lib is ldconfig'd already but adding it is harmless. Prepend so
    # the forked children find them without a manual `export LD_LIBRARY_PATH`.
    _libdirs = [p for p in (
        THEIA_ROOT / "third_party" / "etcd-cpp-apiv3" / "install" / "lib",
        Path("/opt/theia/lib"),
    ) if p.is_dir()]
    if _libdirs:
        prev = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = os.pathsep.join(
            [str(p) for p in _libdirs] + ([prev] if prev else []))
    # Detach mode (-d): its own session so it outlives this process, output → log.
    # Foreground mode (default): inherit this terminal's stdout/stderr and block
    # on the supervisor until it exits. start_new_session=True == setsid → the
    # supervisor leads its own session (its children already setsid per-worker);
    # in foreground we DON'T setsid so Ctrl-C's SIGINT reaches it via the tty.
    logf = open(log, "ab") if detach else None
    # The supervisor's own SupervisorCtl address is ARG-driven like every node:
    # --tipc=supervisor_ctl=<type>:<machine_index>. Instance-only (":N") keeps the
    # compiled type 0x80020001. central → :0, compute → :1.
    sup_argv = ["./supervisor"]
    if machine_instance != "0":
        sup_argv.append(f"--tipc=supervisor_ctl=:{machine_instance}")
    # Dev-stack TIPC isolation: honor THEIA_TIPC_NETID (same knob theia-run.sh
    # uses on deployed rigs) — a distinct netid keeps this stack from cross-
    # talking with another dev's `theia start` sharing this host's namespace.
    # Best-effort: the netid only changes while no TIPC sockets are up.
    _netid = os.environ.get("THEIA_TIPC_NETID", "")
    if _netid:
        r = subprocess.run(["tipc", "node", "set", "netid", _netid],
                           capture_output=True, text=True)
        if r.returncode == 0:
            print(f"theia: TIPC netid set to {_netid}", file=sys.stderr)
        else:
            print(f"theia: WARNING — could not set TIPC netid {_netid} "
                  f"({(r.stderr or r.stdout).strip()}); sockets already up? "
                  f"This stack may cross-talk with another cluster.",
                  file=sys.stderr)
    proc = subprocess.Popen(
        sup_argv, cwd=str(dest), env=env,
        # detach: output → log, no tty; foreground: inherit this terminal.
        stdout=logf, stderr=(subprocess.STDOUT if detach else None),
        stdin=subprocess.DEVNULL,
        start_new_session=detach,
    )
    pidfile.write_text(str(proc.pid) + "\n")
    import time

    if detach:
        print(f"theia: supervisor up (pid {proc.pid}, instance {instance}, "
              f"machine {machine_instance}) — log: {log}", file=sys.stderr)
        # Brief liveness check: if it died immediately (bad manifest / port in
        # use), surface the tail rather than leave a stale pidfile.
        time.sleep(1.0)
        if proc.poll() is not None:
            pidfile.unlink(missing_ok=True)
            print(f"theia: supervisor exited immediately (rc={proc.returncode}); "
                  f"tail of {log}:", file=sys.stderr)
            _run(["tail", "-n", "15", str(log)])
            return 1
        # First-boot config seed (see _seed_defaults). Skip with --no-seed.
        if "--no-seed" not in args:
            _seed_defaults(int(instance) if _isolated else None)
        return 0

    # ── FOREGROUND (default) ──────────────────────────────────────────────
    print(f"theia: supervisor up (pid {proc.pid}, instance {instance}, "
          f"machine {machine_instance}) — foreground, Ctrl-C to stop "
          f"(-d to background)", file=sys.stderr)
    # Seed after per has had a moment to come up, WITHOUT blocking the foreground
    # stream: a background thread runs the (idempotent, best-effort) seed while
    # we wait on the supervisor. Skip with --no-seed.
    if "--no-seed" not in args:
        import threading

        def _delayed_seed():
            time.sleep(2.0)
            if proc.poll() is None:      # still up
                _seed_defaults(int(instance) if _isolated else None)
        threading.Thread(target=_delayed_seed, daemon=True).start()
    # Block on the supervisor. On Ctrl-C, SIGINT already reached it via the tty
    # (same process group); wait for its clean shutdown, then reap the pidfile.
    try:
        rc = proc.wait()
    except KeyboardInterrupt:
        try:
            proc.wait(timeout=10)
        except (subprocess.TimeoutExpired, KeyboardInterrupt):
            proc.terminate()
        rc = proc.returncode if proc.returncode is not None else 0
    pidfile.unlink(missing_ok=True)
    return rc if rc and rc > 0 else 0


def _seed_defaults(per_instance: "int | None" = None) -> None:
    """Seed declared config defaults into etcd via services/per (first-boot).

    Generates the schema + config-defaults from the workspace's .art trees and
    runs tools/migrate/seed.py's idempotent `defaults` action. per must be up and
    reachable (give it a moment after the supervisor forks it). Best-effort: any
    failure is logged, never fatal."""
    import tempfile
    import time

    import json as _json

    # Seed EVERY config-bearing node's declared defaults into etcd — not just the
    # demo nodes. gen-config-defaults/gen-schema resolve compositions per-PACKAGE
    # (the cluster forward-decl stubs in system/system.art carry no prototypes),
    # so we run them over EACH FC's package.art (canonical symlink path — needed
    # for cross-package imports) + the demo, then MERGE. gen-config-defaults emits
    # art_package+proto_type per config so seed.py resolves each FC's proto class
    # dynamically via the probe codec. (Was a single system/apps/package.art →
    # FwConfig/PhmConfig/NmConfig/… never reached etcd.)
    arts = sorted((WORKSPACE / "system" / "services").glob("*/package.art"))
    # The workspace's OWN app packages (system/<name>/{package,component}.art) —
    # any config{} their nodes declare seeds the same way the FCs' do. Skip the
    # aggregator and the services dir (already globbed above). parse_file merges
    # sibling pairs, so listing both siblings just re-yields the same configs
    # (the merge dedupes by node key).
    for pat in ("*/package.art", "*/component.art"):
        for a in sorted((WORKSPACE / "system").glob(pat)):
            if a.parent.name != "services":
                arts.append(a)
    if not arts:
        return
    tmp = Path(tempfile.gettempdir())
    schema = tmp / "theia_seed_schema.json"
    defs   = tmp / "theia_seed_defaults.json"

    def _merge_gen(verb: str, out: Path) -> bool:
        """Run `artheia <verb>` over every FC art + demo, merging the per-art
        `configs` dicts into one {package, configs} file. A single art failing is
        skipped (best-effort), not fatal."""
        merged = {"package": "system", "configs": {}}
        any_ok = False
        per_art = tmp / f"_seed_{verb}_part.json"
        for a in arts:
            if _run(["artheia", verb, str(a), "--out", str(per_art)]) != 0:
                continue
            try:
                part = _json.loads(per_art.read_text())
            except Exception:  # noqa: BLE001
                continue
            merged["configs"].update(part.get("configs", {}))
            any_ok = True
        if any_ok:
            out.write_text(_json.dumps(merged, indent=2) + "\n")
        return any_ok

    try:
        if not _merge_gen("gen-schema", schema):
            print("theia: seed skipped — gen-schema failed.", file=sys.stderr)
            return
        if not _merge_gen("gen-config-defaults", defs):
            print("theia: seed skipped — gen-config-defaults failed.",
                  file=sys.stderr)
            return
        # per is forked by the supervisor and binds its TIPC port a few seconds
        # in (after the etcd connect). Retry the (idempotent) seed until it lands
        # or a ~20s budget runs out — the ConnectionError on a not-yet-bound per
        # is the expected early miss, not a real failure.
        # seed.py is FRAMEWORK tooling (tools/migrate/ — it moved out of the
        # retired demo/migration/); the workspace only supplies the .art trees.
        seed_py = THEIA_ROOT / "tools" / "migrate" / "seed.py"
        if not seed_py.is_file():
            print("theia: seed skipped — tools/migrate/seed.py not found "
                  f"under {THEIA_ROOT}.", file=sys.stderr)
            return
        seed = [sys.executable, str(seed_py), "defaults",
                "--defaults", str(defs), "--schema", str(schema),
                "--workspace", str(WORKSPACE)]
        # An ISOLATED stack (theia start --instance N) runs its OWN per at :N; a
        # rig's machine N keeps the master's per (:0), like the pg registry.
        if per_instance is not None:
            seed += ["--instance", str(per_instance)]
        for _ in range(7):
            time.sleep(3.0)
            if subprocess.call(seed, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL) == 0:
                print("theia: config defaults seeded (idempotent).",
                      file=sys.stderr)
                return
        print("theia: config-defaults seed did not land within ~20s "
              "(per slow to start, or etcd away?) — non-fatal; run `tools/migrate/seed.py "
              "defaults` manually.", file=sys.stderr)
    except Exception as e:  # noqa: BLE001 — best-effort, never fail the start
        print(f"theia: config-defaults seed errored ({e}) — non-fatal.",
              file=sys.stderr)


def cmd_stop(args: list[str]) -> int:
    """Stop the supervisor started by `theia start` (graceful SIGTERM).

    SIGTERM triggers the supervisor's shutdown_subtree() — it SIGTERMs→reaps→
    SIGKILLs each child's process group, then exits. Children also carry
    PR_SET_PDEATHSIG, so even a hard kill wouldn't orphan them. Reads the
    pidfile; waits up to ~10s for a clean exit before escalating to SIGKILL."""
    import signal
    import time

    if "-h" in args or "--help" in args:
        print(cmd_stop.__doc__, file=sys.stderr)
        return 0
    dest = _install_dir(args)
    pidfile = _sup_pidfile(dest)
    if not pidfile.is_file():
        print(f"theia: no pidfile at {pidfile} — supervisor not started by "
              f"`theia start` (or already stopped).", file=sys.stderr)
        return 0
    try:
        pid = int(pidfile.read_text().strip())
    except ValueError:
        pidfile.unlink(missing_ok=True)
        return 0

    try:
        os.kill(pid, signal.SIGTERM)
    except ProcessLookupError:
        pidfile.unlink(missing_ok=True)
        print("theia: supervisor already gone.", file=sys.stderr)
        return 0
    print(f"theia: SIGTERM → supervisor {pid}; waiting for clean shutdown…",
          file=sys.stderr)
    # The supervisor shuts children down SEQUENTIALLY, each up to its own
    # SIGTERM→SIGKILL grace window. Most FCs now exit promptly (interruptible
    # heartbeat); com/per still consume their ~5s grace on external-resource
    # teardown (gRPC server / etcd client), so a full tree is ~12s. 20s budget
    # covers it with margin before escalating.
    for _ in range(200):  # 200 × 0.1s = 20s
        time.sleep(0.1)
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            pidfile.unlink(missing_ok=True)
            print("theia: supervisor stopped.", file=sys.stderr)
            return 0
    # Didn't exit in time — escalate.
    print("theia: supervisor didn't exit in 20s; SIGKILL.", file=sys.stderr)
    try:
        os.kill(pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    pidfile.unlink(missing_ok=True)
    return 0


def cmd_clean(args: list[str]) -> int:
    """Remove install artifacts and optionally run bazel clean.

        theia clean [--bazel] [--all]

    Symmetric counterpart to `theia install`:

      install/             — remove the entire staged tree (all machines)
      install/manifest/    — remove the serialized per-machine manifests
      dist/manifest/       — remove the dist manifest output (theia manifest)

    Flags:
      --bazel   also run `bazel clean` in both THEIA_ROOT and WORKSPACE
      --all     same as --bazel (convenience alias)
      -h/--help show this message

    Does NOT stop a running supervisor — run `theia stop` first if needed.
    Safe to run on a workspace with no install/ dir (no-op, exit 0)."""
    if "-h" in args or "--help" in args:
        print(cmd_clean.__doc__, file=sys.stderr)
        return 0

    run_bazel = "--bazel" in args or "--all" in args

    removed = []
    for rel in ("install", "dist/manifest"):
        p = WORKSPACE / rel
        if p.exists():
            shutil.rmtree(p)
            removed.append(str(p))

    if removed:
        print(f"theia clean: removed {', '.join(removed)}", file=sys.stderr)
    else:
        print("theia clean: nothing to remove.", file=sys.stderr)

    if run_bazel:
        roots = [THEIA_ROOT]
        if WORKSPACE != THEIA_ROOT and (WORKSPACE / "MODULE.bazel").is_file():
            roots.append(WORKSPACE)
        for root in roots:
            if (rc := _run(["bazel", "clean"], cwd=root)) != 0:
                return rc

    return 0


# The wx supervisor-GUI binary. Bazel lays it out under a per-target bin/ dir.
_OBSERVER_TARGET = "//tools/supervisor-gui:supervisor-gui"


def _client_certs_dir() -> "Path | None":
    """The mTLS material `theia manifest` stages for the local cluster:
    <ws>/dist/manifest/<machine>/certs (preferred) or the install slice
    <ws>/install/<machine>/certs. Returns the dir holding ca.crt + client.{crt,
    key}, preferring 'central', else the first machine dir with a ca.crt; None
    if no dev certs exist. Mirrors rtdb's _default_certs_dir so the GUI + rtdb
    pick the SAME identity."""
    for base in (WORKSPACE / "dist" / "manifest", WORKSPACE / "install"):
        if not base.is_dir():
            continue
        names = ["central", *sorted(p.name for p in base.iterdir() if p.is_dir())]
        for name in names:
            d = base / name / "certs"
            if (d / "ca.crt").is_file():
                return d
    return None


def _probe_send(args: list[str], *, is_call: bool) -> int:
    """Shared impl for `theia cast` / `theia call` — send a message to a node from
    a JSON payload, over TIPC via artheia.probe. Addressing:
      theia {cast|call} <node> <msg_or_op> [--data '{...}'] [--instance N]
                                           [--machine M] [--timeout S]
    <node>/<msg_or_op> resolve against the workspace's system/system.art (which
    imports the app's nodes). --data is a JSON object of the message fields.
    --instance targets a specific CLONE (same TIPC type, that instance) — e.g. one
    of the 10 Counters. --machine shifts the instance by the machine index (the
    per-board clone). A cast with NO --instance is TIPC round-robined across the
    node type's bound ports (the multiplicity demo).
    """
    import json

    def _opt(name, default=None):
        for i, a in enumerate(args):
            if a == name and i + 1 < len(args):
                return args[i + 1]
        return default

    pos = [a for a in args if not a.startswith("-")]
    # skip the values consumed by value-opts so they aren't mistaken for positionals
    _vals = {_opt("--data"), _opt("--instance"), _opt("--machine"), _opt("--timeout")}
    pos = [a for a in pos if a not in _vals]
    if len(pos) < 2:
        verb = "call" if is_call else "cast"
        print(f"usage: theia {verb} <node> <{'op' if is_call else 'msg_type'}> "
              "[--data '{json}'] [--instance N] [--machine M]", file=sys.stderr)
        return 2
    node, msg = pos[0], pos[1]
    data_raw = _opt("--data", "{}")
    try:
        fields = json.loads(data_raw)
        if not isinstance(fields, dict):
            raise ValueError("must be a JSON object")
    except (json.JSONDecodeError, ValueError) as e:
        print(f"theia {'call' if is_call else 'cast'}: bad --data JSON: {e}",
              file=sys.stderr)
        return 2
    instance = _opt("--instance")
    machine = _opt("--machine")
    timeout = float(_opt("--timeout", "2.0"))

    proto_dir = WORKSPACE / "proto"
    try:
        sys.path.insert(0, str(THEIA_ROOT / "artheia"))
        from artheia.gen_server.probe import ArtheiaContext  # noqa: PLC0415
    except Exception as e:  # noqa: BLE001
        print(f"theia: artheia.probe unavailable ({e})", file=sys.stderr)
        return 1
    # Find an .art that DEFINES <node> (carries its tipc address). The probe
    # context resolves nodes from the .art it's given; system.art only IMPORTS the
    # app packages (its own elements are clusters, not nodes), so a node lives in
    # its package's component.art / package.art. Try system.art first (single-node
    # apps whose node is inline), then every component.art / package.art under
    # system/ until one resolves <node>.
    # NOTE: walk with followlinks — a package-consuming workspace maps imported
    # packages into system/ as SYMLINKED dirs (system/<pkg> → the package repo),
    # which Path.glob("**") silently skips; without this, `theia call` cannot
    # resolve any imported-package node. Dedupe by resolved path (a framework
    # symlink tree can alias the same .art twice).
    candidates = [WORKSPACE / "system" / "system.art"]
    _seen: set[str] = set()
    _found: list[Path] = []
    for _root, _dirs, _files in os.walk(WORKSPACE / "system", followlinks=True):
        for _f in sorted(_files):
            if _f in ("component.art", "package.art"):
                _p = Path(_root) / _f
                _r = str(_p.resolve())
                if _r not in _seen:
                    _seen.add(_r)
                    _found.append(_p)
    candidates += sorted(_found, key=lambda q: (q.name != "component.art", str(q)))
    ctx = None
    for art in candidates:
        if not art.exists():
            continue
        # The node's wire types live in the DEFINING package's repo: for an
        # imported package (system/<pkg> symlink → the package repo) the .proto
        # is under THAT repo's proto/, not this workspace's. Anchor proto_root
        # to the resolved .art's own repo (the dir with MODULE.bazel above it),
        # falling back to this workspace's proto/ for local apps.
        _aroot = art.resolve().parent
        while _aroot != _aroot.parent and not (_aroot / "MODULE.bazel").exists():
            _aroot = _aroot.parent
        _proot = _aroot / "proto"
        _pr = _proot if _proot.is_dir() else proto_dir
        try:
            c = ArtheiaContext(str(art), proto_root=str(_pr))
            c.ref(node)          # raises if this .art doesn't define <node>
            ctx = c
            break
        except Exception:  # noqa: BLE001
            continue
    if ctx is None:
        print(f"theia {'call' if is_call else 'cast'}: no .art under "
              f"{WORKSPACE}/system defines node '{node}'.", file=sys.stderr)
        return 1
    import dataclasses
    import os as _os
    # A generic sender probe at a scratch EXTERNAL address (not a .art node). Unique
    # per invocation (pid-derived) so concurrent `theia cast`es don't collide on the
    # reply address.
    probe = ctx.probe_external(0x800100FE, (_os.getpid() & 0x3FFF) + 0x100,
                               name="theia_cli").start()
    try:
        # Resolve the target node ref; apply --instance / --machine as an instance
        # override (the machine shift == machine index added to the base instance).
        tref = ctx.ref(node)
        inst = None
        if instance is not None:
            inst = int(instance)
        if machine is not None:
            base = tref.tipc_instance if inst is None else inst
            inst = base + int(machine)
        target = (dataclasses.replace(tref, tipc_instance=inst)
                  if inst is not None else node)
        where = f" @instance {inst}" if inst is not None else " (round-robin)"
        if is_call:
            print(f"theia call: {node}.{msg}({fields}){where}", file=sys.stderr)
            reply = probe.call(target, msg, timeout=timeout, **fields)
            print(json.dumps(reply, default=str, indent=2))
        else:
            print(f"theia cast: {node} <- {msg}({fields}){where}", file=sys.stderr)
            probe.cast(target, msg, **fields)
            print("cast sent.")
        return 0
    except Exception as e:  # noqa: BLE001
        print(f"theia {'call' if is_call else 'cast'}: {e}", file=sys.stderr)
        return 1
    finally:
        probe.stop()


def cmd_cast(args: list[str]) -> int:
    """cast a message to a node from JSON (test/demo). See _probe_send."""
    if "-h" in args or "--help" in args:
        print(_probe_send.__doc__, file=sys.stderr)
        return 0
    return _probe_send(args, is_call=False)


def cmd_tap(args: list[str]) -> int:
    """record / replay any TIPC interface + any RDS stream (tools/tap/tap.py)."""
    tap_py = THEIA_ROOT / "tools" / "tap" / "tap.py"
    return subprocess.call([sys.executable, str(tap_py), *args])


def cmd_call(args: list[str]) -> int:
    """call a node operation from JSON, print the reply (test/demo)."""
    if "-h" in args or "--help" in args:
        print(_probe_send.__doc__, file=sys.stderr)
        return 0
    return _probe_send(args, is_call=True)


def cmd_observer(args: list[str]) -> int:
    """Launch the supervisor-GUI against the local cluster — ALWAYS over mTLS.

        theia observer [<machine>]

    The GUI binary falls back to an INSECURE channel when no CA is set; that is
    a production-leak hazard, so this verb REFUSES to start it without the dev
    mTLS material `theia manifest` stages under dist/manifest/<machine>/certs/.
    It exports THEIA_COM_TLS_CA/_CLIENT_CERT/_CLIENT_KEY (com REQUIRES the
    client cert when a CA is pinned) + THEIA_TRACE_DECODER_PATH (the pluggable
    pb decoders: the framework's runtime/services .so + the workspace's app .so)
    and points the GUI at the per-machine manifest dir. Build the GUI first
    (bazel build //tools/supervisor-gui:supervisor-gui) — we exec the staged
    binary, building it on demand if missing.

    No certs → hard error with the one-liner to stage them. Never insecure."""
    if "-h" in args or "--help" in args:
        print(cmd_observer.__doc__, file=sys.stderr)
        return 0

    certs = _client_certs_dir()
    need = ["ca.crt", "client.crt", "client.key"]
    if certs is None or any(not (certs / f).is_file() for f in need):
        # No staged mTLS material. The GUI must NEVER run insecure, so generate
        # the dev cert set on demand into dist/manifest/central/certs (the same
        # place `theia manifest` would stage it) rather than fall back to a
        # plaintext channel.
        # gen_dev_certs.sh is a FRAMEWORK tool (THEIA_ROOT/tools), not the
        # consuming workspace's; the certs stage into the WORKSPACE's manifest.
        gen = THEIA_ROOT / "tools" / "gen_dev_certs.sh"
        target = WORKSPACE / "dist" / "manifest" / "central" / "certs"
        if not gen.is_file():
            print("theia observer: no mTLS certs and no tools/gen_dev_certs.sh "
                  "— refusing to launch the GUI insecure.", file=sys.stderr)
            return 2
        print("theia observer: no mTLS certs staged — generating dev certs "
              f"→ {target}", file=sys.stderr)
        target.mkdir(parents=True, exist_ok=True)
        if (rc := _run(["bash", str(gen), str(target), "localhost"])) != 0:
            return rc
        certs = target
        missing = [f for f in need if not (certs / f).is_file()]
        if missing:
            print(f"theia observer: {certs} still missing {missing} after "
                  "gen_dev_certs.sh — refusing to launch insecure.",
                  file=sys.stderr)
            return 2

    # Build on demand, then resolve the staged binary (bazel nests it under a
    # per-target bin/ dir: bazel-bin/tools/supervisor-gui/supervisor-gui/bin/…).
    # The GUI is a FRAMEWORK tool (//tools/...), so it builds + lands under
    # THEIA_ROOT, not the consuming workspace.
    gui = (THEIA_ROOT / "bazel-bin" / "tools" / "supervisor-gui"
           / "supervisor-gui" / "bin" / "supervisor-gui")
    if not gui.is_file():
        print("theia observer: building the GUI "
              f"({_OBSERVER_TARGET})…", file=sys.stderr)
        if (rc := _run(["bazel", "build", _OBSERVER_TARGET],
                       cwd=THEIA_ROOT)) != 0:
            return rc
    if not gui.is_file():
        print(f"theia observer: GUI binary not found at {gui} after build.",
              file=sys.stderr)
        return 1

    manifest_dir = WORKSPACE / "dist" / "manifest"
    env = {
        **os.environ,
        "THEIA_COM_TLS_CA": str(certs / "ca.crt"),
        "THEIA_COM_TLS_CLIENT_CERT": str(certs / "client.crt"),
        "THEIA_COM_TLS_CLIENT_KEY": str(certs / "client.key"),
    }
    # per links libetcd-cpp-api.so; the GUI doesn't, but keep the loader path
    # consistent with `theia start` so a shared deps move doesn't bite.
    _lib = THEIA_ROOT / "third_party" / "etcd-cpp-apiv3" / "install" / "lib"
    if _lib.is_dir():
        prev = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = os.pathsep.join(
            [str(_lib)] + ([prev] if prev else []))

    gui_argv = [str(gui)]
    if manifest_dir.is_dir():
        gui_argv += ["--manifest-dir", str(manifest_dir)]
    print(f"theia observer: mTLS via {certs} → {_OBSERVER_TARGET}",
          file=sys.stderr)
    os.execve(str(gui), gui_argv, env)


def _deep_merge(base, over):
    """Recursively merge `over` INTO `base`, returning the merged value. Dicts
    merge key-by-key; a list of dicts each carrying a "name" merges BY NAME (so
    an executor.json `children` override patches a specific child, e.g. sets
    `run_on_start: false` on `per`, without rewriting the whole array); any
    other scalar/list in `over` REPLACES base. `over` wins on type conflict."""
    if isinstance(base, dict) and isinstance(over, dict):
        out = dict(base)
        for k, v in over.items():
            out[k] = _deep_merge(base[k], v) if k in base else v
        return out
    # Name-keyed list merge: both sides are lists whose elements are dicts with a
    # "name" — merge element-wise by name, keep base order, append new names.
    def _named(lst):
        return (isinstance(lst, list) and lst
                and all(isinstance(e, dict) and "name" in e for e in lst))
    if _named(base) and _named(over):
        out = []
        seen = set()
        for e in base:
            o = next((x for x in over if x["name"] == e["name"]), None)
            out.append(_deep_merge(e, o) if o else e)
            seen.add(e["name"])
        for x in over:                        # new children not in base
            if x["name"] not in seen:
                out.append(x)
        return out
    return over                               # scalar / plain list → replace


# Host-path anchors a deploy/config override may use in string values. Expanded
# ONLY by the local install pass (expand_anchors=True): `theia manifest` bakes
# overrides into the committed/shipped dist/manifest, which must stay free of
# host paths, so there the literal `${THEIA_WORKSPACE}` survives.
_CONFIG_ANCHORS = ("THEIA_WORKSPACE", "THEIA_ROOT")


def _expand_anchors(v):
    if isinstance(v, str):
        for k in _CONFIG_ANCHORS:
            v = v.replace("${" + k + "}", str(WORKSPACE if k == "THEIA_WORKSPACE"
                                              else THEIA_ROOT))
        return v
    if isinstance(v, dict):
        return {k: _expand_anchors(x) for k, x in v.items()}
    if isinstance(v, list):
        return [_expand_anchors(x) for x in v]
    return v


def _apply_config_overrides(machine: str, cfg_dir: Path,
                            expand_anchors: bool = False,
                            root: "Path | None" = None) -> None:
    """Deep-merge deploy/config/<machine>/<name>.json ON TOP of the staged
    install/<machine>/config/<name>.json (INCLUDING executor.json). This is the
    LOCAL equivalent of colony's deploy-time config-override pass — it lets a
    per-machine override change any config without editing the .art, e.g.:

        deploy/config/central/executor.json
          {"children":[{"name":"services_sup","children":[
             {"name":"per","run_on_start":false},
             {"name":"nm", "run_on_start":false}]}]}

    blocks per (needs etcd) and nm (needs CAP_NET_ADMIN) from booting on a box
    that lacks those, while keeping them DEFINED in the tree. The build artifact
    stays a pure function of (arch, os, version); the override is the rig layer.

    With expand_anchors (the local install), `${THEIA_WORKSPACE}` /
    `${THEIA_ROOT}` in override string values resolve to this host's paths —
    for dev-bench-only values (a workspace output dir, a static web root) that
    have no share/<fc>/data equivalent."""
    import json as _json
    # root: another rig layer's folder of the same shape (<root>/<machine>/*.json),
    # merged after this repository's — an image that HAS rds says so in its own.
    override_dir = (root or WORKSPACE / "deploy" / "config") / machine
    if not override_dir.is_dir():
        return
    for ov in sorted(override_dir.glob("*.json")):
        target = cfg_dir / ov.name
        if not target.is_file():
            continue                          # override for a config we didn't stage
        try:
            merged = _deep_merge(_json.loads(target.read_text()),
                                 _json.loads(ov.read_text()))
        except ValueError as e:
            print(f"theia: skipping malformed override {ov} ({e})",
                  file=sys.stderr)
            continue
        if expand_anchors:
            merged = _expand_anchors(merged)
        target.write_text(_json.dumps(merged, indent=2))
        print(f"theia: applied config override {ov.name} → {target}",
              file=sys.stderr)


def _stage_certs(machines: "list[str]", out: Path) -> int:
    """Stage the dev mTLS cert set into each machine's manifest dir — the
    PRODUCER half of the dev-mTLS loop `theia manifest` wires implicitly.

    FLOW: generate the dev certs LOCALLY once (deploy/certs/, cached), then copy
    ca.crt + server.{crt,key} + client.{crt,key} into dist/manifest/<machine>/
    certs/. The READ side is already live: `theia start` exports THEIA_COM_TLS_*
    from <machine>/certs so the forked com children serve mTLS, and `theia
    observer`/rtdb point at the same CA + client identity. Downstream, a `theia
    release-swp` bundles dist/manifest/<machine>/ (certs included), so the SWP
    carries the dev identity to the rig — cert staging rides the manifest → SWP.

    The set is generated ONCE and cached in deploy/certs/ (regenerating would
    invalidate any running client). DEV certs only (self-signed, CN/SAN
    localhost+127.0.0.1 — correct for the network_mode:host cluster where clients
    dial 127.0.0.1; pass THEIA_DEV_CERT_SANS for rig IPs). A real deployment
    swaps in PKI-issued certs (colony's rig path) or the crypto-FC engine slot.

    Idempotent + non-fatal: no gen_dev_certs.sh (a trimmed checkout) → skip with a
    LOUD note (the cluster then runs com plaintext, the local dev default), never
    abort the manifest. Returns 0 on stage-or-skip, non-zero only on a gen error."""
    certs_src = WORKSPACE / "deploy" / "certs"
    needed = ["ca.crt", "server.crt", "server.key", "client.crt", "client.key"]
    if not all((certs_src / f).is_file() for f in needed):
        gen = THEIA_ROOT / "tools" / "gen_dev_certs.sh"
        if not gen.is_file():
            print("theia manifest: no deploy/certs and no tools/gen_dev_certs.sh "
                  "— skipping mTLS cert staging (com runs plaintext; run "
                  "`theia observer` to generate on demand).", file=sys.stderr)
            return 0
        certs_src.mkdir(parents=True, exist_ok=True)
        # server_cn=localhost; extra SANs from THEIA_DEV_CERT_SANS (gen reads env).
        if (rc := _run(["bash", str(gen), str(certs_src), "localhost"])) != 0:
            return rc
        print(f"theia manifest: generated dev mTLS cert set → {certs_src} "
              "(cached; delete it to rotate)", file=sys.stderr)
    staged = []
    for m in machines:
        # A real deploy slice has a config/ dir (a host/console-only node has an
        # empty tree and no com — nothing to serve TLS). Match the config-override
        # loop's notion of a materialized machine.
        if not (out / m / "config").is_dir():
            continue
        dst = out / m / "certs"
        dst.mkdir(parents=True, exist_ok=True)
        for f in needed:
            shutil.copy2(certs_src / f, dst / f)
        staged.append(m)
    if staged:
        print("theia manifest: staged dev mTLS certs → dist/manifest/{" +
              ",".join(staged) + "}/certs/ (com serves mTLS; `theia observer` "
              "trusts the same CA)", file=sys.stderr)
    return 0


def _installed_role_config(manifest_root: Path, machine: str) -> "Path | None":
    """The framework's shipped per-ROLE config slice for this machine, if the
    theia-services deb provided one — else None.

    The services deb stages /opt/theia/config/<role>/{<fc>.json,executor.json,
    config-defaults.json} (see `_inject_services_config`). This is the deb-mode
    fallback for `theia install` when the workspace didn't regenerate config
    (no dist/manifest/<machine>/config/). Resolve the machine → role via
    machines.json's role_map (a machine named after its role maps to itself),
    then return $THEIA_ROOT/config/<role> if it exists on disk."""
    import json as _json
    role = machine                                     # default: name IS the role
    try:
        mj = _json.loads((manifest_root / "machines.json").read_text())
        role = mj.get("role_map", {}).get(machine, machine)
    except (FileNotFoundError, KeyError, ValueError):
        pass
    cand = THEIA_ROOT / "config" / role
    if cand.is_dir():
        return cand
    # A single full-service box (the `central` bootstrap machine, or any host
    # with no explicit role) IS the `master` role — it runs the whole platform.
    # Fall back to the master slice so a bare deb-mode `theia install` still gets
    # its config. (A worker that named itself for the `zonal` role resolves above
    # via role_map; only the un-mapped/central case lands here.)
    master = THEIA_ROOT / "config" / "master"
    return master if master.is_dir() else None


def cmd_install(args: list[str]) -> int:
    """LOCAL install: build + populate $WORKSPACE/install/<machine>/.

        theia install <target> [--attr ATTR] [--machine M]

    The dev inner-loop counterpart of the remote package deploy. <target> names a
    rig under manifest/<target>/rig.py (e.g. ``bootstrap``, or your workspace's
    own single / split / local targets) — the SAME target model as `theia
    manifest`. No default: a workspace's manifest/ targets vary, so <target>
    is mandatory. The deploy MANIFEST
    is the single source of truth: `artheia serialize-manifest manifest.<target>
    .rig --attr ATTR` first emits the AUTOSAR manifests, then the buildable
    binary set is READ BACK from the machine's execution.json (no hardcoded
    binary list). bazel builds those targets + artheia emits per-FC params;
    serialize-manifest already wrote executor.json (copied in); then _stage_local
    copies the binaries into install/<machine>/ and applies the SAME setcap
    contract a real (Ansible) deploy uses — "bazel builds, Python/Ansible stages
    the host". Puppet is gone.

    The machine to stage: --machine M, else the positional after <target>, else
    $THEIA_MACHINE, else the single machine in machines.json (a single-host
    target needs no name). The supervisor is the fixed framework runtime
    (//platform/supervisor/main:supervisor), built/staged separately.

    (`theia stage-local` is a back-compat alias for this verb.)"""
    # Target-based, mirroring cmd_manifest. The first positional is the TARGET;
    # the machine comes from --machine / $THEIA_MACHINE / machines.json (a 2nd
    # positional after the target is accepted as the machine for convenience).
    # No default — manifest/<target>/rig.py varies per workspace (theia init
    # scaffolds manifest/<name>/; nothing guarantees any particular target
    # name), so guessing wrong used to surface as a bare
    # ModuleNotFoundError deep in artheia's import machinery.
    positionals = [a for a in args if not a.startswith("-")]
    if not positionals:
        print("theia install: missing <target> — pass the manifest target "
              "(the manifest/<target>/rig.py dir name, e.g. "
              "`theia install bootstrap`).", file=sys.stderr)
        return 2
    target = positionals[0]
    attr = next((args[i + 1] for i, a in enumerate(args) if a == "--attr"), "RIG")
    machine = next((args[i + 1] for i, a in enumerate(args) if a == "--machine"),
                   None)
    if machine is None and len(positionals) > 1:
        machine = positionals[1]
    manifest_root = WORKSPACE / "install" / "manifest"
    module = f"manifest.{target}.rig"

    # 0. Address-collision gate — fail BEFORE building/staging if two nodes
    #    share a TIPC (type, instance) anywhere in the deployed FC set.
    if (rc := _check_tipc_addresses()) != 0:
        return rc

    # 1. The per-machine AUTOSAR manifest set (machine/application/service/
    #    execution/executor.json) → install/manifest/<machine>/. The source of
    #    truth for WHAT to build/stage — runs FIRST so the binary set is derived
    #    from it, not hand-listed. SAME command as `theia manifest`.
    if (rc := _run([
        "artheia", "serialize-manifest", module, "--attr", attr,
        "--rig-name", target, "--out", str(manifest_root),
    ])) != 0:
        return rc

    # 1a. Resolve the machine to install: --machine / 2nd positional (above),
    #     else $THEIA_MACHINE, else the SINGLE machine in machines.json (a
    #     single-host target needs no name). machines.json is a LIST OF NAMES.
    if machine is None:
        import json as _json
        machine = os.environ.get("THEIA_MACHINE")
        if machine is None:
            try:
                ms = _json.loads(
                    (manifest_root / "machines.json").read_text())["machines"]
            except (FileNotFoundError, KeyError):
                ms = []
            if len(ms) == 1:
                machine = ms[0]
            elif not ms:
                print("theia install: no machines in "
                      f"{manifest_root / 'machines.json'} — nothing to stage.",
                      file=sys.stderr)
                return 1
            else:
                print(f"theia install: multiple machines {ms} — pass one "
                      "(e.g. `theia install single --machine central`) or set "
                      "$THEIA_MACHINE.", file=sys.stderr)
                return 2
    dest = WORKSPACE / "install" / machine

    # 1b. Read the buildable binary set for THIS machine from execution.json:
    #     {bin-name: bazel target}, plus the fixed supervisor target (split out —
    #     it lands at <dest>/supervisor, not bin/).
    try:
        supervisor_target, binaries = _load_install_components(
            manifest_root, machine)
    except (FileNotFoundError, ValueError) as e:
        print(f"theia: {e}", file=sys.stderr)
        return 1

    # 1c. Host/admin machine guard: a machine with NO processes AND no supervisor
    #     tree (no executor.json) is a genuine host/admin node (console only) —
    #     stage just machines.json. But a BARE workspace (theia init, no services
    #     / apps yet) has an empty-but-present executor.json: it still runs the
    #     supervisor as a toolchain smoke test (tutorial ch2 §2.4 — "prove the
    #     toolchain works … even before you've written any app code"). So skip
    #     only when there's truly no supervisor tree to stage.
    _has_tree = (manifest_root / machine / "executor.json").is_file()
    if not binaries and not _has_tree:
        dest.mkdir(parents=True, exist_ok=True)
        src_machines = manifest_root / "machines.json"
        if src_machines.is_file():
            shutil.copy2(src_machines, dest / "machines.json")
        print(f"theia install: '{machine}' has no processes and no supervisor "
              f"tree (host/admin) — staged {dest / 'machines.json'} only.",
              file=sys.stderr)
        return 0

    # 2. bazel build — the supervisor + every child binary, partitioned by owner:
    #    FRAMEWORK targets (//platform/..., //services/...) build in THEIA_ROOT
    #    (the framework module owns them); the WORKSPACE's OWN app targets
    #    (//apps/..., everything else) build in WORKSPACE against @pero_theia (the
    #    workspace's MODULE.bazel). If the workspace has no MODULE.bazel, app
    #    targets fall back to THEIA_ROOT too (the framework's identical sources).
    #    In DEB mode the framework binaries (supervisor + ARA FCs) are PREBUILT
    #    under /opt/theia/bin — staged directly, never bazel-built — so only the
    #    workspace's OWN app C++ goes through bazel.
    all_targets = [supervisor_target, *binaries.values()]
    ws_has_module = (WORKSPACE / "MODULE.bazel").is_file()
    deb = _deb_mode()
    # name → prebuilt path for framework binaries we can stage as-is (deb mode).
    name_for = {supervisor_target: "supervisor", **{t: n for n, t in binaries.items()}}
    prebuilt = {}
    if deb:
        for t in all_targets:
            if _is_framework_target(t):
                pb = _prebuilt_bin(name_for[t])
                if pb is not None:
                    prebuilt[t] = pb
        if prebuilt:
            print(f"theia install: deb mode — staging {len(prebuilt)} prebuilt "
                  f"framework binaries from {THEIA_ROOT / 'bin'}", file=sys.stderr)
    fw_targets = [t for t in all_targets
                  if _is_framework_target(t) and t not in prebuilt]
    ws_targets = [t for t in all_targets if not _is_framework_target(t)]
    # --config=linux: install is host-only, and this is the host config every
    # workspace .bazelrc (_INIT_BAZELRC) and the build docs already default to —
    # without it a manual `bazel build --config=linux` in THEIA_ROOT and this
    # build keep discarding each other's analysis cache (--compiler/--copt flip).
    if fw_targets and (rc := _run(["bazel", "build", "--config=linux", *fw_targets],
                                  cwd=THEIA_ROOT)) != 0:
        return rc
    if ws_targets:
        ws_build_root = WORKSPACE if ws_has_module else THEIA_ROOT
        if (rc := _run(["bazel", "build", *ws_targets],
                       cwd=ws_build_root)) != 0:
            return rc

    # 3. config/ — copy the entire config/ dir that serialize-manifest emitted
    #    (executor.json + config/<fc>.json + config-defaults.json). This is the
    #    authoritative source: PROCESS_PARAMS / PROCESS_CONFIG_DEFAULTS were
    #    captured at gen-manifest time and baked into the manifest module, so no
    #    .art backtrack is needed here. install/<machine>/config/ is a verbatim
    #    copy of dist/manifest/<machine>/config/ — byte-identical.
    dest.mkdir(parents=True, exist_ok=True)
    src_executor = manifest_root / machine / "executor.json"
    if not src_executor.is_file():
        print(f"theia install: no executor.json at {src_executor} — "
              "serialize-manifest did not emit the supervisor tree.",
              file=sys.stderr)
        return 1
    cfg_dir = dest / "config"
    cfg_dir.mkdir(parents=True, exist_ok=True)
    _stage_fw_ports(manifest_root, machine, cfg_dir)
    # Copy all JSON files from the manifest config/ dir (includes executor.json,
    # per-FC params, config-defaults). Fall back to copying executor.json alone
    # if the manifest was produced by an older serialize-manifest that didn't emit
    # a config/ dir (graceful degradation for partially-upgraded workspaces).
    src_cfg = manifest_root / machine / "config"
    if src_cfg.is_dir():
        for src_f in src_cfg.iterdir():
            if src_f.suffix == ".json":
                shutil.copy2(src_f, cfg_dir / src_f.name)
                print(f"staged {cfg_dir / src_f.name}", file=sys.stderr)
    elif binaries and (role_cfg := _installed_role_config(
            manifest_root, machine)) is not None:
        # Deb-mode fallback: a workspace WITH services (binaries non-empty) that
        # didn't regenerate config (no dist/manifest/<machine>/config/) — the
        # theia-services deb ships the per-ROLE defaults at /opt/theia/config/
        # <role>/. Copy that slice, selected by this machine's role, so a deb-only
        # install still gets its config (symmetric with source-tree / S3 paths).
        # Guarded on `binaries`: a BARE workspace (no FCs) must NOT pull the
        # master role config — it runs zero FCs, so only its empty executor.json.
        for src_f in role_cfg.glob("*.json"):
            shutil.copy2(src_f, cfg_dir / src_f.name)
            print(f"staged {cfg_dir / src_f.name} (from {role_cfg})", file=sys.stderr)
    else:
        # Older manifest layout — no config/ dir yet. Copy just executor.json.
        shutil.copy2(src_executor, cfg_dir / "executor.json")
        print(f"staged {cfg_dir / 'executor.json'} (legacy — re-run theia manifest)",
              file=sys.stderr)

    # 3b. Apply per-machine config overrides (deploy/config/<machine>/*.json),
    #     deep-merged onto the staged config — incl. executor.json (e.g.
    #     run_on_start:false to keep per/nm DOWN on a box without etcd/netadmin).
    _apply_config_overrides(machine, cfg_dir, expand_anchors=True)

    # 3c. Stage the per-FC DATA resources (ProcessLayer.resources — LUTs, model
    #     engines) into releases/local/share/<fc>/data/, mirroring what `theia
    #     dist` bakes into the deb. Without this an FC reading its data through
    #     share_dir_self() finds nothing in the local dev loop.
    if (rc := _stage_resources_local(manifest_root / machine,
                                     dest / "releases" / "local")) != 0:
        return rc

    # 4. Stage binaries + setcap. A binary's source is its prebuilt path (deb
    #    mode) when we have one, else its bazel-bin output.
    def _src(name: str, target: str) -> str:
        pb = prebuilt.get(target)
        return str(pb if pb is not None else _bazel_bin(target))
    bins = {n: _src(n, t) for n, t in binaries.items()}
    sup_src = _src("supervisor", supervisor_target)

    # Stage the binaries into install/<machine>/. In DEB mode the sources are the
    # prebuilt /opt/theia/bin/* (the supervisor already capped by the deb's
    # postinst), so SYMLINK them — no copy, no `sudo setcap` per install (the
    # user never needs sudo locally). In source mode they're bazel-out artifacts
    # that need a writable copy + setcap. `link` selects.
    link = _deb_mode() and all(
        str(p).startswith(str(THEIA_ROOT / "bin")) for p in [sup_src, *bins.values()])
    return _stage_local(dest, sup_src, bins, link=link)


def _stage_local(dest: Path, supervisor_src: str,
                 binaries: dict[str, str], link: bool = False) -> int:
    """Stage the supervisor + child binaries into install/<machine>/.

    The symlink-vs-copy decision is PER BINARY: a source already under
    $THEIA_ROOT/bin (a prebuilt, deb-installed binary) is SYMLINKED — no copy,
    and no setcap (the supervisor there is already capped by theia-runtime's
    postinst). A bazel-out source (the workspace's OWN app FCs, or a
    source-checkout framework build) is COPIED, and if the SUPERVISOR itself was
    copied it gets a `sudo setcap`.

    So the common deb case — prebuilt supervisor + workspace app bins — needs NO
    sudo: the supervisor is a capped symlink and the app bins are plain user-
    owned copies (FC children need no caps; the supervisor sets their thread
    scheduling). `link` (all-prebuilt) is kept as a fast-path hint but the
    per-binary check is authoritative.

    supervisor at <dest>/supervisor, children at <dest>/releases/local/bin/<name>.

    Supervisor caps:
      cap_sys_nice   — realtime sched (SCHED_FIFO/RR) + CPU affinity on FC
                       node threads.
      cap_net_admin  — TIPC admin ops the supervisor performs: `tipc node set
                       clusterid` (rig isolation) + the topology-service
                       presence subscription com relies on. (Plain TIPC name
                       bind does NOT need it; cluster/topology admin does.)"""
    import shutil as _sh
    dest.mkdir(parents=True, exist_ok=True)
    # Release-dir layout: supervisor binary at <dest>/supervisor (the updater,
    # never swapped); children at <dest>/releases/local/bin/, pointed at via the
    # <dest>/current symlink. theia start exports THEIA_INSTALL_DIR=<dest>/current,
    # so the supervisor resolves each child's "bin/<svc>" there. OTA flips
    # current→releases/<ver>; locally there's one release ("local").
    rel = dest / "releases" / "local"
    (rel / "bin").mkdir(parents=True, exist_ok=True)
    # config is read THROUGH current (the two-plane OTA model: init_config resolves
    # the relative THEIA_CONFIG_DIR=config against CWD=current). The dev loop keeps
    # config flat at <dest>/config, so symlink releases/local/config → ../../config
    # → current/config = <dest>/config. A forked FC (cwd=releases/local) then finds
    # its params at config/<fc>.json without the old $ROOT anchoring.
    _lcfg = rel / "config"
    if _lcfg.is_symlink() or _lcfg.exists():
        try: _lcfg.unlink()
        except (PermissionError, IsADirectoryError):
            _run(["sudo", "rm", "-rf", str(_lcfg)])
    _lcfg.symlink_to(Path("..") / ".." / "config")
    cur = dest / "current"
    # Atomically (re)point current → releases/local.
    if cur.is_symlink() or cur.exists():
        try:
            cur.unlink()
        except PermissionError:
            _run(["sudo", "rm", "-f", str(cur)])
    cur.symlink_to(Path("releases") / "local")

    # A legacy Puppet/sudo install left install/<machine>/ root-owned, so a
    # user-run stage can't overwrite files OR create new ones in bin/. If the
    # tree isn't writable by us, sudo-chown it back to the current user once.
    if not os.access(rel / "bin", os.W_OK):
        import getpass
        _run(["sudo", "chown", "-R", f"{getpass.getuser()}:{getpass.getuser()}",
              str(dest)])

    def _clear(dst: Path) -> None:
        if dst.exists() or dst.is_symlink():
            try:
                if not dst.is_symlink():
                    dst.chmod(0o755)
                dst.unlink()
            except PermissionError:
                _run(["sudo", "rm", "-f", str(dst)])

    _prebuilt_root = str(THEIA_ROOT / "bin")

    def _is_prebuilt(src: str) -> bool:
        # A source under $THEIA_ROOT/bin is a deb-installed binary → symlink it.
        return link or str(src).startswith(_prebuilt_root)

    def _place(src: str, dst: Path) -> None:
        _clear(dst)
        if _is_prebuilt(src):
            dst.symlink_to(src)               # → prebuilt /opt/theia/bin/* (capped)
            print(f"  linked {dst} → {src}", file=sys.stderr)
        else:
            _sh.copy2(src, dst)
            dst.chmod(0o755)
            print(f"  staged {dst}", file=sys.stderr)

    sup_copied = not _is_prebuilt(supervisor_src)
    try:
        _place(supervisor_src, dest / "supervisor")
        for name, src in binaries.items():
            _place(src, rel / "bin" / name)   # children → releases/local/bin (via current/)
    except OSError as e:
        print(f"theia install: staging failed — {e}", file=sys.stderr)
        return 1

    if not sup_copied:
        # The supervisor is a symlink to the already-capped /opt/theia/bin/
        # supervisor (theia-runtime postinst) — no copy cleared its caps, no
        # setcap needed, no sudo. App bins (if any were copied) are plain
        # user-owned FC executables that need no caps.
        print(f"theia install: staged {dest} (supervisor symlinked + capped by "
              "the deb; no sudo needed)", file=sys.stderr)
        return 0

    # The supervisor was COPIED (source build) — its caps were cleared, so setcap
    # it. Needs root; skip gracefully if setcap/sudo unavailable.
    setcap = shutil.which("setcap") or "/usr/sbin/setcap"
    sup = dest / "supervisor"
    rc = _run(["sudo", setcap, "cap_sys_nice,cap_net_admin+eip", str(sup)])
    if rc != 0:
        print("theia install: setcap cap_sys_nice,cap_net_admin failed (need "
              "root / libcap2-bin?) — supervisor runs without realtime priority "
              "/ TIPC cluster isolation.", file=sys.stderr)
    print(f"theia install: staged {dest}", file=sys.stderr)
    return 0


# The deploy split: `theia manifest` runs `artheia serialize-manifest
# manifest.<target>.rig` to emit the per-machine JSON, and `theia dist` then
# works purely from that committed JSON (RULE 2 — rules/dist_pkg.bzl, no rig.py
# eval at build time). Dev iteration uses `bazel build @rig_single//<host>:image`
# directly (RULE 1 — rules/rig.bzl, serialize-at-eval).
_MANIFEST_DIR = "dist/manifest"

# ── Cross-compile TARGET REGISTRY ────────────────────────────────────────────
# The Python mirror of rules/config/targets.bzl — the SINGLE place every target's
# (platform, bazel-config name, deb ABI key, deb arch, min-glibc) lives, so adding
# a board is ONE entry, not a rediscovery across theia.py + cmake + colony. A
# target is a (cpu, libc/distro) PAIR — rpi4 (bookworm/2.36) and jetson
# (focal/2.31) are DIFFERENT aarch64 ABIs with different sysroots + non-
# interchangeable binaries (the Jetson lesson: rpi4 binaries need GLIBC_2.34/2.38).
# Keep in lockstep with rules/config/targets.bzl::TARGETS.
_TARGETS = {
    "host":   {"cfg": "host",   "cpu": "x86_64",  "abi_key": "amd64",
               "deb_arch": "amd64", "libc_min": ""},
    # x86_64 fleet board on Ubuntu 24.04 noble (glibc 2.39) — native build.
    # LSB-codenamed abi_key so the runtime plane key + GS distribution label
    # pin the noble ABI (glibc 2.39 + system iceoryx 2.0.5 for RDS), distinct
    # from a plain jammy/bookworm amd64. `host` (bare amd64) stays for the
    # untracked dev/CI box.
    "noble":  {"cfg": "host",   "cpu": "x86_64",  "abi_key": "noble-amd64",
               "deb_arch": "amd64", "libc_min": "2.39"},
    # x86_64 board on Ubuntu 22.04 jammy (glibc 2.35) — native, no sysroot; its
    # OWN ABI distinct from noble. The composer rig image is jammy;
    # the GS infers "jammy-amd64" for a 22.04 board, so the runtime plane key
    # must carry that codename, not the bare "amd64". Lockstep w/ targets.bzl.
    "jammy":  {"cfg": "host",   "cpu": "x86_64",  "abi_key": "jammy-amd64",
               "deb_arch": "amd64", "libc_min": "2.35"},
    "rpi4":   {"cfg": "rpi4",   "cpu": "aarch64", "abi_key": "bookworm-arm64",
               "deb_arch": "arm64", "libc_min": "2.36"},
    "jetson": {"cfg": "jetson", "cpu": "aarch64", "abi_key": "focal-arm64",
               "deb_arch": "arm64", "libc_min": "2.31"},
    # Jetson Orin (Nano) — jammy/glibc 2.35, the third aarch64 ABI. CROSS-
    # compiled from the dev box (setup_orin.sh sysroot + static grpc closure);
    # an OTA-updated mobile target is never a build host.
    "orin":   {"cfg": "orin",   "cpu": "aarch64", "abi_key": "jammy-arm64",
               "deb_arch": "arm64", "libc_min": "2.35"},
    # BeagleBone AI-64 — Debian 13 trixie/glibc 2.41, the fourth aarch64 ABI.
    # CROSS-compiled against its own trixie sysroot (setup_ai64.sh).
    "ai64":   {"cfg": "ai64",   "cpu": "aarch64", "abi_key": "trixie-arm64",
               "deb_arch": "arm64", "libc_min": "2.41"},
}


def _target(arch: str) -> dict | None:
    """arch token (a target NAME like rpi4/jetson/host, OR a bare cpu for the
    legacy default) → the target dict. Bare cpu picks the first matching target
    (aarch64→rpi4) for back-compat with machine.json arch=aarch64."""
    if arch in _TARGETS:
        return _TARGETS[arch]
    for t in _TARGETS.values():
        if t["cpu"] == arch:
            return t
    return None


def _platform_label(arch: str, qualified: bool = True) -> str | None:
    """The bazel --platforms label for an arch token. qualified=True uses the
    @pero_theia//… form (resolves from a consuming workspace too)."""
    t = _target(arch)
    if not t:
        return None
    prefix = "@pero_theia//rules/config:" if qualified else "//rules/config:"
    return prefix + t["cfg"]


# machine.json CPU arch → bazel platform label (the per-host cross-build). Derived
# from the registry; qualified @pero_theia//… so a consuming workspace resolves it.
_ARCH_PLATFORM = {a: _platform_label(a) for a in ("x86_64", "aarch64")}


def _emit_manifest_build_files(mdir: Path, machines: list[str]) -> None:
    """Drop the bazel glue alongside the serialized JSON so `theia dist` can
    reference each host's manifest files as labels and build a dist_pkg target
    (RULE 2 — rules/dist_pkg.bzl). Written by `theia manifest` because it owns
    (the gitignored) dist/manifest/.

    `machines` is the NAME LIST from machines.json (the serialize-manifest
    shape). Per-host BUILD exports the JSONs; the top-level BUILD declares one
    dist_pkg(name=<host>) per machine (the new shape has no host/target split —
    every serialized machine is a deploy target)."""
    for name in machines:
        (mdir / name / "BUILD.bazel").write_text(
            "# AUTO-GENERATED by `theia manifest`. exports the JSON manifests "
            "as bazel labels.\n"
            'package(default_visibility = ["//visibility:public"])\n'
            'exports_files(["machine.json", "application.json", '
            '"service.json", "execution.json", "executor.json"])\n'
        )
    import json as _json

    # Repo-qualify a process `executable` label the way dist_pkg.bzl's
    # ALL_BINARIES does: FRAMEWORK binaries live in @pero_theia, a consuming
    # workspace's OWN binaries in the ROOT module (@@). A bare `//services/...`
    # from a consuming workspace would resolve against @pero_theia, so qualify it.
    #
    # The framework owns ALL of //services/* but only the platform SUBDIRS it
    # actually ships: runtime/supervisor/proto/config. A consuming workspace may
    # carry its OWN //platform/<x> (e.g. gateway_ws's //platform/gateway — the
    # gateway lives in the private ws because it has PSP deps that can't be
    # exposed in the framework). Those are LOCAL (@@), NOT @pero_theia. So match
    # the real framework platform packages, not every `//platform/`.
    _FRAMEWORK_PLATFORM = ("//platform/runtime", "//platform/supervisor",
                           "//platform/proto", "//platform/config")
    def _qualify(label: str) -> str:
        if label.startswith("//services/") or \
                any(label.startswith(p) for p in _FRAMEWORK_PLATFORM):
            return "@pero_theia" + label
        return "@@" + label if label.startswith("//") else label

    lines = [
        "# AUTO-GENERATED by `theia manifest`. One .deb per host, packed from",
        "# that host's execution.json (rules/dist_pkg.bzl — RULE 2). The <host>_pkg",
        "# target emits .deb (default); pass format=\"rpm\" for an AGL / Yocto host.",
        "# `binaries` is DERIVED from the host's execution.json (NOT the rule's",
        "# default ALL_BINARIES, which hardcodes the demo apps) so a service-only /",
        "# app-free manifest doesn't drag in app labels absent from this workspace.",
        "# Loaded via @pero_theia//rules so it resolves from a CONSUMING workspace",
        "# (no rules/ dir of its own) as well as in-framework.",
        'load("@pero_theia//rules:dist_pkg.bzl", "dist_pkg")',
        "",
    ]
    deb = _deb_mode()
    for h in machines:
        execu = _json.loads((mdir / h / "execution.json").read_text())
        labels = {
            _qualify(p["executable"])
            for p in execu.get("processes", [])
            if p.get("executable")
        }
        # EVERY machine runs the supervisor — it's the runtime that boots the
        # executor.json tree + is the PG allocator. It is NOT a process in
        # execution.json (it's the implicit root), so add it explicitly or the
        # .deb has the services but nothing to fork/supervise them.
        # In deb mode the supervisor is pre-installed (/opt/theia/bin/supervisor)
        # and is NOT a buildable target in the consuming workspace — omit it.
        # In source mode (THEIA_ROOT is the checkout) include it so `theia dist`
        # builds everything in one go.
        if not deb:
            labels.add(_qualify(_SUPERVISOR_TARGET))
        else:
            # DEB MODE: the framework binaries (@pero_theia//services/*,
            # //platform/*) are PREBUILT under /opt/theia/bin — the deb ships no
            # source for them, so they are NOT buildable targets here. Drop them
            # from `binaries` (dist stages them from the prefix, like `install`);
            # keep only the workspace's OWN binaries (@@//apps/…). A framework-
            # only manifest (the with-services bootstrap smoke test) then packs an
            # EMPTY buildable set — the .deb carries the app plane, the runtime
            # deb carries the services.
            labels = {l for l in labels if not l.startswith("@pero_theia")}
        bins = "".join(f'\n        "{lbl}",' for lbl in sorted(labels))
        # deb_mode tells pack_pkg to tolerate the prebuilt framework FCs missing
        # from the (app-only) filegroup — they come from the runtime deb.
        deb_attr = "\n    deb_mode = True," if deb else ""
        lines.append(
            f'dist_pkg(\n    name = "{h}",\n    binaries = [{bins}\n    ],{deb_attr}\n)')
    (mdir / "BUILD.bazel").write_text("\n".join(lines) + "\n")


def cmd_manifest(args: list[str]) -> int:
    """Serialize a TEST TARGET's rig to the per-machine JSON manifest set.

        theia manifest <target> [--attr ATTR] [--out DIR] [--dev-certs]

    <target> names a rig under manifest/<target>/rig.py (e.g. ``bootstrap``, or
    your workspace's own single / split / local targets). No default: a
    workspace's manifest/ targets vary, so <target> is mandatory. The rig
    assembles the services + apps manifests on the
    orthogonal engine and applies that target's deploy transform. This runs
    `artheia serialize-manifest manifest.<target>.rig --attr ATTR`, which
    validate()s the unmaterialized deployment FIRST (refusing on any
    inconsistency) then writes machines.json + per-machine
    {machine,service,application,execution,executor}.json under <out>
    (default dist/manifest/, i.e. install/manifest/ via theia install).

    --attr selects the rig's DeploymentLayer export (default ``RIG``; e.g.
    `theia manifest split --attr HW`).

    The development mTLS set (a CA, server and client certificates WITH their
    private keys) is staged into each machine's certs/ only for the local
    loop, i.e. the default dist/manifest/, or when --dev-certs asks for it.
    With --out elsewhere (a package, an image, another tree) none is written."""
    import json
    # Address-collision gate FIRST: a duplicate TIPC (type, instance) across FCs
    # silently mis-wires the runtime, so fail before emitting any manifest.
    if (rc := _check_tipc_addresses()) != 0:
        return rc

    # No default target — see cmd_install for why (no target name is
    # guaranteed to exist).
    target = next((a for a in args if not a.startswith("-")), None)
    if target is None:
        print("theia manifest: missing <target> — pass the manifest target "
              "(the manifest/<target>/rig.py dir name, e.g. "
              "`theia manifest bootstrap`).", file=sys.stderr)
        return 2
    attr = next((args[i + 1] for i, a in enumerate(args) if a == "--attr"), "RIG")
    out_arg = next((args[i + 1] for i, a in enumerate(args) if a == "--out"), None)
    out = Path(out_arg) if out_arg else WORKSPACE / _MANIFEST_DIR
    module = f"manifest.{target}.rig"

    # The rig NAME (single / split / …) = the manifest target dir name. Passed so
    # serialize-manifest writes it to machines.json `rig` and the user Software
    # Package is named from it (two rigs of one app → distinct SWPs, not both
    # "apps"). It's the robust source — survives the layer fold + arch/os rebuild
    # that drop a model-level MachineSetLayer.name.
    cmd = ["artheia", "serialize-manifest", module, "--attr", attr,
           "--rig-name", target, "--out", str(out)]
    # --tipc-netid <n>: the rig's TIPC cluster-isolation netid → machines.json,
    # which theia-run.sh applies before the first bind. Passed through to
    # serialize-manifest (also honours $THEIA_TIPC_NETID for a shell-driven run).
    _netid = next((args[i + 1] for i, a in enumerate(args)
                   if a == "--tipc-netid" and i + 1 < len(args)),
                  os.environ.get("THEIA_TIPC_NETID"))
    if _netid:
        cmd += ["--tipc-netid", str(_netid)]
    if (rc := _run(cmd)) != 0:
        return rc

    machines = json.loads((out / "machines.json").read_text())["machines"]

    # SAFE BASE: deep-merge the per-machine deploy/config/<machine>/*.json
    # overrides (INCLUDING executor.json) onto the freshly-serialized manifest —
    # the SAME routine `theia install` uses (_apply_config_overrides). This bakes
    # rig-owned safe defaults (e.g. run_on_start:false for HW-gated FCs like
    # fw/tsync/rds) into the emitted manifest, so every consumer — the services
    # deb, the S3 manifest, and a user SWP that inherits this rig — deploys
    # cleanly on ANY rig regardless of HW/CAPA. An operator whose target HAS the
    # subsystem re-enables it with a per-machine override.
    # --overrides DIR (after the target): the consumer's own rig layer, DIR/<machine>/*.json, merged
    # by the same routine on top of the safe base: what its target has (rds on a board with its
    # shared memory), without a step of its own that edits the emitted files.
    _over = next((Path(args[i + 1]) for i, a in enumerate(args)
                  if a == "--overrides" and i + 1 < len(args)), None)
    if _over is not None and not _over.is_dir():
        print(f"theia manifest: --overrides {_over}: no such folder", file=sys.stderr)
        return 2
    for _m in machines:
        _apply_config_overrides(_m, out / _m / "config")
        if _over is not None:
            _apply_config_overrides(_m, out / _m / "config", root=_over)
        # config/executor.json is what the supervisor reads; keep the top-level
        # machine executor.json (used by dist/deb staging) in sync.
        _cfg_ex = out / _m / "config" / "executor.json"
        _top_ex = out / _m / "executor.json"
        if _cfg_ex.is_file() and _top_ex.is_file():
            _top_ex.write_text(_cfg_ex.read_text())

    # Stage the dev mTLS cert set into each machine's manifest dir (the PRODUCER
    # the read side — `theia start` THEIA_COM_TLS_*, `theia observer`/rtdb — has
    # always expected). Generated locally once (deploy/certs/, cached) then copied
    # per-machine; a release-swp then carries them to the rig. Non-fatal.
    if out_arg is None or "--dev-certs" in args:
        if (rc := _stage_certs(machines, out)) != 0:
            return rc
    else:
        print(f"theia manifest: no development certificates in {out} (they carry private keys; "
              "--dev-certs to stage them there)", file=sys.stderr)

    # config/<fc>.json and config/config-defaults.json are emitted by
    # serialize-manifest directly (from PROCESS_PARAMS / PROCESS_CONFIG_DEFAULTS
    # on the rig module — captured at gen-manifest time, no .art backtrack).
    # Log what landed so the operator can verify.
    for m in machines:
        cfg_dir = out / m / "config"
        if cfg_dir.is_dir():
            cfg_files = sorted(p.name for p in cfg_dir.iterdir()
                               if p.suffix == ".json")
            if cfg_files:
                print(f"  config/{m}: {', '.join(cfg_files)}", file=sys.stderr)

    # Drop the dist BUILD glue alongside the JSON so `theia dist` (RULE 2 —
    # rules/dist_pkg.bzl) can build //dist/manifest:<host>_pkg without re-running
    # the Python rig. Only when writing into the in-tree dist/manifest/ (the
    # default) — a custom --out is a throwaway serialize dir.
    if out == WORKSPACE / _MANIFEST_DIR:
        _emit_manifest_build_files(out, machines)
    print(f"theia manifest [{target}]: {len(machines)} machine(s) "
          f"{machines} → {out}/", file=sys.stderr)
    return 0


def _stage_fw_ports(manifest_root: Path, machine: str, cfg_dir: Path) -> None:
    """config/fw.d/<process>.nft for every process on <machine> that declares its
    own inbound ports (ProcessLayer.ports): the fw FC merges each fragment into its
    default-drop input chain. Generated, so stale fragments of ours are replaced."""
    import json as _json
    ej = manifest_root / machine / "execution.json"
    if not ej.is_file():
        return
    procs = _json.loads(ej.read_text()).get("processes", [])
    fwd = cfg_dir / "fw.d"
    for old in fwd.glob("*.nft") if fwd.is_dir() else []:
        if old.read_text().startswith("# GENERATED by theia install"):
            old.unlink()
    for p in procs:
        ports = p.get("ports") or []
        if not ports:
            continue
        fwd.mkdir(parents=True, exist_ok=True)
        tag = " (test-only)" if p.get("test_only") else ""
        lines = [f"# GENERATED by theia install from the manifest: {p['name']}'s own ports{tag}."]
        for pp in ports:
            lines.append(f'{pp["proto"]} dport {int(pp["port"])} accept comment "{p["name"]}{tag}"')
        (fwd / f"{p['name']}.nft").write_text("\n".join(lines) + "\n")
        print(f"staged {fwd / (p['name'] + '.nft')} ({len(ports)} port(s))", file=sys.stderr)


def _refuse_test_only(verb: str, manifest_root: Path) -> bool:
    """True (and a message) if the serialized manifest holds a TEST-ONLY process:
    a production build (dist / release-swp / release-role) never ships one."""
    import json as _json
    bad = []
    for ej in sorted(manifest_root.glob("*/execution.json")):
        for p in _json.loads(ej.read_text()).get("processes", []):
            if p.get("test_only"):
                bad.append(f"{ej.parent.name}/{p['name']}")
    if bad:
        print(f"theia {verb}: refused: the manifest holds TEST-ONLY process(es) "
              f"{', '.join(bad)} (added by a dev/test layer). Re-run `theia manifest` "
              "without that layer for a production build.", file=sys.stderr)
        return True
    return False


def cmd_dist(args: list[str]) -> int:
    """Build the per-machine .deb deploy artifacts from the serialized manifest.

        theia dist <target> [--arch A[,A…]]

    <target>  rig target name — same as `theia manifest <target>`. Mandatory:
              run `theia manifest <target>` first to emit dist/manifest/.
    --arch    OVERRIDE every machine's arch (comma-separated for several builds),
              e.g. `--arch host,rpi4`. The runtime plane ships per (arch, os), so
              one manifest → several arch builds. Omit → each machine's own arch
              from its machine.json.

    ONE build verb, keyed on whether the manifest is a RUNTIME or an APP manifest
    (the machines.json `apps` list — empty ⇒ runtime, non-empty ⇒ app):

      RUNTIME manifest (apps: [] — e.g. `theia dist services`): the manifest is
        ASSOCIATED with the framework runtime Deb set. Builds the versioned
        theia-runtime + theia-services .debs (packaging/theia) per arch — the
        artifacts colony installs on a fresh board (mirrors the old
        `theia build-debs --arch`, which was a build-only misnomer).

      APP manifest (apps: [...] — e.g. `theia dist single`): NO Deb-set
        association, so pack EVERYTHING for the machine into ONE .deb per machine
        (//dist/manifest:<host>_pkg, rules/dist_pkg.bzl) — the self-contained app
        bundle Ansible copies + dpkg -i's. Staged next to the machine's manifest.

    `theia release <target>` builds via this verb then pushes to S3.

    NO-KEYS GATE: every staged .deb is scanned (tools/no_keys_gate.py); key
    material (a *.key, a private-key PEM, an O=Theia Dev certificate, tskey-, S3
    secrets — e.g. through a manifest resource) fails the build and the .deb is
    removed. --allow-dev-certs tolerates the dev cert set (LOCAL bundle only)."""
    import json
    if "-h" in args or "--help" in args:
        print(cmd_dist.__doc__, file=sys.stderr)
        return 0
    # The bare positional is the target — but SKIP option VALUES (`--arch host`'s
    # "host" is not a target). Track tokens consumed by a value-taking option.
    _VALUE_OPTS = {"--arch", "--attr", "--distro", "--version"}
    _skip = {i + 1 for i, a in enumerate(args)
             if a in _VALUE_OPTS and i + 1 < len(args)}
    target = next((a for i, a in enumerate(args)
                   if not a.startswith("-") and i not in _skip), None)
    if not target:
        print("theia dist: <target> is required — e.g. `theia dist services` "
              "(runtime) or `theia dist single` (app).", file=sys.stderr)
        return 1
    # --arch overrides every machine's arch (release the runtime for another
    # arch/os from the same manifest). None → per-machine arch from machine.json.
    arch_override = None
    for i, a in enumerate(args):
        if a == "--arch" and i + 1 < len(args):
            arch_override = [x.strip() for x in args[i + 1].split(",") if x.strip()]
    machines_json = WORKSPACE / _MANIFEST_DIR / "machines.json"
    if not machines_json.is_file():
        print(f"theia dist: no manifest at {machines_json} — run `theia "
              f"manifest {target}` first.", file=sys.stderr)
        return 1
    if _refuse_test_only("dist", WORKSPACE / _MANIFEST_DIR):
        return 1
    mdir = machines_json.parent
    mdoc = json.loads(machines_json.read_text())
    # machines.json is a NAME LIST ({"machines":["central",...]}); every machine
    # is a deploy target. `apps` empty ⇒ this is the RUNTIME manifest (associated
    # with the theia-runtime/theia-services Deb set); non-empty ⇒ an APP manifest
    # (pack one self-contained .deb per machine).
    machines = mdoc["machines"]
    is_runtime = not mdoc.get("apps")
    allow_dev = _ALLOW_DEV_CERTS in args

    if is_runtime:
        return _dist_runtime(mdir, machines, arch_override, allow_dev)
    return _dist_app(mdir, machines, arch_override, allow_dev)


def _dist_app(mdir: Path, machines: list, arch_override,
              allow_dev: bool = False) -> int:
    """APP manifest → ONE self-contained .deb per machine (the Ansible bundle).

    //dist/manifest:<host>_pkg (rules/dist_pkg.bzl), cross-compiled per machine.
    Staged next to the machine's manifest JSON where orchestrate.yml reads it."""
    import json
    import shutil
    rc_final = 0
    for host in machines:
        mj = mdir / host / "machine.json"
        if not mj.is_file():
            print(f"theia dist: missing {mj}", file=sys.stderr)
            return 1
        # --arch overrides the machine's own arch (one build here — the app bundle
        # deploys to a known board, so a single override arch applies to all).
        arch = (arch_override[0] if arch_override
                else json.loads(mj.read_text())["arch"])
        platform = _ARCH_PLATFORM.get(arch)
        if not platform:
            print(f"theia dist: {host}: no bazel platform for arch '{arch}'",
                  file=sys.stderr)
            return 1
        if (rc := _run([
            "bazel", "build",
            f"//{_MANIFEST_DIR}:{host}_pkg",
            f"--platforms={platform}",
        ])) != 0:
            rc_final = rc
            continue
        # Stage the built .deb NEXT TO that host's manifest JSON, where the
        # deploy tooling reads it: orchestrate.yml/install-bundle.yml copy
        # `{{ manifest_dir }}/{{ machine }}/{{ machine }}.deb`. bazel leaves it
        # under bazel-bin/ as a SYMLINK into the output tree; Ansible's copy
        # (and scp) follow a regular file, not a dangling symlink across hosts,
        # so we copy the resolved bytes. This closes the dist→orchestrate chain
        # so a deploy needs NO hand-copy of the artifact.
        built = WORKSPACE / "bazel-bin" / _MANIFEST_DIR / f"{host}.deb"
        if not built.is_file():
            print(f"theia dist: {host}: built target ok but {built} missing "
                  "— cannot stage for deploy", file=sys.stderr)
            rc_final = 1
            continue
        staged = mdir / host / f"{host}.deb"
        staged.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(built, staged)   # resolves the bazel symlink → real file
        # Bake this host's per-FC DATA resources (LUTs, tables declared in the
        # manifest's ProcessLayer.resources) into the deb at
        # /opt/theia/share/<fc>/data/. The bazel pkg can't run serialize-manifest,
        # so — like _inject_services_config — we repack the built deb here.
        if (rc := _inject_resources(staged, mdir / host)) != 0:
            rc_final = rc
            continue
        if not _keys_gate("theia dist", [staged], allow_dev_certs=allow_dev,
                          remove_on_fail=True):
            rc_final = 1
            continue
        print(f"theia dist: staged {staged} ({staged.stat().st_size} bytes)")
    return rc_final


# A resource whose `src` carries this scheme is LAZY: not a file baked into the
# deb, but a model ref (`model:<category>/<name>[@<ver>]`) resolved at runtime by
# `theia models pull` from the S3 model plane. `theia dist` SKIPS these (there is
# no local file to bake); the on-device pull materializes them into the same
# share/<fc>/data dir a baked resource lands in. This is the "lazy resource"
# unification (baked = src on disk; lazy = ref in S3), same descriptor shape.
_MODEL_SCHEME = "model:"


def _is_lazy_resource(src: str) -> bool:
    return src.strip().startswith(_MODEL_SCHEME)


def _baked_resources(machine_dir: Path,
                     verb: str) -> "list[tuple[str, Path, str]] | None":
    """The (fc_name, src_path, dest_rel) triples for every BAKED resource the
    machine's execution.json declares (ProcessLayer.resources). `src` resolves
    against the WORKSPACE; `dest` defaults to the src basename. LAZY resources
    (`model:…`) are skipped. Returns None (after a LOUD error) when a declared
    src is missing — shared by `theia dist` (deb bake) and `theia install`
    (local stage) so both read the same resource contract."""
    import json
    exec_json = machine_dir / "execution.json"
    if not exec_json.is_file():
        return []
    procs = json.loads(exec_json.read_text()).get("processes", [])
    out: list[tuple[str, Path, str]] = []
    for p in procs:
        fc = p.get("name")
        for r in (p.get("resources") or []):
            src = (r.get("src") or "").strip()
            if not src:
                continue
            if _is_lazy_resource(src):
                continue                        # lazy (model:…) → pulled on device
            dest = (r.get("dest") or os.path.basename(src)).strip().lstrip("/")
            src_path = (WORKSPACE / src).resolve()
            if not src_path.is_file():
                print(f"{verb}: {fc}: resource src not found: {src} "
                      f"(resolved {src_path})", file=sys.stderr)
                return None
            out.append((fc, src_path, dest))
    return out


def _stage_resources_local(machine_dir: Path, release: Path) -> int:
    """LOCAL counterpart of _inject_resources: copy the machine's baked resources
    into <release>/share/<fc>/data/<dest> — the SAME relative layout the deb
    lands at /opt/theia/share, so runtime::share_dir_self() (relative default
    `share/<fc>/data`, CWD = current) resolves identically in the dev loop and
    on the device. The share/ tree is rebuilt from scratch each install so a
    resource dropped from the manifest doesn't linger."""
    staged = _baked_resources(machine_dir, "theia install")
    if staged is None:
        return 1
    share = release / "share"
    if share.exists():
        shutil.rmtree(share)
    for fc, src_path, dest in staged:
        adest = share / fc / "data" / dest
        adest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src_path, adest)
    if staged:
        fcs = ",".join(sorted({fc for fc, _, _ in staged}))
        print(f"theia install: staged {len(staged)} resource(s) → "
              f"{share}/{{{fcs}}}/data/", file=sys.stderr)
    return 0


def _inject_resources(deb: Path, machine_dir: Path) -> int:
    """Repack a per-machine app .deb with the DATA resources each FC declared in
    the manifest (ProcessLayer.resources), staged under
    /opt/theia/share/<fc>/data/<dest>.

    The resource list rides in the machine's execution.json (serialize-manifest
    emits `resources: [{src,dest}]` per process). `src` is resolved relative to
    the WORKSPACE (where `theia dist` runs); `dest` is the relative path under the
    FC's share/data dir. A code-only FC (no resources) is a no-op. LAZY resources
    (`src` = `model:...`) are SKIPPED — they are pulled on-device by `theia models
    pull`, not baked here. Root-owns the added files, mirroring
    _inject_services_config."""
    import shutil
    import tempfile
    staged_files = _baked_resources(machine_dir, "theia dist")
    if staged_files is None:
        return 1
    if not staged_files:
        return 0
    with tempfile.TemporaryDirectory() as td:
        root = Path(td) / "root"
        root.mkdir()
        if (rc := _run(["dpkg-deb", "-R", str(deb), str(root)])) != 0:
            return rc
        for fc, src_path, dest in staged_files:
            adest = root / "opt" / "theia" / "share" / fc / "data" / dest
            adest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src_path, adest)
            adest.chmod(0o644)
        rebuilt = Path(td) / deb.name
        if (rc := _run(["dpkg-deb", "--build", "--root-owner-group",
                        str(root), str(rebuilt)])) != 0:
            return rc
        deb.chmod(0o644)
        shutil.copyfile(rebuilt, deb)
        n = len(staged_files)
        fcs = ",".join(sorted({fc for fc, _, _ in staged_files}))
        print(f"theia dist: baked {n} resource(s) into {deb.name} "
              f"→ /opt/theia/share/{{{fcs}}}/data/")
    return 0


# The two runtime service ROLES the services deb carries config for. `master` is
# the full-platform coordinator (all FCs); `zonal` is the per-board worker slice
# (shwa). The rig declares both as machines (name == role), so one
# serialize pass emits both slices — see _generate_role_configs.
_SERVICES_ROLES = ("master", "zonal")


def _generate_role_configs(dest_root: Path) -> int:
    """Serialize the framework services rig and lay each ROLE's per-FC config
    JSON (+ executor.json + config-defaults.json) under dest_root/<role>/. This
    is the SAME config `theia manifest` emits per machine — keyed by ROLE so the
    theia-services deb can ship it at /opt/theia/config/<role>/ and `theia
    install` selects by the machine's role (closing the deb-path gap vs the
    local-install / S3-manifest paths, which already carry config). Returns 0 on
    success.

    The rig declares exactly two machines whose NAME is their ROLE (master,
    zonal), so one serialize pass yields both role slices — copy each machine's
    config/ dir straight to dest_root/<role>/.
    """
    import shutil
    import tempfile
    # serialize-manifest must import manifest.services.rig — resolvable from
    # THEIA_ROOT (the framework's manifest/ package lives there).
    env = {"PYTHONHASHSEED": "0", **os.environ, "PYTHONPATH": f"{THEIA_ROOT}{os.pathsep}"
           + os.environ.get("PYTHONPATH", "")}
    with tempfile.TemporaryDirectory() as td:
        out = Path(td) / "rig"
        argv = ["artheia", "serialize-manifest", "manifest.services.rig",
                "--arch", "x86_64", "--out", str(out)]
        if _run(argv, cwd=THEIA_ROOT) != 0:
            # Fall back to the env-injected import path if cwd alone didn't put
            # manifest.* on sys.path.
            proc = subprocess.run(argv, cwd=THEIA_ROOT, env=env)
            if proc.returncode != 0:
                print("theia release: role config gen failed", file=sys.stderr)
                return proc.returncode
        # Machine name == role (master, zonal): copy each machine's config/.
        for role in ("master", "zonal"):
            mcfg = out / role / "config"
            if not mcfg.is_dir():
                print(f"theia release: no config/ for role {role}",
                      file=sys.stderr)
                return 1
            dst = dest_root / role
            dst.mkdir(parents=True, exist_ok=True)
            files = list(mcfg.glob("*.json"))
            for f in files:
                shutil.copy2(f, dst / f.name)
            print(f"theia release: role config {role} → {dst} "
                  f"({len(files)} files)")
    return 0


def _inject_services_config(services_deb: Path) -> int:
    """Repack a built theia-services .deb with per-role config under
    /opt/theia/config/<role>/. The bazel pkg_deb stays config-free (it can't run
    serialize-manifest); `theia release` injects the generated role slices here
    so the on-device services deb carries its own defaults — symmetric with the
    local `theia install` and S3-manifest paths. Root-owns the added files."""
    import shutil
    import tempfile
    if not services_deb.is_file():
        return 0
    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        root = tdp / "root"
        ctrl = tdp / "ctrl"
        root.mkdir(); ctrl.mkdir()
        # Unpack data + control.
        if (rc := _run(["dpkg-deb", "-R", str(services_deb), str(root)])) != 0:
            return rc
        cfg_root = root / "opt" / "theia" / "config"
        if (rc := _generate_role_configs(cfg_root)) != 0:
            return rc
        # Repack root-owned (dpkg-deb -b honors --root-owner-group).
        rebuilt = tdp / services_deb.name
        if (rc := _run(["dpkg-deb", "--build", "--root-owner-group",
                        str(root), str(rebuilt)])) != 0:
            return rc
        # The staged deb was copied from a read-only bazel output (copy2 preserves
        # mode), so make it writable before overwriting in place.
        services_deb.chmod(0o644)
        shutil.copyfile(rebuilt, services_deb)
        print(f"theia release: injected /opt/theia/config/{{{','.join(_SERVICES_ROLES)}}} "
              f"into {services_deb.name}")
    return 0


def _fix_deb_depends(deb: Path) -> int:
    """Recompute a deb's SYSTEM-lib Depends from its own ELF binaries via
    dpkg-shlibdeps, so the soname-versioned names (libgrpc++/libprotobuf) match
    the BUILD HOST's Ubuntu — NOT the bazel select's hardcoded default.

    Why: the packaging rule's `Depends:` is a jammy-default fallback keyed on
    --define theia_target=noble / distro=ubuntu24. A NATIVE noble build that
    forgets the define silently ships jammy names (libgrpc++1/libprotobuf23),
    which don't exist on 24.04 → dpkg leaves theia-services unconfigured on the
    board. Deriving the deps from the actual linked ELFs makes the plane
    self-correct: build on noble → noble deps, no define to forget. Mirrors
    .github/scripts/fix-deb-depends.sh (the CI path). Inter-package deps
    (theia-*, libnanopb-dev, build-essential) are preserved; only system-lib
    entries are re-resolved. No-op (returns 0) if dpkg-shlibdeps is unavailable
    or the deb has no ELFs (arm64 static-links its closure — nothing to fix)."""
    import shutil as _sh
    import subprocess
    import tempfile
    if not _sh.which("dpkg-shlibdeps") or not _sh.which("dpkg-deb"):
        return 0   # not on a dpkg host (e.g. a mac dev box) — leave the fallback
    work = Path(tempfile.mkdtemp(prefix="fixdep-"))
    try:
        subprocess.run(["dpkg-deb", "-R", str(deb), str(work)], check=True,
                       capture_output=True)
        opt = work / "opt" / "theia"
        elfs = []
        for f in opt.rglob("*") if opt.exists() else []:
            if not f.is_file():
                continue
            if "/bin/" not in str(f) and ".so" not in f.name:
                continue
            r = subprocess.run(["file", str(f)], capture_output=True, text=True)
            if "ELF" in r.stdout:
                elfs.append(str(f.relative_to(work)))
        if not elfs:
            return 0   # nothing linked (arm64 static closure) — keep the fallback
        (work / "debian").mkdir(exist_ok=True)
        (work / "debian" / "control").write_text("")
        env = dict(os.environ, LD_LIBRARY_PATH="opt/theia/lib")
        out = subprocess.run(["dpkg-shlibdeps", "-O", "--ignore-missing-info",
                              "-e", *elfs], cwd=str(work), env=env,
                             capture_output=True, text=True)
        sysd = ""
        for ln in out.stdout.splitlines():
            if ln.startswith("shlibs:Depends="):
                sysd = ln[len("shlibs:Depends="):]
                break
        if not sysd:
            return 0   # shlibdeps found nothing usable — keep the fallback
        # preserve the inter-package deps from the original control; swap the
        # system-lib set for shlibdeps' host-correct resolution.
        ctrl = work / "DEBIAN" / "control"
        orig = ""
        for ln in ctrl.read_text().splitlines():
            if ln.startswith("Depends:"):
                orig = ln[len("Depends:"):].strip()
        keep = [d.strip() for d in orig.split(",")
                if d.strip().startswith(("theia-", "libnanopb-dev", "build-essential"))]
        newlist, seen = [], set()
        for d in keep + [s.strip() for s in sysd.split(",")]:
            name = d.split()[0] if d else ""
            if name and name not in seen:
                seen.add(name); newlist.append(d)
        newdeps = ", ".join(newlist)
        lines = []
        for ln in ctrl.read_text().splitlines():
            lines.append(f"Depends: {newdeps}" if ln.startswith("Depends:") else ln)
        ctrl.write_text("\n".join(lines) + "\n")
        # The staged deb is a copy of a bazel output — read-only (0555); make it
        # writable so dpkg-deb can rebuild in place (else "Permission denied").
        deb.chmod(0o644)
        subprocess.run(["dpkg-deb", "-b", str(work), str(deb)], check=True,
                       capture_output=True)
        print(f"theia dist: fixed {deb.name} Depends → {newdeps}")
        return 0
    except subprocess.CalledProcessError as e:
        print(f"theia dist: shlibdeps fixup skipped for {deb.name}: "
              f"{e.stderr.decode(errors='replace')[:160] if e.stderr else e}",
              file=sys.stderr)
        return 0   # non-fatal: fall back to the hardcoded Depends
    finally:
        _sh.rmtree(work, ignore_errors=True)


def _dist_runtime(mdir: Path, machines: list, arch_override,
                  allow_dev: bool = False) -> int:
    """RUNTIME manifest → the framework theia-runtime + theia-services Deb set.

    The manifest is ASSOCIATED with the runtime plane's prebuilt package targets
    (packaging/theia:theia-{runtime,services}_deb) rather than a per-machine
    pack — colony installs these on a fresh board. Builds per DISTINCT arch (each
    machine's own arch, or the --arch override list), collects the .debs into
    dist/debian/<pkg>/ (the same layout `theia release` reads to push to S3)."""
    import json
    import shutil
    # The set of arches to build. --arch overrides; else the union of the
    # machines' own arches (a mixed-arch runtime manifest builds each once).
    if arch_override:
        arches = arch_override
    else:
        arches = sorted({json.loads((mdir / h / "machine.json").read_text())["arch"]
                         for h in machines})
    deb_dir = WORKSPACE / _DIST_DEBIAN
    deb_dir.mkdir(parents=True, exist_ok=True)
    # The two on-device runtime debs (supervisor + services) — the association.
    runtime_targets = ["//packaging/theia:theia-runtime_deb",
                       "//packaging/theia:theia-services_deb"]
    rc_final = 0
    for arch in arches:
        # --arch takes registry tokens (host/rpi4/jetson); a machine.json arch is
        # a bazel arch (x86_64/aarch64). Accept either → a bazel platform label.
        platform = _RELEASE_ARCH.get(arch) or _ARCH_PLATFORM.get(arch)
        if not platform:
            print(f"theia dist: no bazel platform for arch '{arch}' "
                  f"(known: {', '.join(sorted(set(_RELEASE_ARCH) | set(_ARCH_PLATFORM)))})",
                  file=sys.stderr)
            return 1
        # Registry targets beyond the aarch64 default (rpi4, which the .bazelrc
        # `--define=theia_target=rpi4` default covers) must pass their define so
        # the theia_target-keyed selects fire: the toolchain's sysroot pick, the
        # etcd foreign_cc cross cache, com's codegen toolset.
        _tgt_define = ([f"--define=theia_target={arch}"]
                       if arch in _TARGETS and arch != "host" else [])
        if (rc := _run(["bazel", "build", *runtime_targets,
                        f"--platforms={platform}", *_tgt_define])) != 0:
            rc_final = rc
            continue
        # Collect the built .debs into dist/debian/<pkg>/ (bazel outputs are
        # read-only; unlink any stale dest before copy2). `theia release` reads
        # this same layout to push the runtime plane to S3.
        bin_root = WORKSPACE / "bazel-bin" / "packaging" / "theia"
        for f in bin_root.glob("*.deb"):
            pkg = f.name.split("_")[0]      # theia-runtime_0.2.2_amd64.deb → theia-runtime
            if pkg not in ("theia-runtime", "theia-services"):
                continue
            dst = deb_dir / pkg
            dst.mkdir(parents=True, exist_ok=True)
            dst_f = dst / f.name
            if dst_f.exists():
                dst_f.unlink()
            shutil.copy2(f, dst_f)
            print(f"theia dist: {arch}: staged {dst_f.name} → {dst}/")
            # The on-device services deb carries its own per-role config defaults
            # at /opt/theia/config/<role>/ — inject them here (the bazel pkg_deb
            # is config-free; serialize-manifest runs at release time). Arch-
            # independent (config JSON is params, not binaries), so injecting per
            # built services deb is fine.
            if pkg == "theia-services":
                if (rc := _inject_services_config(dst_f)) != 0:
                    rc_final = rc
            # Recompute the system-lib Depends from the ELFs on THIS build host so
            # a native x86 plane (noble vs jammy) gets the right grpc/protobuf
            # sonames regardless of the bazel --define. No-op for the arm64 cross
            # build (static closure, no ELF sys-deps). See _fix_deb_depends.
            _fix_deb_depends(dst_f)
            if not _keys_gate("theia dist", [dst_f], allow_dev_certs=allow_dev,
                              remove_on_fail=True):
                rc_final = 1
    return rc_final



# ── theia build-debs — build the installable package set (.deb + .rpm) ───────
_DIST_DEBIAN = "dist/debian"
_DIST_RPM = "dist/rpm"

# arch token (from --arch) → bazel platform label, derived from the target
# registry. host = native amd64; rpi4/jetson = aarch64 cross-builds (each needs its
# sysroot + the cross toolchain). Adding a board = a _TARGETS entry, nothing here.
_RELEASE_ARCH = {a: _platform_label(a, qualified=False) for a in _TARGETS}

# The bazel-buildable package targets: (deb_target, rpm_target). Python wheels
# (framework, rf) + the CMake GUI are handled out-of-band below. The .rpm (AGL /
# Yocto images) is opt-in (theia build-debs --rpm); .deb is the default.
# Runtime/services split into machine + -dev: the .rpm is machine-only — a -dev
# package is build-time, never shipped to an image, so it has no .rpm.
_RELEASE_BAZEL_PKGS = [
    ("//packaging/theia:theia-runtime_deb",      "//packaging/theia:theia-runtime_rpm"),
    ("//packaging/theia:theia-runtime-dev_deb",  None),
    ("//packaging/theia:theia-services_deb",     "//packaging/theia:theia-services_rpm"),
    ("//packaging/theia:theia-services-dev_deb",  None),
    ("//packaging/theia:theia-system-dev_deb",   None),
]


def _build_framework_deb(out_dir: Path, version: str = "0.3.0") -> int:
    """Build theia-framework as a real .deb — WHEELS-AS-DATA, no system Python.

    Theia does NOT own the user's Python. The deb ships only:
      wheels/*.whl    artheia + rf-theia + their deps, as WHEELS. The USER drops
                      them into THEIR OWN venv:
                        python3 -m venv .venv && . .venv/bin/activate
                        pip install --find-links /opt/theia/wheels artheia rf-theia
                      (or from a pip server). No postinst, no /opt/theia/lib/python,
                      no writes to system site-packages.
      rules/, toolchains/   the bazel rules a workspace's MODULE.bazel needs.
      bin/{theia,artheia,artheia-lsp,artheia-mcp}   shims — `theia` is pure
                      stdlib (works before any venv, for init/manifest/install);
                      the artheia ones exec the artheia from the user's ACTIVE
                      venv (PATH), erroring with the pip line if absent.
      setup.{bash,zsh}      `source` to put /opt/theia/bin on PATH + THEIA_ROOT.

    Architecture: all (pure data + shell shims). Built with dpkg-deb."""
    import shutil

    pkg_root = WORKSPACE / "packaging" / "theia" / "framework"
    stage = out_dir / "_stage"
    if stage.exists():
        shutil.rmtree(stage)
    opt = stage / "opt" / "theia"
    (opt / "bin").mkdir(parents=True, exist_ok=True)
    wheels = opt / "wheels"
    wheels.mkdir(parents=True, exist_ok=True)

    # artheia + rf-theia WHEELS (the user pip-installs these into their venv).
    for src in (WORKSPACE / "artheia", WORKSPACE / "rf-theia"):
        if (src / "pyproject.toml").is_file():
            if (rc := _run([sys.executable, "-m", "pip", "wheel", "--no-deps",
                            "-w", str(wheels), str(src)])) != 0:
                return rc
    # Their third-party deps as wheels too, so the user's `pip install
    # --find-links /opt/theia/wheels artheia rf-theia` resolves fully OFFLINE.
    # Derive the dep set from the packages' OWN metadata (pip download <src>/)
    # rather than hand-listing — picks up artheia's (textX/Jinja2/click/PyYAML/
    # fastmcp) AND rf-theia's (robotframework/grpcio/numpy/pandas/asteval/…).
    # nanopb is added explicitly (its generator CLI is used at build time).
    dep_srcs = [str(WORKSPACE / d) for d in ("artheia", "rf-theia")
                if (WORKSPACE / d / "pyproject.toml").is_file()]
    # nanopb: proto genrule CLI. watchdog/pathspec: the work-with-me skill server
    # (shipped under /opt/theia/skills, wired by the scaffolded .mcp.json) — its
    # deps beyond mcp/fastmcp, bundled so the workspace venv resolves them offline.
    if (rc := _run([sys.executable, "-m", "pip", "download",
                    "--dest", str(wheels), "nanopb>=0.4.9",
                    "watchdog>=4.0.0", "pathspec>=0.12.0", *dep_srcs])) != 0:
        print("theia release: dep wheel download failed — the user will need "
              "PyPI reachable when they pip-install artheia/rf-theia.",
              file=sys.stderr)

    # bazel rules + toolchains the downstream workspace's MODULE.bazel needs.
    for d in ("rules", "toolchains"):
        if (WORKSPACE / d).is_dir():
            shutil.copytree(WORKSPACE / d, opt / d, dirs_exist_ok=True)
    _stage_go(WORKSPACE / "go", opt / "go")
    # Make /opt/theia the `pero_theia` BAZEL MODULE root (same name+version as the
    # repo). A consuming ws does bazel_dep(pero_theia)+local_path_override(/opt/
    # theia), and @pero_theia//platform/runtime|supervisor/tombstone resolve
    # against the tree theia-runtime-dev ships at /opt/theia/platform/... The root
    # BUILD makes the module dir a valid package.
    shutil.copy2(WORKSPACE / "packaging" / "theia" / "module" / "MODULE.bazel",
                 opt / "MODULE.bazel")
    # How that MODULE.bazel builds its pinned nanopb.
    (opt / "third_party" / "nanopb").mkdir(parents=True, exist_ok=True)
    for f in ("BUILD.bazel", "nanopb.BUILD"):
        shutil.copy2(WORKSPACE / "third_party" / "nanopb" / f, opt / "third_party" / "nanopb" / f)
    if not (opt / "BUILD.bazel").exists():
        (opt / "BUILD.bazel").write_text(
            '# pero_theia module root (the installed /opt/theia).\n'
            'package(default_visibility = ["//visibility:public"])\n')
    # theia.py itself (the workspace lifecycle driver) + setup scripts. It lives
    # under tools/ in the source tree; mirror that into the deb so the in-root
    # `theia` shim and the deb bin shim resolve it the same way.
    (opt / "tools").mkdir(parents=True, exist_ok=True)
    shutil.copy2(THEIA_ROOT / "tools" / "theia.py", opt / "tools" / "theia.py")
    # The no-keys gate theia.py runs on every package it builds (hardening H):
    # without it an installed `theia release-swp` would refuse to ship anything.
    shutil.copy2(THEIA_ROOT / "tools" / "no_keys_gate.py",
                 opt / "tools" / "no_keys_gate.py")
    for s in ("setup.sh",):
        shutil.copy2(pkg_root / s, opt / s)
    # tdb / rtdb — the Python live-inspect CLIs. They're NOT bazel artifacts and
    # NOT in the artheia wheel: their code lives under tools/{tdb,rtdb}/. Ship it
    # so `tdb`/`rtdb` work from a deb install (tutorial ch2 §2.4). tdb.py derives
    # REPO = parents[2] of its own path → /opt/theia (has system/tools/tdb/tdb.art
    # + platform/proto), and imports artheia.probe from the user's venv (on PATH).
    for probe_cli in ("tdb", "rtdb"):
        src = THEIA_ROOT / "tools" / probe_cli
        if not src.is_dir():
            continue
        shutil.copytree(
            src, opt / "tools" / probe_cli, dirs_exist_ok=True,
            ignore=shutil.ignore_patterns("__pycache__", "*.pyc"))
    # theia MCP server — tools/theia_mcp.py (the dev-loop + tdb/rtdb + colony
    # tools as MCP). Ship it so a consuming workspace's scaffolded .mcp.json can
    # start the `theia` server against the installed prefix: the workspace venv's
    # python runs /opt/theia/tools/theia_mcp.py with PYTHONPATH=/opt/theia/tools
    # (so `import theia` resolves) and THEIA_INVOCATION_CWD=<workspace>.
    if (THEIA_ROOT / "tools" / "theia_mcp.py").is_file():
        shutil.copy2(THEIA_ROOT / "tools" / "theia_mcp.py",
                     opt / "tools" / "theia_mcp.py")

    # Skills — the agent skills (theia orientation, tasks, work-with-me) → /opt/
    # theia/skills. A consuming workspace points its tooling here (and the
    # scaffolded .mcp.json launches work-with-me's server from this tree). Drop
    # heavy/dev-only bits (venvs, caches, node_modules) from the copy.
    skills_src = THEIA_ROOT / "contrib" / "skills"
    if skills_src.is_dir():
        shutil.copytree(
            skills_src, opt / "skills", dirs_exist_ok=True,
            ignore=shutil.ignore_patterns(
                "__pycache__", "*.pyc", ".venv", "node_modules", "*.egg-info"))

    # `theia` launcher — PURE STDLIB (theia.py imports nothing from artheia), so
    # `theia init/manifest/install/start` work before the user has a venv.
    (opt / "bin" / "theia").write_text(
        '#!/bin/sh\nexec python3 "$(dirname "$0")/../tools/theia.py" "$@"\n')
    (opt / "bin" / "theia").chmod(0o755)
    # artheia / -lsp / -mcp shims — exec the artheia from the user's ACTIVE venv
    # (resolved on PATH, skipping THIS shim dir to avoid recursion). The Python
    # layer lives in the user's venv, NOT under /opt/theia. If artheia isn't
    # importable, print the one-line pip install and exit non-zero.
    _PIP_HINT = ("artheia is not installed in your active Python. Create/activate "
                 "a venv and install it:\\n"
                 "  python3 -m venv .venv && . .venv/bin/activate\\n"
                 "  pip install --find-links /opt/theia/wheels artheia rf-theia")
    for name, mod in (("artheia", "artheia.cli"),
                      ("artheia-lsp", "artheia.lsp.server"),
                      ("artheia-mcp", "artheia.adapters.mcp_server")):
        shim = opt / "bin" / name
        # Find <name> on PATH excluding our own bin dir, else fall back to the
        # current python -m if artheia imports, else print the hint.
        shim.write_text(
            "#!/bin/sh\n"
            'D="$(cd "$(dirname "$0")" && pwd)"\n'
            f'real=$(PATH=$(echo "$PATH" | tr ":" "\\n" | grep -v "^$D$" '
            f'| paste -sd:) command -v {name} 2>/dev/null)\n'
            f'[ -n "$real" ] && exec "$real" "$@"\n'
            f'python3 -c "import {mod}" 2>/dev/null && '
            f'exec python3 -m {mod} "$@"\n'
            f'printf "%b\\n" "{_PIP_HINT}" >&2\nexit 127\n')
        shim.chmod(0o755)

    # tdb / rtdb shims — run the shipped tools/{tdb,rtdb}/<cli>.py directly. They
    # import artheia.probe from the user's ACTIVE venv (on PATH), so guard on
    # artheia being importable and print the pip hint otherwise, same as above.
    for cli in ("tdb", "rtdb"):
        if not (opt / "tools" / cli / f"{cli}.py").is_file():
            continue
        shim = opt / "bin" / cli
        shim.write_text(
            "#!/bin/sh\n"
            'D="$(cd "$(dirname "$0")" && pwd)"\n'
            # Guard on the ACTUAL submodule the CLI needs (a bare `import artheia`
            # can succeed on an empty namespace-package stub whose __file__ is
            # None, then crash deeper) — check artheia.gen_server.probe.
            'python3 -c "import artheia.gen_server.probe" 2>/dev/null && '
            f'exec python3 "$D/../tools/{cli}/{cli}.py" "$@"\n'
            f'printf "%b\\n" "{_PIP_HINT}" >&2\nexit 127\n')
        shim.chmod(0o755)

    # control — pure data + shims; depends only on python3 (no pip, no postinst).
    ctrl = stage / "DEBIAN"
    ctrl.mkdir(parents=True, exist_ok=True)
    installed_kb = int(_du_kb(opt))
    (ctrl / "control").write_text(
        "Package: theia-framework\n"
        f"Version: {version}\n"
        "Architecture: all\n"
        "Section: devel\n"
        "Priority: optional\n"
        "Maintainer: Theia <theia@example.com>\n"
        f"Installed-Size: {installed_kb}\n"
        "Depends: python3\n"
        "Description: Theia framework — artheia/rf-theia wheels + bazel rules + CLIs\n")

    deb = out_dir / f"theia-framework_{version}_all.deb"
    if (rc := _run(["dpkg-deb", "--build", "--root-owner-group",
                    str(stage), str(deb)])) != 0:
        return rc
    shutil.rmtree(stage, ignore_errors=True)
    print(f"theia release: framework .deb → {deb}", file=sys.stderr)
    return 0


def _du_kb(path: Path) -> int:
    out = subprocess.run(["du", "-sk", str(path)], capture_output=True, text=True)
    try:
        return int(out.stdout.split()[0])
    except (ValueError, IndexError):
        return 0


# ── NO KEY MATERIAL IN ANY PACKAGE (hardening H) ─────────────────────────────
# Every packaging verb (release, release-swp, release-role, dist, build-debs,
# models push) runs its finished artifacts through tools/no_keys_gate.py — ONE
# scanner — and FAILS on a finding: *.key / private-key PEM / O=Theia Dev certs /
# tskey- / S3 secrets, in a directory or any archive (tar/zip/.deb/.mender,
# nested). `--allow-dev-certs` tolerates only the dev cert set (certs/ dirs) and
# only for a LOCAL bundle: every verb refuses it together with --s3.
_ALLOW_DEV_CERTS = "--allow-dev-certs"


def _keys_gate(verb: str, paths: "list", allow_dev_certs: bool = False,
               remove_on_fail: bool = False) -> bool:
    """Run the no-keys gate over `paths` (dirs or archives). True = may ship.
    On a finding the message names the file inside each artifact; with
    remove_on_fail the offending artifacts are deleted so they cannot be pushed
    by hand. Fails CLOSED if the scanner itself cannot be loaded."""
    try:
        import no_keys_gate as _nk
    except ImportError:
        try:
            import importlib.util
            spec = importlib.util.spec_from_file_location(
                "no_keys_gate", Path(__file__).resolve().parent / "no_keys_gate.py")
            _nk = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(_nk)   # type: ignore[union-attr]
        except (OSError, AttributeError, ImportError) as e:
            print(f"{verb}: NO-KEYS GATE cannot load tools/no_keys_gate.py ({e}) "
                  "— refusing to ship unscanned artifacts.", file=sys.stderr)
            return False
    paths = [Path(p) for p in paths if p]
    if not paths:
        return True
    labels = {}
    for p in paths:
        try:
            labels[str(p)] = str(p.relative_to(WORKSPACE))
        except ValueError:
            labels[str(p)] = str(p)
    ok = _nk.gate(paths, verb=verb, allow_dev_certs=allow_dev_certs,
                  labels=labels)
    if not ok and remove_on_fail:
        for p in paths:
            if p.is_file():
                p.unlink()
                print(f"{verb}: removed {labels[str(p)]} (failed the no-keys gate)",
                      file=sys.stderr)
    return ok


def _refuse_dev_certs_with_s3(verb: str, args: "list[str]", s3_url) -> bool:
    """--allow-dev-certs is for a LOCAL dev bundle; never on a publish."""
    if _ALLOW_DEV_CERTS in args and s3_url:
        print(f"{verb}: {_ALLOW_DEV_CERTS} is for a LOCAL dev bundle only and is "
              "refused with --s3 (a published package never carries key material).",
              file=sys.stderr)
        return True
    return False


def _release_runtime_plane(target: str, args: list[str]) -> int:
    """Build (via `theia dist <target>`) + push the RUNTIME plane to S3.

    The runtime-plane counterpart to `theia release-swp` (the app/SWP plane):
      theia release <target> [--attr ATTR] [--arch A] [--version V] [--s3 URL] [--bucket B]

    Makes the manifest anew (`theia manifest <target>`) and builds the theia-runtime +
    theia-services .debs from it (theia dist
    associates a runtime manifest with that Deb set), then `aws s3 cp`s them to
    s3://<bucket>/<ver>-<abi>/ — the versioned runtime plane colony provisions a
    fresh board from (the `runtime_build` a Distribution role references). Omit
    --s3 to build + stage locally only (dist/debian/)."""
    import json
    import os
    import shutil
    import subprocess

    def _opt(name, default=None):
        for i, a in enumerate(args):
            if a == name and i + 1 < len(args):
                return args[i + 1]
        return default

    ver = _opt("--version", "0.3.0")
    s3_url = _opt("--s3")
    bucket = _opt("--bucket") or os.environ.get("THEIA_RUNTIME_BUCKET", "theia-runtime")
    arch_opt = _opt("--arch")
    allow_dev = _ALLOW_DEV_CERTS in args
    if _refuse_dev_certs_with_s3("theia release", args, s3_url):
        return 2

    # The boards' trees go out with the packages: made anew here, or a release would ship what dist/manifest happened to hold.
    attr = _opt("--attr")
    if (rc := cmd_manifest([target] + (["--attr", attr] if attr else []))) != 0:
        print("theia release: no manifest, nothing to push.", file=sys.stderr)
        return rc

    # Build the runtime debs into dist/debian/ via the shared dist path (passes
    # --arch through so the runtime is released for the requested arch/os).
    dist_args = ([target] + (["--arch", arch_opt] if arch_opt else [])
                 + ([_ALLOW_DEV_CERTS] if allow_dev else []))
    if (rc := cmd_dist(dist_args)) != 0:
        print("theia release: dist build failed — nothing to push.",
              file=sys.stderr)
        return rc

    deb_dir = WORKSPACE / _DIST_DEBIAN
    debs = sorted(deb_dir.glob("theia-runtime/*.deb")) \
        + sorted(deb_dir.glob("theia-services/*.deb"))
    if not debs:
        print(f"theia release: no runtime debs under {deb_dir} after dist — is "
              f"'{target}' a runtime manifest (machines.json apps: [])?",
              file=sys.stderr)
        return 1

    if not s3_url:
        if not _keys_gate("theia release", debs, allow_dev_certs=allow_dev):
            return 1
        print(f"theia release: built {len(debs)} runtime .deb(s) → {deb_dir}/ "
              "(no --s3 → local only).", file=sys.stderr)
        for d in debs:
            print(f"  {d.relative_to(WORKSPACE)}", file=sys.stderr)
        return 0

    if not shutil.which("aws"):
        print("theia release: aws cli not found — built the debs; push from a "
              "host that has it.", file=sys.stderr)
        return 1
    env = {**os.environ,
           "AWS_ACCESS_KEY_ID": os.environ.get("MINIO_USER", "theia"),
           "AWS_SECRET_ACCESS_KEY": os.environ.get("MINIO_PASSWORD", "theiaminio"),
           "AWS_DEFAULT_REGION": "us-east-1"}
    aws = ["aws", "--endpoint-url", s3_url, "s3"]
    # Group debs by KEY (<ver>-<abi>) — a mixed-arch runtime manifest lands each
    # board's slice under its own key. The abi is the REGISTRY abi_key when
    # --arch names a registry target (bookworm-arm64 vs focal-arm64 vs
    # jammy-arm64 — three DIFFERENT aarch64 ABIs whose debs all end _arm64, so
    # the filename suffix alone would collide them on the plane); the filename
    # suffix is the fallback for the legacy bare-arch path.
    import hashlib
    _abi_override = None
    _arch_filter = None
    if arch_opt:
        t = _target(arch_opt)
        if t and t.get("abi_key"):
            _abi_override = t["abi_key"]
            _arch_filter = t["deb_arch"]
    by_key: dict = {}
    for d in debs:
        _fn_arch = d.stem.rsplit("_", 1)[-1]
        # dist/debian/ accumulates debs across releases/arches; when releasing
        # a specific registry target, only ITS deb_arch belongs under the abi
        # key (a stale amd64 deb must never land under a jammy-arm64 key).
        if _arch_filter and _fn_arch != _arch_filter:
            print(f"theia release: skipping {d.name} (arch {_fn_arch} != "
                  f"{_arch_filter} for --arch {arch_opt})", file=sys.stderr)
            continue
        # Also skip debs from a DIFFERENT version than the one being released.
        if f"_{ver}_" not in d.name:
            print(f"theia release: skipping {d.name} (version != {ver})",
                  file=sys.stderr)
            continue
        abi = _abi_override or _fn_arch
        by_key.setdefault(f"{ver}-{abi}", []).append((d, abi))

    # ── Everything this release uploads is ASSEMBLED FIRST and run through the
    # no-keys gate before a single byte leaves the host: the debs, the manifest
    # tree and the manifest tarball per key. The manifest is uploaded from a COPY
    # (dist/debian/_manifest-upload/) that already lacks debs / BUILD files /
    # certs/ / *.key, so the scanned set IS the uploaded set (2026-11-19: the
    # dev PRIVATE keys in <machine>/certs/ reached the anonymously readable
    # runtime bucket).
    import tarfile
    man_dir = WORKSPACE / _MANIFEST_DIR
    man_up = deb_dir / "_manifest-upload"
    if man_up.exists():
        shutil.rmtree(man_up)
    man_tgzs: dict = {}
    if man_dir.is_dir():
        for p in sorted(man_dir.rglob("*")):
            rel = p.relative_to(man_dir)
            if (p.is_file() and not p.is_symlink()
                    and p.suffix not in (".deb", ".key")
                    and p.name != "BUILD.bazel" and "certs" not in rel.parts):
                (man_up / rel).parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(p, man_up / rel)
        man_up.mkdir(parents=True, exist_ok=True)
        # ALSO ship the manifest as ONE tarball so colony can pull it with a
        # single HTTP GET + unpack (MinIO buckets are anon-readable over HTTP
        # but not S3-LIST'able without the aws cli, and per-file get_url is
        # fragile). manifest.tar.gz = the upload copy above.
        ota_dir = THEIA_ROOT / "platform" / "runtime" / "ota"
        for key in by_key:
            man_tgz = deb_dir / f"manifest-{key}.tar.gz"
            with tarfile.open(man_tgz, "w:gz") as tf:
                for p in sorted(man_up.rglob("*")):
                    if p.is_file():
                        tf.add(p, arcname=str(p.relative_to(man_up)))
                # The on-device OTA assets theia authors (platform/runtime/ota/):
                # the launcher (theia-run.sh) + the Mender update-modules
                # (theia-swp/theia-release). Travel them
                # WITH the S3 manifest so colony pushes them to EVERY rig — container
                # and physical board alike — with no theia checkout on the
                # controller. colony reads them from the S3 cache (ota/…).
                if ota_dir.is_dir():
                    # theia-run.sh at the tarball root (colony's theia_run_src
                    # default is <cache>/theia-run.sh) + ota/modules.
                    run_sh = ota_dir / "theia-run.sh"
                    if run_sh.is_file():
                        tf.add(run_sh, arcname="theia-run.sh")
                    for p in sorted((ota_dir / "modules").rglob("*")):
                        if p.is_file():
                            tf.add(p, arcname="ota/" + str(p.relative_to(ota_dir)))
            man_tgzs[key] = man_tgz
    gated = ([d for es in by_key.values() for d, _ in es]
             + ([man_up] if man_up.is_dir() else []) + list(man_tgzs.values()))
    if not _keys_gate("theia release", gated):
        for t in man_tgzs.values():
            t.unlink(missing_ok=True)
        print("theia release: NOTHING pushed to S3.", file=sys.stderr)
        return 1

    subprocess.run([*aws, "mb", f"s3://{bucket}"], env=env)  # idempotent
    rc_final = 0
    pushed = []
    for key, entries in by_key.items():
        deb_meta = []
        for d, abi in entries:
            dst = f"s3://{bucket}/{key}/{d.name}"
            print(f"$ aws cp {d.name} {dst}", file=sys.stderr)
            if subprocess.run([*aws, "cp", str(d), dst], env=env).returncode != 0:
                rc_final = 1
                continue
            pushed.append(f"{key}/{d.name}")
            deb_meta.append({"file": f"{key}/{d.name}",
                             "sha256": hashlib.sha256(d.read_bytes()).hexdigest()})
        # The runtime-plane index the GS catalog reads (GET /api/planes/runtime →
        # <key>/index.json). WITHOUT it the debs upload but the GS never lists the
        # runtime — a Distribution can't reference it. Schema mirrors release-swp's.
        #
        # `distro` = the FULL abi_key (noble-amd64 / jammy-arm64), taken from the
        # grouped entries — NOT key.rsplit("-", 1), which split on the LAST hyphen
        # and mangled a multi-part abi (0.3.0-jammy-arm64 → version "0.3.0-jammy",
        # distro "arm64" — the LSB codename leaked into the version and the GS
        # distribution label lost it). The abi is constant within a by_key group.
        _abi = entries[0][1]
        _ver = key[: -(len(_abi) + 1)] if key.endswith("-" + _abi) else ver
        idx = {"plane": "runtime", "version": _ver, "distro": _abi,
               "key": key, "debs": deb_meta}
        idx_path = deb_dir / f"index-{key}.json"
        idx_path.write_text(json.dumps(idx, indent=2))
        if subprocess.run([*aws, "cp", str(idx_path),
                           f"s3://{bucket}/{key}/index.json"], env=env).returncode != 0:
            rc_final = 1
        else:
            print(f"$ aws cp index.json s3://{bucket}/{key}/index.json",
                  file=sys.stderr)
        # ── The per-machine MANIFEST + CONFIG (executor.json + config/<fc>.json).
        # colony no longer reads these from a local $THEIA_WORKSPACE — it pulls
        # <key>/manifest/<machine>/ from S3 (fetch-manifest-s3.yml). Ship the whole
        # serialized tree under the runtime key so a fresh board is self-serving
        # from S3: `theia manifest <target>` wrote it to dist/manifest/ (cmd_dist
        # ran it), so sync its gated upload copy (man_up, built above). `aws s3
        # sync` uploads machines.json + <machine>/{machine,execution,executor,
        # application}.json + config/.
        if key in man_tgzs:
            if subprocess.run([*aws, "sync", str(man_up),
                               f"s3://{bucket}/{key}/manifest",
                               # belt + braces: the copy has none of these already.
                               "--exclude", "*.deb", "--exclude", "BUILD.bazel",
                               "--exclude", "*/certs/*", "--exclude", "*.key"],
                              env=env).returncode != 0:
                rc_final = 1
            else:
                print(f"$ aws sync {man_up} → s3://{bucket}/{key}/manifest/",
                      file=sys.stderr)
            man_tgz = man_tgzs[key]
            if subprocess.run([*aws, "cp", str(man_tgz),
                               f"s3://{bucket}/{key}/manifest.tar.gz"],
                              env=env).returncode != 0:
                rc_final = 1
            else:
                print(f"$ aws cp manifest.tar.gz → s3://{bucket}/{key}/manifest.tar.gz",
                      file=sys.stderr)
        else:
            print(f"theia release: no manifest at {man_dir} to ship — colony's "
                  "S3-pull will have nothing to seed.", file=sys.stderr)
    if pushed:
        print(f"theia release: pushed {len(pushed)} runtime .deb(s) + index "
              f"+ manifest → s3://{bucket}/", file=sys.stderr)
    return rc_final


def cmd_release(args: list[str]) -> int:
    """Push the runtime plane to S3 — MANIFEST-DRIVEN, a <target> is REQUIRED.

      theia release <target> [--s3 URL]

    Builds the runtime debs via `theia dist <target>` (associating a runtime
    manifest with the theia-runtime/theia-services Deb set) and pushes them to the
    S3 runtime plane (s3://theia-runtime/<ver>-<abi>/). The S3-push counterpart to
    the build-only `theia dist`, symmetric with `theia release-swp` (the app/SWP
    plane). See _release_runtime_plane.

    To BUILD the local dev .deb set (framework/runtime/services/rf) — no S3, no
    target — use `theia build-debs`. That used to be `theia release` with no
    target; it was split out so this verb means exactly one thing (S3 push).

    NO-KEYS GATE: the debs, the manifest upload copy (never certs/ or *.key) and
    manifest.tar.gz are scanned by tools/no_keys_gate.py BEFORE any upload; a
    finding fails the release and nothing is pushed. `--allow-dev-certs` tolerates
    the dev cert set for a LOCAL build only (refused with --s3).

    NOTE: patch-versioning is an APP-PLANE concern and lives on `release-swp`. The
    RUNTIME plane is FIXED per install — rolling it means a re-provision (colony/
    base plane), never a free version swap."""
    if "-h" in args or "--help" in args:
        print(cmd_release.__doc__, file=sys.stderr)
        return 0

    # A bare positional is the target — but SKIP option VALUES (`--arch host` has
    # "host" as the value, not a target). Track tokens consumed by a value-opt.
    _VALUE_OPTS = {"--arch", "--attr", "--distro", "--version", "--s3", "--bucket"}
    _skip = set()
    for i, a in enumerate(args):
        if a in _VALUE_OPTS and i + 1 < len(args):
            _skip.add(i + 1)
    target = next((a for i, a in enumerate(args)
                   if not a.startswith("-") and i not in _skip), None)
    if target is None:
        print("theia release: needs a <target> (builds the runtime plane + pushes "
              "to S3).\n  To build the local dev .deb set, use `theia build-debs`.",
              file=sys.stderr)
        return 2
    return _release_runtime_plane(target, args)


def cmd_build_debs(args: list[str]) -> int:
    """Build the local dev .deb set — the installable ROS2-style Theia packages.

      theia build-debs [--arch host,rpi4] [--distro ubuntu24] [--rpm]
                       [--runtime] [--python-only]

    NO S3, NO target — the local build (was `theia release` with no target; split
    out so `release` unambiguously means the S3 runtime-plane push). Produces one
    .deb per package under dist/debian/:
      theia-framework  artheia + deps + rules → .deb (/opt/theia, setup.sh)
      theia-runtime    runtime sources + supervisor + tombstone + tdb + protos
      theia-services   com/per/sm/ucm/log/shwa binaries + services protos
      theia-rf         rf_theia harness wheel (minus scenarios/_selftest)
      (theia-tools — supervisor-GUI + rtdb — when its CMake build is wired)

    Each bazel package emits a .deb (dist/debian/) — the default + primary, since
    Theia is always deployed on Debian-derived platforms. Options:
      --arch host,rpi4   build several platforms (default: host); wheels are
                         arch-independent (built once).
      --distro ubuntu24  on a 24.04 box — the theia-services deb Depends then name
                         noble's soname'd grpc/protobuf (libgrpc++1.51t64 / …).
      --rpm              ALSO emit the machine .rpm's (AGL / Yocto images) under
                         dist/rpm/ (needs rpmbuild: apt-get install rpm).
      --runtime          ONLY the two on-device debs (theia-runtime +
                         theia-services), skipping framework + rf + -dev.
      --python-only      skip the C++/bazel set (just framework + rf wheels).
      --allow-dev-certs  tolerate the dev cert set in the no-keys gate (LOCAL).

    NO-KEYS GATE: every package written (debs, rpms, wheels) is scanned by
    tools/no_keys_gate.py; key material fails the build."""
    import shutil

    if "-h" in args or "--help" in args:
        print(cmd_build_debs.__doc__, file=sys.stderr)
        return 0

    archs = ["host"]
    # The build-distro ABI tag for the x86 services .deb Depends (com/per link
    # grpc++/libprotobuf shared). Default = the host's soname generation; pass
    # --distro ubuntu24 on a 24.04 box. Threads to --define distro=<tag> so
    # //packaging/theia:theia-services_deb selects the matching dep names.
    distro = None
    for i, a in enumerate(args):
        if a == "--arch" and i + 1 < len(args):
            archs = [x.strip() for x in args[i + 1].split(",") if x.strip()]
        if a == "--distro" and i + 1 < len(args):
            distro = args[i + 1].strip()
    for a in archs:
        if a not in _RELEASE_ARCH:
            print(f"theia build-debs: unknown arch '{a}' "
                  f"(known: {', '.join(_RELEASE_ARCH)})", file=sys.stderr)
            return 2

    deb_dir = WORKSPACE / _DIST_DEBIAN
    rpm_dir = WORKSPACE / _DIST_RPM
    deb_dir.mkdir(parents=True, exist_ok=True)

    python_only = "--python-only" in args
    # --runtime: build ONLY the on-device runtime+services .debs (theia-runtime +
    # theia-services), skipping the framework + rf wheels AND the -dev packages.
    # The fast path for cutting a runtime bugfix / dev rc straight to the S3 runtime
    # plane (seed-official.sh) WITHOUT a full GitHub release — the fleet provisions
    # from theia-runtime/<ver>, so only those two debs matter. Pairs with --distro.
    runtime_only = "--runtime" in args
    # .deb is the default + primary. --rpm ALSO emits the machine .rpm's for AGL /
    # Yocto images under dist/rpm/.
    want_rpm = "--rpm" in args

    fw_out = deb_dir / "theia-framework"
    rf_out = deb_dir / "theia-rf"
    if not runtime_only:
        # ── Step 1: framework — artheia + deps + rules → a real .deb (/opt/theia,
        #    ROS2-style setup.sh). Arch-independent (Architecture: all). ──────
        fw_out.mkdir(parents=True, exist_ok=True)
        if (rc := _build_framework_deb(fw_out)) != 0:
            print("theia build-debs: framework .deb build failed.", file=sys.stderr)
            return rc

        # ── Step 4 (python part): rf harness wheel (minus _selftest, per its
        #    pyproject find.exclude). Arch-independent. ──────────────────────────
        rf_out.mkdir(parents=True, exist_ok=True)
        if (rc := _run([sys.executable, "-m", "pip", "wheel",
                        str(WORKSPACE / "rf-theia"), "--no-deps",
                        "-w", str(rf_out)])) != 0:
            print("theia build-debs: rf wheel build failed.", file=sys.stderr)
            return rc

        if python_only:
            if not _keys_gate("theia build-debs",
                              sorted(fw_out.glob("*.deb")) + sorted(rf_out.glob("*.whl")),
                              allow_dev_certs=_ALLOW_DEV_CERTS in args):
                return 1
            print(f"theia build-debs: python wheels → {fw_out}, {rf_out}",
                  file=sys.stderr)
            return 0

    # ── Steps 2+3: runtime + services .deb (+ .rpm with --rpm) via bazel. ─────
    distro_def = [f"--define=distro={distro}"] if distro else []
    # --runtime narrows to the two on-device debs (drop the -dev / dev-tooling pkgs).
    _RUNTIME_DEBS = {"//packaging/theia:theia-runtime_deb",
                     "//packaging/theia:theia-services_deb"}
    for arch in archs:
        platform = _RELEASE_ARCH[arch]
        deb_targets = [d for d, _ in _RELEASE_BAZEL_PKGS
                       if (not runtime_only) or d in _RUNTIME_DEBS]
        # .deb (default — per arch, emits *_amd64.deb / *_arm64.deb).
        if (rc := _run(["bazel", "build", *deb_targets,
                        f"--platforms={platform}", *distro_def])) != 0:
            return rc
        # .rpm (AGL / Yocto images) — only with --rpm.
        if want_rpm:
            rpm_targets = [r for _, r in _RELEASE_BAZEL_PKGS if r]
            if (rc := _run(["bazel", "build", *rpm_targets,
                            f"--platforms={platform}", *distro_def])) != 0:
                return rc

    # ── Step 4 (collect): copy bazel-bin outputs into dist/. ─────────────────
    # --runtime narrows the collected set to the two on-device packages so a stale
    # framework/dev .deb lingering in bazel-bin from a prior full release isn't
    # swept into the runtime bundle. bazel outputs are read-only (r-xr-xr-x), so
    # unlink any existing dest before copying (copy2 onto a read-only file fails).
    bin_root = WORKSPACE / "bazel-bin" / "packaging" / "theia"
    _runtime_pkgs = {"theia-runtime", "theia-services"}
    n_deb = n_rpm = 0
    for f in bin_root.glob("*.deb"):
        pkg = f.name.split("_")[0]          # theia-runtime_0.1.0_amd64.deb → theia-runtime
        if runtime_only and pkg not in _runtime_pkgs:
            continue
        dst = deb_dir / pkg
        dst.mkdir(parents=True, exist_ok=True)
        dst_f = dst / f.name
        if dst_f.exists():
            dst_f.unlink()
        shutil.copy2(f, dst_f)
        # The on-device services deb carries its own per-role config defaults at
        # /opt/theia/config/<role>/ — inject them here too (the bazel pkg_deb is
        # config-free; serialize-manifest runs at release time). Same as the
        # `theia dist` path (_dist_runtime); done here so the full `theia release`
        # deb set is self-sufficient.
        if pkg == "theia-services":
            if (rc := _inject_services_config(dst_f)) != 0:
                return rc
        n_deb += 1
    if want_rpm:
        rpm_dir.mkdir(parents=True, exist_ok=True)
        for f in bin_root.glob("*.rpm"):
            # theia-services-0.3.2-1.x86_64.rpm → theia-services
            pkg = f.name.rsplit("-", 2)[0]
            dst = rpm_dir / pkg
            dst.mkdir(parents=True, exist_ok=True)
            dst_f = dst / f.name
            if dst_f.exists():
                dst_f.unlink()
            shutil.copy2(f, dst_f)
            n_rpm += 1

    # NO-KEYS GATE over everything this verb wrote (debs, rpms, wheels).
    _built = [f for d in (deb_dir, rpm_dir) if d.is_dir()
              for f in sorted(d.glob("*/*")) if f.suffix in (".deb", ".rpm", ".whl")]
    if not _keys_gate("theia build-debs", _built,
                      allow_dev_certs=_ALLOW_DEV_CERTS in args):
        return 1
    msg = f"theia build-debs: {n_deb} .deb → {deb_dir}/"
    if want_rpm:
        msg += f", {n_rpm} .rpm → {rpm_dir}/"
    print(f"{msg} (+ framework & rf wheels); arch={','.join(archs)}",
          file=sys.stderr)
    return 0


def _semver_parts(ver: str) -> "tuple[int, int, int]":
    """<ver>[-<abi>] → (major, minor, patch), abi stripped, short forms padded
    (1 → (1,0,0), 1.2 → (1,2,0)). Non-numeric component raises ValueError."""
    core = (ver or "0.0.0").split("-", 1)[0]
    parts = core.split(".")
    while len(parts) < 3:
        parts.append("0")
    return (int(parts[0]), int(parts[1]), int(parts[2]))


def _bump_patch(ver: str) -> str:
    """major.minor.PATCH → major.minor.(PATCH+1). A bare/short semver is padded
    (1 → 1.0.1, 1.0 → 1.0.1). Non-numeric PATCH raises (caller reports)."""
    major, minor, patch = _semver_parts(ver)
    return f"{major}.{minor}.{patch + 1}"


def _bump_minor(ver: str) -> str:
    """major.MINOR.patch → major.(MINOR+1).0 — the config-MIGRATION step (a
    minor bump within one runtime major). Non-numeric raises (caller reports)."""
    major, minor, _patch = _semver_parts(ver)
    return f"{major}.{minor + 1}.0"


def _s3_latest_swp_version(s3_url: str, fleet: str, app: str) -> "str | None":
    """The highest published SWP semver for <app> on the package plane, ABI
    stripped (versions are stored as <ver>-<abi>). Reads
    s3://theia-swp/user-software/<fleet>/<app>/ with the aws cli. None if the aws
    cli is missing or the app has no releases yet. Used by `release-swp --patch` to
    know what to increment."""
    import os
    import subprocess
    if not shutil.which("aws"):
        return None
    bucket = os.environ.get("THEIA_SWP_BUCKET", "theia-swp")
    env = {**os.environ,
           "AWS_ACCESS_KEY_ID": os.environ.get("MINIO_USER", "theia"),
           "AWS_SECRET_ACCESS_KEY": os.environ.get("MINIO_PASSWORD", "theiaminio"),
           "AWS_DEFAULT_REGION": "us-east-1"}
    prefix = f"user-software/{fleet}/{app}/"
    # `s3 ls <prefix>` lists the version dirs as `PRE <ver>-<abi>/` lines.
    r = subprocess.run(["aws", "--endpoint-url", s3_url, "s3", "ls",
                        f"s3://{bucket}/{prefix}"],
                       env=env, capture_output=True, text=True)
    if r.returncode != 0:
        return None

    def _semver_key(v: str) -> tuple:
        # <ver>-<abi> → sort key on the numeric semver only (abi is a build flavour
        # of the SAME version, so it must not perturb the ordering).
        core = v.split("-", 1)[0]
        try:
            return tuple(int(x) for x in core.split("."))
        except ValueError:
            return (0,)

    versions = []
    for line in r.stdout.splitlines():
        line = line.strip()
        if line.startswith("PRE ") and line.endswith("/"):
            versions.append(line[4:-1])          # strip "PRE " and trailing "/"
    if not versions:
        return None
    # highest semver; strip the -abi suffix — the patch bump is on the semver, and
    # the abi is re-derived from --arch by cmd_release_swp.
    latest = max(versions, key=_semver_key)
    return latest.split("-", 1)[0]


def _build_swp_deb(stage: Path, swp_name: str, app_ver: str, deb_arch: str,
                   ver_key: str, out_dir: Path) -> "Path | None":
    """Wrap a staged SWP payload as a HOST-LOCAL release deb.

    Same {bin,config,version.txt,…} payload as the .mender, but packaged so a
    plain `dpkg -i` unpacks it to /opt/theia/releases/<swp_name>-<ver_key>/ — a
    versioned, on-host, intermediary release for regression A/B testing on a dev
    box (NOT a Mender/OTA path). The release becomes flip-able: `theia
    release-flip <swp_name>-<ver_key>` re-aims current → it. See `release-list`.

    Package: theia-swp-<swp_name>_<app_ver>_<deb_arch>.deb, Depends theia-runtime
    (the release forks the installed services/supervisor baseline via current).
    Returns the .deb path, or None on failure (dpkg-deb absent)."""
    import subprocess
    if not shutil.which("dpkg-deb"):
        print("theia release-swp: dpkg-deb not found — cannot build --deb "
              "(install dpkg-dev).", file=sys.stderr)
        return None
    rel_id = f"{swp_name}-{ver_key}"                 # the releases/<id> dir name
    pkg = f"theia-swp-{swp_name}"
    work = out_dir / f"{pkg}_{app_ver}_{deb_arch}"
    if work.exists():
        shutil.rmtree(work)
    # data: the payload under /opt/theia/releases/<rel_id>/ (the flip target).
    data_root = work / "opt" / "theia" / "releases" / rel_id
    data_root.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(stage, data_root)
    # control — Depends theia-runtime so the services/supervisor baseline the
    # release forks (current/bin) is present; no postinst (a plain overlay dir).
    ctrl = work / "DEBIAN"
    ctrl.mkdir(parents=True, exist_ok=True)
    (ctrl / "control").write_text(
        f"Package: {pkg}\n"
        f"Version: {app_ver}\n"
        f"Architecture: {deb_arch}\n"
        "Maintainer: Theia <theia@perotheia>\n"
        "Depends: theia-runtime\n"
        "Section: misc\n"
        "Priority: optional\n"
        f"Description: Theia host-local SWP release {rel_id} (dev A/B; flip by "
        "`theia release-flip`)\n")
    deb = out_dir / f"{pkg}_{app_ver}_{deb_arch}.deb"
    rc = subprocess.run(["dpkg-deb", "--build", "--root-owner-group",
                         str(work), str(deb)]).returncode
    shutil.rmtree(work)
    if rc != 0:
        print("theia release-swp: dpkg-deb --build failed.", file=sys.stderr)
        return None
    print(f"theia release-swp: wrote {deb.relative_to(WORKSPACE)} → unpacks to "
          f"/opt/theia/releases/{rel_id}/ (dpkg -i; then `theia release-flip "
          f"{rel_id}`)", file=sys.stderr)
    return deb


# The same words are in ground-station tools/swp-publish.sh.
TOGETHER_SCRIPT = "#!/bin/sh\nexec /opt/theia/bin/theia-update hold\n"


def cmd_release_swp(args: list[str]) -> int:
    """Build + publish a USER-WS SOFTWARE PACKAGE (SWP) for day-2 Mender OTA.

    A Software Package (ARA/UCM term — see services/ucm: "binaries/libs/assets,
    via release directories") is the user's WHOLE deployable: every user-FC
    executable across ALL the SWP's compositions (one composition == one
    executable), bundled as ONE Mender overlay. It is NOT a single composition.

    The runtime/SWP dichotomy: `theia build-debs [--runtime]` ships the UNIVERSAL
    platform (supervisor + services) to the runtime plane (colony factory-installs
    it). `theia release-swp` ships ONLY the user's FCs — the day-2 delivery unit
    Mender installs as an OVERLAY into the running release (services + the
    supervisor are NEVER touched). The SWP build is target-arch — the arch is
    DEFINED BY THE FLEET's board hardware.

    Usage:
      theia release-swp <app> [opts]    (<app> = the user's apps/<app> package)
        <app>            the apps/<app> package (e.g. gateway, apps) — the SWP's
                         compositions live under it (//apps/<app>/<Composition>)
        --swp-version V  the SWP semver (default 0.1.0) — the install dir + Mender
                         artifact name (keyed <app>-<V>-<abi>)
        --patch          AUTO-BUMP the PATCH of the app's latest published SWP
                         (1.0.0 → 1.0.1) instead of taking --swp-version. The app
                         plane is exchanged FREELY on a FIXED runtime — a PATCH is a
                         no-interface-change swap (no .art change, no migration), the
                         exact artifact a GS Rollout advances a group onto. Needs
                         --s3 to discover the latest (else --from); abi/role scoped
                         in the name = "partial per machine". Pairs with --to/--from.
        --from V         (with --patch) the base version to bump (default: the
                         highest published on S3 for this <app>/<fleet>, or 1.0.0).
        --to V           (with --patch) an explicit target version — skips the bump.
                         Crossing a MAJOR (X.0.0) is an INTERFACE / .art change: not
                         a free swap. It is REFUSED unless --migrate is also given.
        --migrate        acknowledge a MAJOR bump: an .art-level interface change.
                         Required to cross a major boundary (via --to or an explicit
                         X.0.0 --swp-version). It MAKES TWO THINGS MANDATORY:
                           • --requires-runtime <V> (the runtime pin) — refused if
                             empty (the GS gate can't protect an unpinned major app).
                           • a migration file — --migration <path>, else the
                             conventional apps/<app>/migrations/v<F>-to-v<T>.py; an
                             empty no-op stub is AUTO-CREATED if none exists (edit +
                             re-run). It ships as a package part (in the .mender +
                             synced to S3 <key>/migration/) and runs on-device during
                             ArtifactInstall, before the executor merge.
        --migration P    (with --migrate) the migration script to ship (default: the
                         conventional apps/<app>/migrations/v<F>-to-v<T>.py stub).
        --null           build a NULL-SOFTWARE SWP: the services baseline with NO
                         app FCs (drops applications_sup, no bin/). The day-2
                         resting release for two-plane OTA — `current →
                         releases/base-<ver>` is symmetric with a day-3 app SWP
                         flip. Publish it as the `base` app (e.g. release-swp base
                         --null --swp-version 0.1.0).
        --fleet F        the hardware-capability fleet / Mender device-group
                         (default theia-rig) — the S3 package-plane key + Mender
                         --device-type
        --arch A         board target (host | rpi4 | jetson; default host) — picks
                         the cross-build platform AND the abi key (rpi4=bookworm-
                         arm64, jetson=focal-arm64, host=amd64). The abi is baked
                         into the artifact-name + S3 dir so per-role Distribution
                         deploy resolves a machine to the matching-abi SWP build.
        --machine M      the manifest machine whose SWP slice to pack (default:
                         the app's host_machine from application.json)
        --s3 URL         publish to the package plane on this MinIO/S3 (e.g.
                         http://192.0.2.10:9000); omit to only build the .mender
        --mender-only    just write dist/apps/<app>/<app>-<V>.mender (no S3 push)
        --deb            build a HOST-LOCAL RELEASE deb instead of the .mender:
                         theia-swp-<app>_<V>_<arch>.deb unpacks (dpkg -i) to
                         /opt/theia/releases/<app>-<V>/{bin,config}. A dev-box
                         regression-A/B path — install several versions, then
                         `theia release-flip <app>-<V>` re-aims current by hand.
                         NOT an OTA/Mender path; no S3, no GS.
        --allow-dev-certs  carry the DEV cert set (dist/manifest/<m>/certs, keys
                         included) into a LOCAL dev bundle. Refused with --s3.
                         Default: the dev certs are NOT shipped (rigs serve mTLS
                         from the fleet PKI in /etc/theia/pki).
        --health P       ship the executable P as the SWP's commit-gate `health`
                         hook (default: apps/<app>/health if it exists). On the rig
                         it runs after the app processes are stable: as user theia,
                         cwd = the release, LD_LIBRARY_PATH = <release>/lib, killed
                         after hook_timeout_s (default 10); exit 0 = healthy, else
                         the commit fails and Mender rolls back. Its last stdout
                         line goes to the gate log.
        --together       one of several boards' packages: a board lays it only in an update that UCM
                         has open for it, and keeps it only when all boards run theirs
        --gate K=N[,K=N] the SWP's own commit-gate timings, K in wait_s (default
                         60, rig cap 300), stable_s (10, cap 60), hook_timeout_s
                         (10, cap 60) — e.g. --gate wait_s=180 for a node that
                         loads a model. Values above the cap are clamped on the rig.

    NO-KEYS GATE: the payload tarball, the .mender and the --deb are scanned by
    tools/no_keys_gate.py; a *.key, a private-key PEM, an O=Theia Dev certificate,
    a tskey- or an S3 secret anywhere in the payload (e.g. via --asset) FAILS the
    release, the artifacts are removed and nothing is published.

    Output (ABI-keyed — <V> below is <swp-version>-<abi> for cross-built boards):
      dist/apps/<app>/<app>-<V>.mender   the Mender artifact (theia-swp module)
      → S3 user-software/<fleet>/<app>/<V>/  (when --s3 given)

    The artifact payload (consumed by the on-device `theia-swp` update module):
      bin/<fc>          the SWP's FC executables (ALL compositions; the overlay)
      manifest/         machines.json + manifest/<machine>/{machine,executor,
                        application}.json (the release config)
      app.json          {name, artifact, abi, requires_runtime, health, [gate],
                        processes: [{name, exe}]} — the processes this SWP ADDS
                        (exe = the bin/ basename the supervisor execs); the
                        theia-swp commit gate checks each one runs from the new
                        release with a stable pid (G1)
      health            optional commit-gate hook (--health)
      version.txt       <app>-<V>  (the module's artifact-name gate)
      requires_runtime.txt
    """
    import json
    import shutil

    if "-h" in args or "--help" in args or not args:
        print(cmd_release_swp.__doc__, file=sys.stderr)
        return 0 if args else 2

    # The <app> is the first bare positional — but SKIP the values of value-taking
    # options (e.g. `--to 2.0.0` must not make "2.0.0" the app).
    _VALUE_OPTS = {"--swp-version", "--app-version", "--fleet", "--arch", "--machine",
                   "--s3", "--from", "--to", "--requires-runtime", "--migration",
                   "--from-schema", "--asset", "--env", "--sign-key",
                   "--health", "--gate"}
    _skip = {i + 1 for i, a in enumerate(args)
             if a in _VALUE_OPTS and i + 1 < len(args)}
    app = next((a for i, a in enumerate(args)
                if not a.startswith("-") and i not in _skip), None)
    if not app:
        print("theia release-swp: needs an <app> name (apps/<app>).",
              file=sys.stderr)
        return 2

    def _opt(name, default=None):
        for i, a in enumerate(args):
            if a == name and i + 1 < len(args):
                return args[i + 1]
        return default

    fleet = _opt("--fleet", "theia-rig")
    # --swp-version is canonical; --app-version kept as a back-compat alias.
    # VERSION MODEL (user, from the original design — no A/B partition):
    #   MAJOR  is LINKED TO THE RUNTIME (ABI / .art interface). A major bump is a
    #          RUNTIME swap → a FRESH deploy of the compatible SWP; config seeds
    #          from defaults, migration NEVER runs across a major.
    #   MINOR  is a CONFIG-shape change WITHIN one runtime major — the migratable
    #          step. `--migrate` ships the config transform; from/to must share a
    #          major (guarded below). The deploy sequences minors one at a time.
    #   PATCH  is a FREE swap on a fixed runtime + fixed config shape (no --migrate).
    is_migrate = "--migrate" in args
    # --null: build a NULL-SOFTWARE SWP — the services baseline with NO app FCs (an
    # empty/absent applications_sup), no bin/. The day-2 resting release in the
    # two-plane OTA model (docs/design/two-plane-ota.md): current → releases/base-<ver>
    # is symmetric with a day-3 app SWP, both current-flips. The app package still
    # provides the machine/executor slice; --null strips the app nodes from it.
    is_null = "--null" in args
    if "--patch" in args:
        s3_for_latest = _opt("--s3")
        explicit_to = _opt("--to")
        base = _opt("--from")
        if explicit_to:
            app_ver = explicit_to
        else:
            if not base:
                if s3_for_latest:
                    base = _s3_latest_swp_version(s3_for_latest, fleet, app)
                if not base:
                    base = "1.0.0"
                    print(f"theia release-swp --patch: no published SWP for {app!r} "
                          f"on {fleet!r} (or no --s3/aws) — starting from {base}.",
                          file=sys.stderr)
            try:
                app_ver = _bump_patch(base) if not is_migrate else _bump_minor(base)
            except ValueError:
                print(f"theia release-swp --patch: base version {base!r} has a "
                      "non-numeric component — pass --to <version> explicitly.",
                      file=sys.stderr)
                return 2
        print(f"theia release-swp: {app} {base or '?'} → v{app_ver} "
              f"({'explicit --to' if explicit_to else ('minor/migrate bump' if is_migrate else 'patch bump')})",
              file=sys.stderr)
    else:
        app_ver = _opt("--swp-version") or _opt("--app-version", "0.1.0")

    # MAJOR-BOUNDARY GUARD: config migration is a MINOR step; a --migrate whose
    # FROM/TO cross a major is a RUNTIME swap, not a migration — deploy the new
    # SWP FRESH (config seeds from defaults). Refuse it. (from = --from / the
    # --patch base; without a FROM we can't check, so the gate's schema-diff
    # below is the backstop.)
    if is_migrate:
        _from = (base if "--patch" in args else _opt("--from")) or ""
        if _from:
            try:
                if _semver_parts(_from)[0] != _semver_parts(app_ver)[0]:
                    print(f"theia release-swp --migrate: {_from} → {app_ver} "
                          "crosses a MAJOR boundary. Config migration is a MINOR "
                          "step within one runtime major; a major change is a "
                          "RUNTIME swap — deploy the compatible SWP FRESH (config "
                          "seeds from defaults), not a migration.", file=sys.stderr)
                    return 2
            except ValueError:
                pass
    # --arch is a BOARD TARGET (host | rpi4 | jetson), NOT a bare cpu — because the
    # app plane is ABI-keyed exactly like the runtime plane: rpi4=bookworm-arm64 and
    # jetson=focal-arm64 are different aarch64 ABIs (different sysroots, non-
    # interchangeable binaries). The Distribution model resolves a role → the app
    # build whose abi == the role's abi (see project-distribution-deploy-model), so
    # the abi MUST land in the artifact-name + S3 key, not be collapsed to aarch64.
    arch = _opt("--arch", "host")
    # The runtime release this app is built against. NO BACKWARD COMPAT — an app
    # depends on EXACTLY ONE runtime+services version (its ABI/proto/runtime are
    # pinned at build time). Recorded in app.json as `requires_runtime`; the GS
    # deploy gate refuses to install onto a device whose base_version differs.
    requires_runtime = _opt("--requires-runtime", "")
    s3_url = _opt("--s3")
    mender_only = "--mender-only" in args or not s3_url
    # --deb: ALSO wrap the staged payload as a host-local release deb (dpkg -i →
    # /opt/theia/releases/<name>-<ver>/, flip by hand with `theia release-flip`).
    # A dev-box regression-A/B path — NOT Mender/OTA. Implies no S3 requirement.
    want_deb = "--deb" in args
    # --allow-dev-certs: a LOCAL dev bundle may carry the dev cert set; never a
    # published SWP (the S3 package plane is read by every rig).
    allow_dev = _ALLOW_DEV_CERTS in args
    if _refuse_dev_certs_with_s3("theia release-swp", args, s3_url):
        return 2

    # ── MAJOR (.art interface change): FORCE the runtime pin + a migration part. ──
    # A major SWP is not a free swap; it depends on a specific runtime and needs a
    # migration script to move the on-device config/state across the interface
    # break. Both are MANDATORY on --migrate (the migration may be a no-op stub, but
    # it must EXIST — an explicit, reviewable, shippable artifact).
    migration_src: "Path | None" = None
    if is_migrate:
        # (b) FORCE requires_runtime. A major app pins EXACTLY ONE runtime; refuse to
        # ship a major with an empty pin (the GS gate can't protect an unpinned app).
        if not requires_runtime:
            print("theia release-swp --migrate: a MAJOR bump MUST pin a runtime — "
                  "pass --requires-runtime <runtime-version> (the base this app's "
                  "interface is built against). No backward compat.", file=sys.stderr)
            return 2
        # (a) require a migration file — even empty. Explicit --migration <path>, else
        # the conventional migrations/<from>-to-<to>.py; auto-CREATE an empty stub
        # (a reviewable no-op) if neither exists, so a migration ALWAYS ships.
        mig_opt = _opt("--migration")
        if mig_opt:
            migration_src = Path(mig_opt)
            if not migration_src.is_file():
                print(f"theia release-swp --migrate: --migration {mig_opt} not found.",
                      file=sys.stderr)
                return 2
        else:
            from_ver = (base if "--patch" in args else _opt("--from")) or "0"
            frm = _semver_parts(from_ver)[0] if from_ver != "0" else 0
            to = _semver_parts(app_ver)[0]
            mig_dir = WORKSPACE / "apps" / app / "migrations"
            migration_src = mig_dir / f"v{frm}-to-v{to}.py"
            if not migration_src.is_file():
                mig_dir.mkdir(parents=True, exist_ok=True)
                migration_src.write_text(
                    f'"""Migration {app} v{frm} → v{to} (MAJOR / .art interface '
                    f'change).\n\nRuns on-device during ArtifactInstall of the '
                    f'{app}-{app_ver} SWP, BEFORE the executor merge, to move config/'
                    f'\nstate across the interface break. Edit me — this is a no-op '
                    f'stub.\n\nInvoked:  python3 v{frm}-to-v{to}.py <THEIA_ROOT>\n"""\n'
                    "import sys\n\n\n"
                    "def migrate(theia_root: str) -> None:\n"
                    "    # TODO: migrate config/state for the new interface. No-op by "
                    "default.\n    pass\n\n\n"
                    'if __name__ == "__main__":\n'
                    "    migrate(sys.argv[1] if len(sys.argv) > 1 else \"/opt/theia\")\n")
                print(f"theia release-swp --migrate: created empty migration stub "
                      f"{migration_src} — EDIT it, then re-run.", file=sys.stderr)
            else:
                print(f"theia release-swp --migrate: using migration {migration_src}",
                      file=sys.stderr)
    tgt = _target(arch)
    if not tgt:
        print(f"theia release-swp: no board target for arch '{arch}' "
              f"(want one of {sorted(_TARGETS)}).", file=sys.stderr)
        return 2
    platform = _platform_label(arch)
    # The ABI suffix this app build is keyed by (bookworm-arm64 / focal-arm64; ""
    # for host/amd64). It tags the artifact-name + S3 version dir so per-role deploy
    # picks the right binary for a machine of that abi.
    abi = tgt["abi_key"]
    # The version key the artifact + S3 dir are stamped with — <ver>-<abi> when the
    # board has an abi (the cross-built rigs), bare <ver> for host.
    ver_key = f"{app_ver}-{abi}" if abi else app_ver

    # ── Resolve the app's process set + host machine from the manifest. The app's
    #    application.json (emitted by `theia manifest`) names the app + its FCs. ──
    mdir = WORKSPACE / _MANIFEST_DIR
    if _refuse_test_only("release-swp", mdir):
        return 1
    machine = _opt("--machine")
    app_procs: list[str] = []
    if not machine or not app_procs:
        # scan every machine's application.json for an application named <app>.
        for aj in sorted(mdir.glob("*/application.json")):
            apps = json.loads(aj.read_text()).get("applications", [])
            for a in apps:
                if a.get("name") == app:
                    machine = machine or aj.parent.name
                    app_procs = a.get("processes", [])
                    break
            if app_procs:
                break
    if is_null and not machine:
        # A null SWP has no application to find its machine by: the only one, or --machine.
        machines = sorted(p.parent.name for p in mdir.glob("*/executor.json"))
        if len(machines) != 1:
            print(f"theia release-swp --null: --machine is needed, one of: "
                  f"{', '.join(machines) or 'none (run `theia manifest` first)'}", file=sys.stderr)
            return 1
        machine = machines[0]
    if not app_procs and not is_null:
        print(f"theia release-swp: no application '{app}' in any "
              f"{mdir}/*/application.json — run `theia manifest` on the app rig "
              "first.", file=sys.stderr)
        return 1
    print(f"theia release-swp: {app} v{app_ver} abi={abi or 'host'} fleet={fleet} "
          f"arch={arch} machine={machine} procs={app_procs}", file=sys.stderr)

    # ── Config-migration gate + schema publish (OTA config migration). ─────────
    # EVERY release stages its gen-schema output (schema.json) in the artifact +
    # S3 dir, so the NEXT release has authoritative FROM digests. A --migrate
    # release fetches the FROM version's schema.json (S3, or --from-schema
    # <path>), diffs shape digests per config_type, and REFUSES to ship if any
    # changed config lacks a REVIEWED transform in apps/<app>/migrations/
    # (scaffold with `artheia gen-migration`). The matched steps cross-build as
    # per-dlopen plugin .so's below and ship in the migration/ part. See
    # docs/tasks/TODO/ota-config-migration.md.
    new_schema = _gen_swp_schema(app)
    config_steps: "list[dict]" = []
    if is_migrate:
        from_ver_g = (base if "--patch" in args else _opt("--from")) or ""
        old_schema = _resolve_from_schema(
            _opt("--from-schema"), s3_url, fleet, app, from_ver_g, abi)
        if old_schema is None:
            print("theia release-swp --migrate: cannot resolve the FROM "
                  "version's schema.json (no --from-schema, and the S3 package "
                  "plane has none for "
                  f"{app}/{from_ver_g or '?'}) — the config-migration gate "
                  "needs it. Older releases published no schema: pass "
                  "--from-schema <gen-schema output of the OLD tree>.",
                  file=sys.stderr)
            return 2
        if new_schema is None:
            print("theia release-swp --migrate: gen-schema produced no schema "
                  "for the current tree — cannot gate.", file=sys.stderr)
            return 2
        config_steps, gate_errs = _config_migration_gate(
            app, old_schema, new_schema)
        if gate_errs:
            print("theia release-swp --migrate: CONFIG-MIGRATION GATE refused "
                  "the release:", file=sys.stderr)
            for e in gate_errs:
                print(f"  - {e}", file=sys.stderr)
            print(f"  scaffold/refresh transforms with:\n"
                  f"    artheia gen-migration --from {old_schema} "
                  f"--to {new_schema} --out apps/{app}/migrations/\n"
                  f"  then RESOLVE every _review note and re-run.",
                  file=sys.stderr)
            return 2
        if config_steps:
            print(f"theia release-swp: config-migration gate OK — "
                  f"{len(config_steps)} transform(s) to ship: "
                  + ", ".join(st['config_type'] for st in config_steps),
                  file=sys.stderr)
        else:
            print("theia release-swp: config-migration gate OK — no config "
                  "shape changed (code-only major).", file=sys.stderr)

    # ── Resolve each process's bazel package prefix. A Software Package is the
    #    user's WHOLE multi-composition deliverable: an SWP spans as many
    #    compositions as it has process groups (a composition == ONE executable;
    #    the demo's Demo3WayP1..P4 are FOUR compositions in the one `apps` SWP).
    #    The canonical layout is //apps/<app>/<Composition>/main:<proc>; the
    #    executor records the "<app>/<Composition>" subtree in each process's
    #    `modules`. We build EACH proc under its own composition and stage every
    #    executable into one overlay bin/ — NOT one prefix for all (the old single-
    #    composition assumption that wrongly rejected real multi-process SWPs). ───
    ej0 = (mdir / machine / "executor.json") if machine else None
    proc_pkg: dict[str, str] = {}        # proc -> bazel PACKAGE PATH (apps/<Comp>)
    if ej0 and ej0.is_file():
        proc_pkg = _swp_proc_prefixes(json.loads(ej0.read_text()), app_procs)
    # Any proc the executor didn't pin to a composition package falls back to the
    # flat apps/<app> (legacy single-composition layout).
    for p in app_procs:
        proc_pkg.setdefault(p, f"apps/{app}")

    # ── Build every proc's FC binary (target-arch). Each composition's `main`
    #    package holds ONE cc_binary named after the cluster — gen-fc names it
    #    `<app>` (e.g. //apps/Demo3WayP1/main:apps). The bazel target name is the
    #    cluster, NOT the proc; start_cmd renames the output to bin/<proc>. ────────
    cluster = app                        # gen-fc's cc_binary name == the app/cluster
    fc_targets = sorted({f"//{proc_pkg[p]}/main:{cluster}" for p in app_procs})
    # Non-default cross targets (orin) need their theia_target define so the
    # sysroot/codegen selects fire (rpi4 rides the .bazelrc default define).
    _swp_tgt_define = ([f"--define=theia_target={arch}"]
                       if arch in _TARGETS and arch != "host" else [])
    if (rc := _run(["bazel", "build", *fc_targets,
                    f"--platforms={platform}", *_swp_tgt_define])) != 0:
        print("theia release-swp: SWP FC build failed.", file=sys.stderr)
        return rc

    # ── Cross-build the config-migration plugins (same --platforms as the FCs).
    #    gen-transform regenerates each <node>_vF_to_vT.cc from its reviewed
    #    transform.json (deterministic; the _custom.cc sidecar is write-once),
    #    then bazel builds the managed migration_plugin() targets. ──────────────
    plugin_sos: "dict[str, Path]" = {}          # plugin file name -> built path
    if config_steps:
        mig_dir = WORKSPACE / "apps" / app / "migrations"
        build_f = mig_dir / "BUILD.bazel"
        if not build_f.is_file():
            print(f"theia release-swp --migrate: {build_f} missing — "
                  f"`artheia gen-migration` scaffolds it (managed plugin "
                  f"entries + the :pb_hdr/:pb_c preamble).", file=sys.stderr)
            return 2
        assert new_schema is not None
        for st in config_steps:
            tj = mig_dir / st["transform"]
            cc = tj.with_suffix(".cc")
            if (rc := _run(["artheia", "gen-transform", str(tj),
                            "--out", str(cc),
                            "--schema", str(new_schema)])) != 0:
                print(f"theia release-swp: gen-transform {tj.name} failed.",
                      file=sys.stderr)
                return rc
        so_targets = sorted({f"//apps/{app}/migrations:libper_migrate_"
                             f"{st['node']}.so" for st in config_steps})
        if (rc := _run(["bazel", "build", *so_targets,
                        f"--platforms={platform}", *_swp_tgt_define])) != 0:
            print("theia release-swp: migration-plugin build failed.",
                  file=sys.stderr)
            return rc
        for st in config_steps:
            so = (WORKSPACE / "bazel-bin" / "apps" / app / "migrations" /
                  f"libper_migrate_{st['node']}.so")
            if not so.is_file():
                print(f"theia release-swp: built plugin missing at {so}.",
                      file=sys.stderr)
                return 1
            plugin_sos[st["plugin"]] = so

    # ── Stage the SWP overlay tree: bin/<fc> (ALL compositions) + swp.json +
    #    version.txt. The bazel output is named <cluster>; stage it as bin/<proc>
    #    (the executor's start_cmd points at bin/<proc>). ─────────────────────────
    out_dir = WORKSPACE / "dist" / "apps" / app
    out_dir.mkdir(parents=True, exist_ok=True)
    stage = out_dir / "_stage"
    if stage.exists():
        shutil.rmtree(stage)
    (stage / "bin").mkdir(parents=True)
    if is_null:
        # null software: no app binaries. The module assembles the release's bin
        # from the current runtime release; the base SWP carries only the (stripped)
        # executor + metadata.
        print("theia release-swp: --null — no app FCs (services-baseline SWP)",
              file=sys.stderr)
    else:
        for p in app_procs:
            src = WORKSPACE / "bazel-bin" / Path(proc_pkg[p]) / "main" / cluster
            if not src.is_file():
                print(f"theia release-swp: built binary missing: {src}",
                      file=sys.stderr)
                return 1
            dst = stage / "bin" / p
            shutil.copy2(src, dst)
            dst.chmod(0o755)

    # --asset <src>:<destdir> — stage extra support files into the app tree (e.g.
    # the gateway's PSP plugin: libpsp.so:psp → stage/psp/libpsp.so). On the
    # board the folder lies in the release, beside bin/ and lib/.
    for i, a in enumerate(args):
        if i == 0 or args[i - 1] != "--asset":
            continue
        if ":" not in a:
            print(f"theia release-swp: bad --asset '{a}' (want <src>:<destdir>).",
                  file=sys.stderr)
            return 2
        asrc, adest = a.rsplit(":", 1)
        asrc_p = Path(asrc)
        if not asrc_p.exists():
            print(f"theia release-swp: --asset source missing: {asrc_p}",
                  file=sys.stderr)
            return 1
        adest_dir = stage / adest
        adest_dir.mkdir(parents=True, exist_ok=True)
        if asrc_p.is_dir():
            shutil.copytree(asrc_p, adest_dir / asrc_p.name, dirs_exist_ok=True)
        else:
            shutil.copy2(asrc_p, adest_dir / asrc_p.name)
        print(f"theia release-swp: staged asset {asrc_p} → {adest}/", file=sys.stderr)

    # The executor subtree for just this SWP (the supervisor merges it under its
    # tree on install). Pull the SWP's slice from the machine's executor.json.
    exec_subtree = None
    ej = (mdir / machine / "executor.json") if machine else None
    if ej and ej.is_file():
        full = json.loads(ej.read_text())
        exec_subtree = _extract_swp_subtree(full, app, app_procs)
        # --env <proc>:<K>=<V> bakes per-process env into the shipped subtree (the
        # supervisor exports it to the child). The fleet's deploy knobs an FC reads
        # from the environment — e.g. gateway THEIA_GW_CAPTURE_IFACE=eth0 (the rig
        # NIC) / THEIA_GW_PSP_ROOT — that differ from the build-host defaults.
        env_specs = [a for i, a in enumerate(args)
                     if i > 0 and args[i - 1] == "--env"]
        if env_specs and exec_subtree:
            by_proc: dict = {}
            for spec in env_specs:
                if ":" not in spec or "=" not in spec.split(":", 1)[1]:
                    print(f"theia release-swp: bad --env '{spec}' "
                          "(want <proc>:<KEY>=<VAL>).", file=sys.stderr)
                    return 2
                proc, kv = spec.split(":", 1)
                k, v = kv.split("=", 1)
                by_proc.setdefault(proc, {})[k] = v
            for node in exec_subtree.get("nodes", []):
                extra = by_proc.get(node.get("name"))
                if extra:
                    node.setdefault("env", {}).update(extra)
    # ── SWP arity + roles come from the SERIALIZED MANIFEST (machines.json) — the
    #    SINGLE source, NOT a synthetic swp.json (which only duplicates it). roles
    #    = the deployment machine list, arity = len(roles), `on` = the machines the
    #    SWP's processes run on (the overlay target). See project-software-package-swp.
    mjson_path = mdir / "machines.json"
    mjson: dict = {}
    if mjson_path.is_file():
        try:
            mjson = json.loads(mjson_path.read_text())
        except Exception:  # noqa: BLE001
            mjson = {}
    roles = mjson.get("roles") or mjson.get("machines", []) or []
    arity = mjson.get("arity") or (len(roles) or 1)
    swp_on = mjson.get("on") or roles
    # The SWP NAME = the RIG name from the manifest (single / split) — the
    # deployment identity, so two rigs of the SAME app build are DISTINCT named
    # SWPs (single-… / split-…) instead of both "apps". Falls back to the bazel
    # package arg when a rig name isn't present (legacy / unnamed rig).
    swp_name = mjson.get("rig") or mjson.get("app") or app
    # SHIP THE MANIFEST in the artifact (not swp.json): machines.json + the SWP's
    # per-machine slice (machine.json/executor.json) for the boards it runs on. The
    # on-device module + GS read arity/roles/abi straight from these.
    import shutil as _sh
    (stage / "manifest").mkdir(exist_ok=True)
    _sh.copy2(mjson_path, stage / "manifest" / "machines.json")
    for mname in swp_on:
        msrc = mdir / mname
        if msrc.is_dir():
            for fn in ("machine.json", "executor.json", "application.json"):
                if (msrc / fn).is_file():
                    (stage / "manifest" / mname).mkdir(parents=True, exist_ok=True)
                    dst_fn = stage / "manifest" / mname / fn
                    if is_null and fn == "executor.json":
                        # null software: drop applications_sup (the app nodes) →
                        # the SWP executor is the services baseline only.
                        _ex = json.loads((msrc / fn).read_text())

                        def _strip_apps(n):
                            if isinstance(n, dict):
                                for k in ("children", "workers", "nodes"):
                                    if n.get(k):
                                        n[k] = [c for c in n[k]
                                                if not (isinstance(c, dict)
                                                        and c.get("name") == "applications_sup")]
                                        for c in n[k]:
                                            _strip_apps(c)
                        _strip_apps(_ex)
                        dst_fn.write_text(json.dumps(_ex, indent=2))
                    else:
                        _sh.copy2(msrc / fn, dst_fn)
            # Dev mTLS certs (`theia manifest` stages them under dist/manifest/
            # <machine>/certs/, PRIVATE keys included) are NOT shipped: a deployed
            # rig serves mTLS from the fleet PKI (/etc/theia/pki, key generated on
            # the rig), and the theia-swp module no longer lays config/certs
            # (hardening H). Only a LOCAL dev bundle carries them, on request.
            csrc = msrc / "certs"
            if csrc.is_dir():
                if allow_dev:
                    cdst = stage / "manifest" / mname / "certs"
                    _sh.copytree(csrc, cdst, dirs_exist_ok=True)
                    print(f"theia release-swp: --allow-dev-certs: dev cert set of "
                          f"{mname} packed (LOCAL bundle — never publish)",
                          file=sys.stderr)
                else:
                    print(f"theia release-swp: not shipping {csrc.relative_to(WORKSPACE)} "
                          "(dev keys; rigs use the fleet PKI in /etc/theia/pki)",
                          file=sys.stderr)
    # The params stay behind: said, not refused (an app whose code has the same defaults loses nothing).
    left = [] if is_null else _unpacked_params(mdir, swp_on, app)
    if left:
        print("theia release-swp: WARNING: an SWP does not carry its processes' params "
              "(config/<process>.json). On the board the app runs on the defaults of its code, "
              "not on these:\n  " + "\n  ".join(left), file=sys.stderr)
    # LAZY-RESOURCE descriptor: collect the `model:` resources this SWP's FCs
    # declared (from each machine's execution.json — where serialize-manifest emits
    # processes[].resources[]) into stage/manifest/models.json. The on-device
    # theia-swp module reads it post-flip and runs `theia models pull` to fetch the
    # models from S3 (they are NOT baked into the deb — see _is_lazy_resource). No
    # model: resources → no descriptor (a code-only SWP).
    _models_desc = []
    for mname in swp_on:
        _ej = mdir / mname / "execution.json"
        if not _ej.is_file():
            continue
        for _p in json.loads(_ej.read_text()).get("processes", []):
            for _r in (_p.get("resources") or []):
                _src = (_r.get("src") or "").strip()
                if _is_lazy_resource(_src):
                    _models_desc.append({
                        "fc": _p.get("name"),
                        "ref": _src,              # model:<category>/<name>[@ver]
                        "dest": (_r.get("dest") or "").strip() or None,
                    })
    if _models_desc:
        # Stamp the model-plane ENDPOINT + bucket + fleet into the descriptor so
        # the device's pull knows WHERE to fetch — carried IN the SWP over Mender's
        # authenticated channel (no separate provisioning, no Mender-config change).
        # NON-SECRET only: the MinIO key/secret stay the plane default on the device
        # (MINIO_USER/PASSWORD), never travel in the artifact.
        _models_ep = s3_url or os.environ.get("THEIA_S3")
        if not _models_ep:
            print("theia release-swp: this SWP has model: resources, and the device "
                  "must be told where to fetch them: pass --s3 URL or set $THEIA_S3 "
                  "(an address the DEVICE reaches).", file=sys.stderr)
            return 1
        _models_s3 = {
            "endpoint": _models_ep,
            "bucket": os.environ.get("THEIA_MODELS_BUCKET", "theia-models"),
            "fleet": fleet,
        }
        (stage / "manifest").mkdir(exist_ok=True)
        (stage / "manifest" / "models.json").write_text(
            json.dumps({"s3": _models_s3, "models": _models_desc}, indent=2) + "\n")
        print(f"theia release-swp: {len(_models_desc)} lazy model(s) → "
              f"manifest/models.json (endpoint {_models_s3['endpoint']}, "
              f"pulled on device post-flip)", file=sys.stderr)
    # The Mender artifact-name == the Distribution swp_build identifier == what the
    # GS per-role deploy hands Mender. ABI-keyed so central (bookworm-arm64) and
    # compute (focal-arm64) of the SAME SWP version are distinct, non-colliding
    # artifacts (e.g. gateway-1.0-bookworm-arm64 vs gateway-1.0-focal-arm64).
    artifact_name = f"{swp_name}-{ver_key}"
    (stage / "version.txt").write_text(artifact_name + "\n")
    # requires_runtime.txt — the runtime version this SWP depends on, in the
    # PAYLOAD (not just the GS index) so the on-device theia-swp module can gate
    # its install: the SWP stays pending until the installed theia-runtime deb
    # satisfies it (major.minor match, patch-tolerant). Empty = no pin (a legacy
    # / unpinned SWP installs immediately, as before).
    (stage / "requires_runtime.txt").write_text((requires_runtime or "") + "\n")
    # app.json — the commit-gate contract with the on-device theia-swp module (G1):
    # the processes this SWP ADDS (name + the bin/ basename the supervisor execs,
    # from each node's start_cmd), the optional `health` hook and the optional
    # per-SWP gate timings. Written flat (no nested objects inside `processes` /
    # `gate`): the module parses it with sed, no JSON tool on the rig.
    gate_spec, gate_err = _parse_swp_gate(_opt("--gate"))
    if gate_err:
        print(f"theia release-swp: {gate_err}", file=sys.stderr)
        return 2
    health_src = Path(_opt("--health")) if _opt("--health") else (
        WORKSPACE / "apps" / app / "health")
    if _opt("--health") and not health_src.is_file():
        print(f"theia release-swp: --health {health_src} not found.", file=sys.stderr)
        return 1
    has_health = health_src.is_file()
    if has_health:
        _sh.copy2(health_src, stage / "health")
        (stage / "health").chmod(0o755)
        print(f"theia release-swp: packed commit-gate hook {health_src} → health",
              file=sys.stderr)
    swp_processes = [] if is_null else _swp_process_list(exec_subtree, app_procs)
    for _pr in swp_processes:
        for _v in _pr.values():
            if not _SWP_NAME_RE.match(_v):
                print(f"theia release-swp: process name/exe {_v!r} is not a safe "
                      "path component (the rig would refuse the SWP).",
                      file=sys.stderr)
                return 2
    app_json = {"name": swp_name, "artifact": artifact_name, "abi": abi,
                "requires_runtime": requires_runtime,
                "health": "health" if has_health else None}
    if gate_spec:
        app_json["gate"] = gate_spec
    if "--together" in args:
        app_json["together"] = True
    app_json["processes"] = swp_processes
    (stage / "app.json").write_text(json.dumps(app_json, indent=2) + "\n")
    print(f"theia release-swp: app.json declares {len(swp_processes)} process(es) "
          f"for the commit gate: {[p['name'] for p in swp_processes]}"
          + ("" if swp_processes else " (supervisor-only gate on the rig)"),
          file=sys.stderr)
    # (c) A MAJOR SWP ships its migration as a PACKAGE PART: stage/migration/<name>
    # goes into the tarball (→ on-device payload, run during ArtifactInstall) AND is
    # synced to S3 alongside the artifact (see _publish_swp_plane). The index records
    # the filename so GS/on-device know a migration must run.
    migration_name = ""
    if migration_src and migration_src.is_file():
        (stage / "migration").mkdir(exist_ok=True)
        migration_name = migration_src.name
        _sh.copy2(migration_src, stage / "migration" / migration_name)
        print(f"theia release-swp: packed migration {migration_name} into the SWP",
              file=sys.stderr)
    # (c2) schema.json — EVERY release publishes its config shapes so the NEXT
    # --migrate release has authoritative FROM digests (the gate's input).
    if new_schema is not None and Path(new_schema).is_file():
        _sh.copy2(new_schema, stage / "schema.json")
    # (c3) The CONFIG-migration part: the per-dlopen plugin .so's + their
    # reviewed transform.json's + migration.json (the step manifest). This is
    # DATA for the on-device executor — the migration runs in C++ in
    # theia-migrate (Snapshot + MigrateBulk from the laid release), NOT a python driver. The probe/artheia env does
    # NOT ship to rigs, so NO python runs on-device; theia-migrate reads exactly
    # these files from releases/<ver>/migration/.
    if config_steps:
        mdir_stage = stage / "migration"
        mdir_stage.mkdir(exist_ok=True)
        for st in config_steps:
            _sh.copy2(plugin_sos[st["plugin"]], mdir_stage / st["plugin"])
            _sh.copy2(WORKSPACE / "apps" / app / "migrations" / st["transform"],
                      mdir_stage / st["transform"])
        (mdir_stage / "migration.json").write_text(json.dumps(
            {"artifact": artifact_name,
             "steps": [{k: st[k] for k in
                        ("config_type", "from_digest", "to_digest",
                         "plugin", "transform")} for st in config_steps]},
            indent=2) + "\n")
        print(f"theia release-swp: packed config-migration part "
              f"({len(config_steps)} step(s) + plugins; theia-migrate executes)",
              file=sys.stderr)
    # The plane-index fields the GS catalog reads, all DERIVED from the manifest.
    swp_meta = {"abi": abi, "arity": arity, "roles": roles, "on": swp_on,
                "requires_runtime": requires_runtime,
                # (d) `major` on the index = "this SWP is runtime-PINNED and
                # carries a config migration" (the GS pins it + gates on
                # base_version). It's a --migrate MINOR bump, not a major
                # version — the name is the GS-side flag for the pinned case.
                "migration": migration_name, "major": bool(is_migrate),
                # (f) the commit-gate contract (app.json): what the rig checks.
                "processes": [p["name"] for p in swp_processes],
                "health_hook": has_health, "gate": gate_spec,
                # (e) the config transforms the SWP applies (GS catalog surface).
                "config_transforms": [
                    {k: st[k] for k in ("config_type", "from_digest", "to_digest")}
                    for st in config_steps]}

    # ── Pack the Mender artifact (theia-swp module). Reuse mender-artifact if
    #    present; else leave the staged tree + a tarball for the GW to pack. ─────
    mender_out = out_dir / f"{artifact_name}.mender"
    tarball = out_dir / f"{artifact_name}.tar.gz"
    import tarfile
    with tarfile.open(tarball, "w:gz") as tf:
        tf.add(stage, arcname=".")
    # NO-KEYS GATE on the payload as it ships (the tarball IS the .mender payload
    # and the source of the S3 manifest/ + migration/ syncs). Fail → removed.
    if not _keys_gate("theia release-swp", [tarball], allow_dev_certs=allow_dev,
                      remove_on_fail=True):
        print("theia release-swp: REFUSED — key material in the SWP payload; "
              "nothing packed or published.", file=sys.stderr)
        return 1

    # --deb: wrap the SAME staged payload as a host-local release deb (dpkg -i →
    # /opt/theia/releases/<name>-<ver_key>/; flip by hand). Dev regression A/B, no
    # OTA. Built alongside the tarball; the .mender pack below still runs (both
    # artifacts share the stage). Returns early after — this is the dev path.
    if want_deb:
        deb = _build_swp_deb(stage, swp_name, app_ver, tgt["deb_arch"],
                             ver_key, out_dir)
        if deb and not _keys_gate("theia release-swp", [deb],
                                  allow_dev_certs=allow_dev, remove_on_fail=True):
            return 1
        return 0 if deb else 1

    ma = _mender_artifact_bin()    # prefers the OpenSSL-1.1-shim wrapper on a host
    if ma:                          # running OpenSSL 3 (mender-artifact links 1.1).
        # SIGN the artifact (public-key authenticity, not just the S3 sha256
        # integrity). `mender-artifact write -k <priv>` RSA/ECDSA-signs; the
        # device's mender-update REFUSES any artifact not signed by the matching
        # ArtifactVerifyKey (colony ships the PUBLIC key to /etc/mender via
        # `theia cert copy`). Key resolution: --sign-key > $THEIA_SWP_SIGN_KEY >
        # the generated SWP_SIGN_KEY (`theia cert generate`, gitignored). Unsigned
        # only if none is found — warn loudly (a fleet with ArtifactVerifyKey set
        # will then reject the SWP, which is the safe failure).
        sign_key = (_opt("--sign-key")
                    or os.environ.get("THEIA_SWP_SIGN_KEY")
                    or (str(SWP_SIGN_KEY) if SWP_SIGN_KEY.is_file() else ""))
        cmd = [
            ma, "write", "module-image",
            "--type", "theia-swp",
            "--artifact-name", artifact_name,
            "--device-type", fleet,
            "--file", str(tarball),
            "--file", str(stage / "version.txt"),
            "--file", str(stage / "manifest" / "machines.json"),
            "--output-path", str(mender_out),
        ]
        if "--together" in args:
            # Mender asks a script of the PACKAGE before the commit (it runs none of the board's own there)
            script = out_dir / "ArtifactCommit_Enter_01_theia"
            script.write_text(TOGETHER_SCRIPT)
            script.chmod(0o755)
            meta = out_dir / "meta.json"
            meta.write_text(json.dumps({"requires_runtime": requires_runtime or "", "together": True}) + "\n")
            cmd += ["--script", str(script), "--meta-data", str(meta)]
        if sign_key and Path(sign_key).is_file():
            cmd += ["--key", sign_key]
        rc = _run(cmd)
        if rc != 0:
            print("theia release-swp: mender-artifact pack failed.",
                  file=sys.stderr)
            return rc
        if sign_key and Path(sign_key).is_file():
            print(f"theia release-swp: wrote {mender_out} (SIGNED with "
                  f"{Path(sign_key).name})", file=sys.stderr)
        else:
            print(f"theia release-swp: wrote {mender_out} (UNSIGNED — no signing "
                  "key; a fleet with ArtifactVerifyKey set will REJECT it. Run "
                  "`theia cert generate` first, or pass --sign-key / "
                  "$THEIA_SWP_SIGN_KEY)", file=sys.stderr)
        # The .mender as built (tar of tars: header + data/0000.tar.gz + the
        # loose --file parts) passes the same gate before it can be published.
        if not _keys_gate("theia release-swp", [mender_out],
                          allow_dev_certs=allow_dev, remove_on_fail=True):
            tarball.unlink(missing_ok=True)
            return 1
    else:
        print("theia release-swp: mender-artifact not installed — staged tree + "
              f"{tarball} written; pack on the GW.", file=sys.stderr)

    # ── Publish to the package plane: user-software/<fleet>/<app>/<ver>/. ───────
    if not mender_only and s3_url:
        # publish under the ABI-keyed version dir (user-software/<fleet>/<app>/
        # <ver>-<abi>/) so per-abi builds of one SWP version don't overwrite each
        # other and the GS catalog can offer each abi as a distinct swp_build.
        rc = _publish_swp_plane(s3_url, fleet, swp_name, ver_key,
                                mender_out if mender_out.exists() else None,
                                tarball, swp_meta)
        if rc != 0:
            return rc
    return 0


def cmd_release_list(args: list[str]) -> int:
    """List the host-local releases under /opt/theia/releases + mark current.

      theia release-list [--root DIR]

    Shows every releases/<id> dir (installed by `dpkg -i` of a `release-swp --deb`
    build, or laid by colony/OTA) and flags the one `current` points at. Pair
    with `release-flip` to A/B stable host builds for regression testing."""
    if "-h" in args or "--help" in args:
        print(cmd_release_list.__doc__, file=sys.stderr)
        return 0
    def _opt(name, default=None):
        for i, a in enumerate(args):
            if a == name and i + 1 < len(args):
                return args[i + 1]
        return default
    root = Path(_opt("--root", "/opt/theia"))
    rel_dir = root / "releases"
    if not rel_dir.is_dir():
        print(f"theia release-list: no {rel_dir} (not a provisioned/OTA install).",
              file=sys.stderr)
        return 1
    cur = (root / "current")
    cur_target = cur.resolve().name if cur.is_symlink() or cur.exists() else None
    entries = sorted(p.name for p in rel_dir.iterdir()
                     if p.is_dir() or p.is_symlink())
    if not entries:
        print(f"theia release-list: {rel_dir} is empty.", file=sys.stderr)
        return 0
    for e in entries:
        mark = "*" if e == cur_target else " "
        cur_note = "  (current)" if e == cur_target else ""
        print(f"{mark} {e}{cur_note}")
    if cur_target and cur_target not in entries:
        # current points OUTSIDE releases/ (e.g. the anchored runtime → ..) — show it.
        print(f"* {cur_target}  (current, outside releases/)")
    return 0


def cmd_release_flip(args: list[str]) -> int:
    """Flip current → a host-local release (dev A/B; manual regression testing).

      theia release-flip <release-id> [--root DIR] [--no-restart]

    Atomically re-aims /opt/theia/current → releases/<release-id>, records the
    prior target as `previous` (so a flip back is trivial), then restarts the
    supervisor so it adopts the flipped current/config/executor.json. <release-id>
    is a dir name under releases/ (see `release-list`), e.g. myapp-0.2.3. This is
    the by-hand dev counterpart of a Mender rollout — no OTA, no GS."""
    if "-h" in args or "--help" in args:
        print(cmd_release_flip.__doc__, file=sys.stderr)
        return 0
    def _opt(name, default=None):
        for i, a in enumerate(args):
            if a == name and i + 1 < len(args):
                return args[i + 1]
        return default
    root = Path(_opt("--root", "/opt/theia"))
    no_restart = "--no-restart" in args
    rel_id = next((a for a in args if not a.startswith("-")
                   and a != _opt("--root")), None)
    if not rel_id:
        print("theia release-flip: needs a <release-id> (see `theia "
              "release-list`).", file=sys.stderr)
        return 2
    target = root / "releases" / rel_id
    if not (target.is_dir() or target.is_symlink()):
        print(f"theia release-flip: no release {target} — run `theia "
              "release-list` to see installed releases.", file=sys.stderr)
        return 1
    if not (target / "config" / "executor.json").is_file():
        print(f"theia release-flip: {rel_id} has no config/executor.json — not a "
              "forkable release.", file=sys.stderr)
        return 1
    cur = root / "current"
    prev = root / "previous"
    # Record previous = the current target (for a quick flip-back), then atomically
    # re-aim current via a temp symlink + rename(2) — the same flip theia-swp does.
    if cur.is_symlink():
        old = os.readlink(str(cur))
        _run(["ln", "-sfn", old, str(prev)])
    tmp = root / f".current.flip.{os.getpid()}"
    rc = _run(["ln", "-sfn", f"releases/{rel_id}", str(tmp)])
    if rc == 0:
        rc = _run(["mv", "-T", str(tmp), str(cur)])
    if rc != 0:
        # Needs root on a /opt/theia owned by theia:theia or root — retry via sudo.
        _run(["sudo", "ln", "-sfn", f"releases/{rel_id}", str(tmp)])
        rc = _run(["sudo", "mv", "-T", str(tmp), str(cur)])
    if rc != 0:
        print("theia release-flip: could not re-aim current (permissions?).",
              file=sys.stderr)
        return 1
    print(f"theia release-flip: current → releases/{rel_id} "
          f"(previous → {os.readlink(str(prev)) if prev.is_symlink() else 'none'})",
          file=sys.stderr)
    if no_restart:
        print("theia release-flip: --no-restart — restart the supervisor to adopt "
              "the flip (systemctl restart theia-supervisor, or `tdb reload`).",
              file=sys.stderr)
        return 0
    # Adopt the flip: prefer tdb reload, then systemd. The supervisor re-reads
    # current/config/executor.json on restart (static tree, no hot-reload).
    if _sh_which_ok("tdb") and _run(["tdb", "reload"]) == 0:
        print("theia release-flip: supervisor reloaded (tdb).", file=sys.stderr)
        return 0
    if _sh_which_ok("systemctl"):
        rc = _run(["sudo", "systemctl", "restart", "theia-supervisor"])
        if rc == 0:
            print("theia release-flip: supervisor restarted (systemd) — adopting "
                  f"releases/{rel_id}.", file=sys.stderr)
            return 0
    print("theia release-flip: flipped, but could not restart the supervisor — do "
          "it by hand (systemctl restart theia-supervisor).", file=sys.stderr)
    return 0


def _sh_which_ok(name: str) -> bool:
    """True if `name` is on PATH (thin wrapper so the flip verb reads clean)."""
    return shutil.which(name) is not None


# The name rule of the board's theia-update: one safe path component.
_SWP_NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]{0,63}$")
# Rig-side caps of the per-SWP gate timings (platform/runtime/ota/update/theia_update.cc).
_SWP_GATE_CAPS = {"wait_s": 300, "stable_s": 60, "hook_timeout_s": 60}


def _swp_process_list(exec_subtree: "dict | None", procs: list[str]) -> list[dict]:
    """The processes an SWP adds, for the check of theia-update: one
    {"name": <proc>, "exe": <basename of the start_cmd executable>} per proc
    (exe defaults to the proc name — release-swp stages every FC as bin/<proc>)."""
    starts = {}
    for node in (exec_subtree or {}).get("nodes", []) or []:
        # executor.json's start_cmd is an argv LIST (serialize-manifest); accept
        # the legacy single-string form too.
        cmd = node.get("start_cmd") or []
        if isinstance(cmd, str):
            cmd = cmd.split()
        if node.get("name") and cmd:
            starts[node["name"]] = Path(cmd[0]).name
    return [{"name": p, "exe": starts.get(p, p)} for p in procs]


def _art_params() -> dict:
    """process -> its params as the .art gives them: PROCESS_PARAMS of the workspace's generated manifests, read as
    a literal (nothing of them is run). A process that is not in it: unknown."""
    import ast
    out: dict = {}
    for m in sorted((WORKSPACE / "manifest").glob("**/manifest.py")):
        try:
            for st in ast.parse(m.read_text()).body:
                if isinstance(st, ast.Assign) and getattr(st.targets[0], "id", "") == "PROCESS_PARAMS":
                    out.update(ast.literal_eval(st.value))
        except (OSError, ValueError, SyntaxError):
            continue
    return out


def _unpacked_params(mdir: Path, machines: list[str], app: str) -> list[str]:
    """What an SWP of `app` leaves behind: the lines of a warning, [] when its processes have no params. An SWP
    carries no config/<process>.json, so a value set for this rig does not reach the board."""
    import json
    lines, art = [], _art_params()
    for machine in machines:
        try:
            apps = json.loads((mdir / machine / "application.json").read_text()).get("applications", [])
        except (OSError, ValueError):
            continue
        for proc in [p for a in apps if a.get("name") == app for p in a.get("processes", [])]:
            f = mdir / machine / "config" / f"{proc}.json"
            if not f.is_file():
                continue
            try:
                conf = json.loads(f.read_text())
                nodes = {n: dict(v) for n, v in conf.get("nodes", {}).items() if v}
                aliases = dict(conf.get("aliases") or {})
                known = {n: dict(v) for n, v in art[proc].get("nodes", {}).items()} if proc in art else None
            except (OSError, ValueError, TypeError, AttributeError):
                lines.append(f"{machine}/{proc}: {f} (cannot be read)")
                continue
            for proto, twin in aliases.items():     # one node under two names: said once
                if proto in nodes and nodes.get(twin) == nodes[proto]:
                    del nodes[twin]
            if not nodes:
                continue
            if known is None:
                lines.append(f"{machine}/{proc}: {f} (its .art defaults are not known here)")
                continue
            other = [(n, k, v) for n, vals in nodes.items() for k, v in vals.items()
                     if k not in known.get(n, {}) or known[n][k] != v]
            for n, k, v in other:
                was = json.dumps(known[n][k]) if k in known.get(n, {}) else "nothing"
                lines.append(f"{machine}/{proc}: {n}.{k} = {json.dumps(v)} (the .art says {was})")
            if not other:
                lines.append(f"{machine}/{proc}: {f} (all as the .art says)")
    return lines


def _parse_swp_gate(spec: "str | None") -> "tuple[dict, str]":
    """--gate wait_s=180,stable_s=20,hook_timeout_s=15 → ({...}, ""), or
    ({}, error). Values above the rig caps are kept (the rig clamps) but warned."""
    if not spec:
        return {}, ""
    out: dict = {}
    for item in spec.split(","):
        k, sep, v = item.strip().partition("=")
        if not sep or k not in _SWP_GATE_CAPS or not v.isdigit() or int(v) <= 0:
            return {}, (f"bad --gate item {item!r} (want K=N, K in "
                        f"{sorted(_SWP_GATE_CAPS)}, N a positive integer)")
        out[k] = int(v)
        if out[k] > _SWP_GATE_CAPS[k]:
            print(f"theia release-swp: WARNING — --gate {k}={v} is above the rig "
                  f"cap {_SWP_GATE_CAPS[k]}; the rig will clamp it", file=sys.stderr)
    return out, ""


def _extract_swp_subtree(executor: dict, app: str, procs: list[str]):
    """Return the executor.json subtree (the supervisor child nodes) for just the
    SWP's processes — what the on-device SWP module merges into the running tree.
    Walks the tree, returns the matching process nodes (by name) verbatim."""
    procset = set(procs)
    found = []

    def walk(node):
        if isinstance(node, dict):
            if node.get("name") in procset and node.get("start_cmd"):
                found.append(node)
            for k in ("children", "workers", "nodes"):
                for c in node.get(k, []) or []:
                    walk(c)
    walk(executor)
    return {"app": app, "nodes": found}


def _swp_proc_prefixes(executor: dict, procs: list[str]) -> dict:
    """Map each Software-Package process to its bazel PACKAGE PATH (relative to
    the workspace root), read VERBATIM from the process node's `modules` (the
    executor records it as the package path, e.g. "apps/Demo3WayP1" or
    "apps/gateway/GatewayBridge"). The bazel label is //<package>/main:<cluster>.
    An SWP spans MANY compositions (one executable each), so different procs map
    to different packages — the canonical per-composition layout. Procs the
    executor didn't pin are absent (caller falls back to the flat apps/<app>)."""
    procset = set(procs)
    out: dict = {}

    def walk(node):
        if isinstance(node, dict):
            if node.get("name") in procset and node.get("start_cmd"):
                for m in node.get("modules", []) or []:
                    if isinstance(m, str) and "/" in m:
                        out[node["name"]] = m       # verbatim bazel package path
                        break
            for k in ("children", "workers", "nodes"):
                for c in node.get(k, []) or []:
                    walk(c)
    walk(executor)
    return out


# The mender-artifact CLI (the build host's .mender packer). Prefer the
# OpenSSL-1.1-shim wrapper (a host with OpenSSL 3; mender-artifact links 1.1)
# if present, else the bare binary.
def _mender_artifact_bin() -> "str | None":
    for cand in ("mender-artifact-wrap", "mender-artifact"):
        if shutil.which(cand):
            return cand
    return None


def cmd_cert(args: list[str]) -> int:
    """Manage the SWP signing keypair (app-plane authenticity).

      theia cert generate [--force] [--bits N] [--dir D]
      theia cert copy     [--s3 URL] [--bucket B]

    The app plane (the user SWP) is public-key signed: `release-swp` signs the
    .mender with the PRIVATE key; each rig verifies with the PUBLIC key (mender
    .conf ArtifactVerifyKey) and mender-update REFUSES anything not signed by it.

    `generate` writes an RSA keypair to the signing dir (deploy/signing/ by
    default, or $THEIA_SIGNING_DIR — gitignored, NEVER committed). Regenerate it
    per deployment / per nightly (an ephemeral dir keeps nothing on the box):
        THEIA_SIGNING_DIR=$(mktemp -d) theia cert generate

    `copy` uploads ONLY the PUBLIC verify key to the S3 provisioning plane
    (s3://<bucket>/provisioning/artifact-verify-key.pem); colony's provision
    pulls it onto each rig at /etc/mender/artifact-verify-key.pem. The private
    key never leaves the release host. Run generate → copy → release-swp."""
    import os
    import shutil
    import subprocess

    def _opt(name, default=None):
        for i, a in enumerate(args):
            if a == name and i + 1 < len(args):
                return args[i + 1]
        return default

    sub = args[0] if args and not args[0].startswith("-") else ""

    # honor --dir override for generate (else the module SIGNING_DIR / env)
    _dir = _opt("--dir")
    sdir = Path(_dir) if _dir else SIGNING_DIR
    priv = sdir / SWP_SIGN_KEY.name
    pub = sdir / SWP_VERIFY_KEY.name

    if sub == "generate":
        force = "--force" in args
        bits = _opt("--bits", "3072")
        if priv.is_file() and not force:
            print(f"theia cert: {priv} already exists — reuse it, or pass --force "
                  "to regenerate (INVALIDATES already-deployed verify keys).",
                  file=sys.stderr)
            return 1
        if not shutil.which("openssl"):
            print("theia cert: openssl not found.", file=sys.stderr)
            return 1
        sdir.mkdir(parents=True, exist_ok=True)
        # PKCS#8 RSA private key + the matching public key. mender-artifact signs
        # with the private (RSA-PSS); mender-update verifies with the public.
        if subprocess.run(["openssl", "genpkey", "-algorithm", "RSA",
                           "-pkeyopt", f"rsa_keygen_bits:{bits}",
                           "-out", str(priv)]).returncode != 0:
            print("theia cert: key generation failed.", file=sys.stderr)
            return 1
        os.chmod(priv, 0o600)
        if subprocess.run(["openssl", "rsa", "-in", str(priv), "-pubout",
                           "-out", str(pub)],
                          stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL).returncode != 0:
            print("theia cert: public-key extraction failed.", file=sys.stderr)
            return 1
        print(f"theia cert: generated {priv} (PRIVATE — gitignored, do NOT commit)",
              file=sys.stderr)
        print(f"theia cert: generated {pub} (PUBLIC — `theia cert copy` ships it "
              "to colony)", file=sys.stderr)
        return 0

    if sub == "copy":
        if not pub.is_file():
            print(f"theia cert: no public key at {pub} — run "
                  "`theia cert generate` first.", file=sys.stderr)
            return 1
        s3_url = _opt("--s3") or (os.environ.get("THEIA_S3_URL")
                                  or os.environ.get("THEIA_S3"))
        bucket = (_opt("--bucket") or os.environ.get("THEIA_RUNTIME_BUCKET")
                  or "theia-runtime")
        if not s3_url:
            print("theia cert: no --s3 URL (or $THEIA_S3) — where should the "
                  "verify key go? (e.g. --s3 http://192.0.2.10:9000)",
                  file=sys.stderr)
            return 1
        if not shutil.which("aws"):
            print("theia cert: aws cli not found — push the key from a host that "
                  "has it.", file=sys.stderr)
            return 1
        env = {**os.environ,
               "AWS_ACCESS_KEY_ID": os.environ.get("MINIO_USER", "theia"),
               "AWS_SECRET_ACCESS_KEY": os.environ.get("MINIO_PASSWORD",
                                                        "theiaminio"),
               "AWS_DEFAULT_REGION": "us-east-1"}
        aws = ["aws", "--endpoint-url", s3_url, "s3"]
        subprocess.run([*aws, "mb", f"s3://{bucket}"], env=env,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        dst = f"s3://{bucket}/{SWP_VERIFY_S3_KEY}"
        print(f"$ aws cp {pub.name} {dst}", file=sys.stderr)
        if subprocess.run([*aws, "cp", str(pub), dst], env=env).returncode != 0:
            print("theia cert: upload failed.", file=sys.stderr)
            return 1
        print(f"theia cert: copied the PUBLIC verify key → {dst}\n"
              f"  colony's provision drops it at {SWP_VERIFY_RIG_PATH} on each "
              "rig (mender.conf ArtifactVerifyKey). The private key stays here.",
              file=sys.stderr)
        return 0

    print(cmd_cert.__doc__, file=sys.stderr)
    return 2


def cmd_release_role(args: list[str]) -> int:
    """Build a per-board ROLE .mender artifact for the L4-C vehicle campaign.

    One artifact per role: each board gets ITS role slice (<bundle>/<role>.mender, role =
    the board's machine name) and runs `mender install` of it. This verb builds
    that per-board role artifact: a `theia-release`-type Mender artifact carrying
    the board's runtime+services tree (/opt/theia/{bin,lib}), which the on-device
    `theia-release` update module stages as releases/<ver> + flips current.

    Usage:
      theia release-role --role R --arch A [opts]
        --role R         the board's machine/role name (e.g. central, compute) —
                         the artifact base name <role>.mender + the install slice
        --arch A         the board's target arch (rpi4 | jetson | host) — picks
                         the abi-keyed deb (bookworm-arm64 / focal-arm64)
        --version V      the release version (default 0.2.2)
        --fleet F        the Mender device-group / S3 key (default theia-rig)
        --deb PATH       the prebuilt theia-services .deb to slice (default: build
                         it for --arch). A focal-arm64 deb must be built ON the
                         jetson (native) — pass it with --deb.
        --runtime-deb P  the theia-runtime .deb (the supervisor) to fold in too.
        --s3 URL         publish to the role plane on this MinIO (the bundle base).
        --mender-only    just write dist/roles/<role>-<V>.mender (no S3 push).
        --allow-dev-certs  tolerate the dev cert set in the no-keys gate (LOCAL
                         only; refused with --s3).

    NO-KEYS GATE: the release tarball and the .mender are scanned by
    tools/no_keys_gate.py before any publish; key material fails the build and
    the artifact is removed.

    Output:
      dist/roles/<role>-<V>.mender   the role Mender artifact (theia-release module)
      → s3://theia-roles/<fleet>/<V>/<role>.mender   (when --s3 given) — the bundle
        base."""
    import json   # noqa: F401
    import os
    import shutil as _sh
    import subprocess
    import tarfile
    import tempfile

    if "-h" in args or "--help" in args:
        print(cmd_release_role.__doc__, file=sys.stderr)
        return 0

    def _opt(name, default=None):
        for i, a in enumerate(args):
            if a == name and i + 1 < len(args):
                return args[i + 1]
        return default

    role = _opt("--role")
    arch = _opt("--arch", "rpi4")
    ver = _opt("--version", "0.3.0")
    fleet = _opt("--fleet", "theia-rig")
    s3_url = _opt("--s3")
    services_deb = _opt("--deb")
    runtime_deb = _opt("--runtime-deb")
    mender_only = "--mender-only" in args or not s3_url
    allow_dev = _ALLOW_DEV_CERTS in args
    if not role:
        print("theia release-role: --role <board> required.", file=sys.stderr)
        return 2
    if _refuse_dev_certs_with_s3("theia release-role", args, s3_url):
        return 2

    ma = _mender_artifact_bin()
    if not ma:
        print("theia release-role: mender-artifact not found — install it (or the "
              "mender-artifact-wrap OpenSSL-1.1 shim) to pack the .mender.",
              file=sys.stderr)
        return 1

    # ── Resolve / build the board's services deb (the role payload source). ────
    if not services_deb:
        platform = _RELEASE_ARCH.get(arch)
        if not platform:
            print(f"theia release-role: unknown arch '{arch}'.", file=sys.stderr)
            return 2
        if (rc := _run(["bazel", "build", "//packaging/theia:theia-services_deb",
                        "//packaging/theia:theia-runtime_deb",
                        f"--platforms={platform}"])) != 0:
            return rc
        bin_root = WORKSPACE / "bazel-bin" / "packaging" / "theia"
        deb_arch = _target(arch).get("deb_arch", "amd64")
        services_deb = str(bin_root / f"theia-services_{ver}_{deb_arch}.deb")
        runtime_deb = runtime_deb or str(bin_root / f"theia-runtime_{ver}_{deb_arch}.deb")
    if not Path(services_deb).is_file():
        print(f"theia release-role: services deb not found: {services_deb}\n"
              "  (a focal-arm64 role must be built ON the jetson; pass --deb.)",
              file=sys.stderr)
        return 1

    out_dir = WORKSPACE / "dist" / "roles"
    out_dir.mkdir(parents=True, exist_ok=True)
    artifact_name = f"{role}-{ver}"

    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        rel = tdp / "release"
        rel.mkdir()
        for deb in (services_deb, runtime_deb):
            if deb and Path(deb).is_file():
                subprocess.run(["dpkg-deb", "-x", deb, str(tdp / "x")], check=True)
        src = tdp / "x" / "opt" / "theia"
        if not src.is_dir():
            print("theia release-role: deb has no /opt/theia tree.", file=sys.stderr)
            return 1
        for sub in ("bin", "lib"):
            if (src / sub).is_dir():
                _sh.copytree(src / sub, rel / sub)
        (tdp / "version.txt").write_text(artifact_name + "\n")
        tarball = tdp / "release.tar.gz"
        with tarfile.open(tarball, "w:gz") as tf:
            tf.add(rel, arcname=".")
        if not _keys_gate("theia release-role", [tarball],
                          allow_dev_certs=allow_dev):
            print("theia release-role: REFUSED — key material in the role "
                  "payload; nothing packed or published.", file=sys.stderr)
            return 1

        mender_out = out_dir / f"{artifact_name}.mender"
        rc = _run([ma, "write", "module-image",
                   "--type", "theia-release",
                   "--artifact-name", artifact_name,
                   "--device-type", fleet,
                   "--file", str(tarball),
                   "--file", str(tdp / "version.txt"),
                   "--output-path", str(mender_out)])
        if rc != 0:
            print("theia release-role: mender-artifact pack failed.", file=sys.stderr)
            return rc
        if not _keys_gate("theia release-role", [mender_out],
                          allow_dev_certs=allow_dev, remove_on_fail=True):
            return 1
        print(f"theia release-role: wrote {mender_out} "
              f"(role={role} arch={arch} v{ver})", file=sys.stderr)

        if not mender_only and s3_url:
            if not shutil.which("aws"):
                print("theia release-role: aws cli not found — built the artifact; "
                      "push from a host with aws.", file=sys.stderr)
                return 1
            env = {**os.environ,
                   "AWS_ACCESS_KEY_ID": os.environ.get("MINIO_USER", "theia"),
                   "AWS_SECRET_ACCESS_KEY": os.environ.get("MINIO_PASSWORD", "theiaminio"),
                   "AWS_DEFAULT_REGION": "us-east-1"}
            bucket = "theia-roles"
            key = f"{fleet}/{ver}"
            aws = ["aws", "--endpoint-url", s3_url, "s3"]
            subprocess.run([*aws, "mb", f"s3://{bucket}"], env=env)
            dst = f"s3://{bucket}/{key}/{role}.mender"
            print(f"$ aws cp {mender_out.name} {dst}", file=sys.stderr)
            if subprocess.run([*aws, "cp", str(mender_out), dst],
                              env=env).returncode != 0:
                return 1
            print(f"theia release-role: published → {dst}", file=sys.stderr)
    return 0




def _gen_swp_schema(app: str) -> "Path | None":
    """gen-schema over the SWP app's .art → dist/apps/<app>/schema.json.

    The schema (config_type → shape digest) is the config-migration gate's
    input; EVERY release stages+publishes it so the next release can diff.
    None when the app has no .art (nothing config-bearing) or gen fails."""
    art = None
    for leaf in ("package.art", "component.art"):
        cand = WORKSPACE / "system" / app / leaf
        if cand.is_file():
            art = cand
            break
    if art is None:
        return None
    out = WORKSPACE / "dist" / "apps" / app / "schema.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    if _run(["artheia", "gen-schema", str(art), "--out", str(out)]) != 0:
        print(f"theia release-swp: gen-schema {art} failed — no schema.json "
              "will ship with this release.", file=sys.stderr)
        return None
    return out


def _resolve_from_schema(explicit: "str | None", s3_url: "str | None",
                         fleet: str, app: str, from_ver: str,
                         abi: str) -> "Path | None":
    """The FROM version's schema.json for the config-migration gate: an
    explicit --from-schema path, else fetched from the S3 package plane
    (user-software/<fleet>/<app>/<from_ver>[-<abi>]/schema.json)."""
    import os
    import subprocess
    if explicit:
        pth = Path(explicit)
        return pth if pth.is_file() else None
    if not (s3_url and from_ver and shutil.which("aws")):
        return None
    bucket = os.environ.get("THEIA_SWP_BUCKET", "theia-swp")
    env = {**os.environ,
           "AWS_ACCESS_KEY_ID": os.environ.get("MINIO_USER", "theia"),
           "AWS_SECRET_ACCESS_KEY": os.environ.get("MINIO_PASSWORD", "theiaminio"),
           "AWS_DEFAULT_REGION": "us-east-1"}
    dest = WORKSPACE / "dist" / "apps" / app / f"schema-from-{from_ver}.json"
    dest.parent.mkdir(parents=True, exist_ok=True)
    # the version dir is abi-keyed for cross-built boards; try both spellings.
    for vk in ([f"{from_ver}-{abi}"] if abi else []) + [from_ver]:
        key = f"user-software/{fleet}/{app}/{vk}/schema.json"
        r = subprocess.run(["aws", "--endpoint-url", s3_url, "s3", "cp",
                            f"s3://{bucket}/{key}", str(dest)],
                           env=env, capture_output=True, text=True)
        if r.returncode == 0 and dest.is_file():
            return dest
    return None


def _config_migration_gate(app: str, old_schema: "Path",
                           new_schema: "Path") -> "tuple[list[dict], list[str]]":
    """Diff the two schemas' shape digests; match every CHANGED config to a
    REVIEWED transform in apps/<app>/migrations/. Returns (steps, errors) —
    any error refuses the release (`theia release-swp --migrate`).

    A transform matches when its config_type + from/to digests equal the
    actual diff and it carries no unresolved `_review` notes (the
    gen-migration scaffold flags every heuristic guess with one)."""
    import json as _json
    old = _json.loads(Path(old_schema).read_text())
    new = _json.loads(Path(new_schema).read_text())
    oc, nc = old.get("configs", {}), new.get("configs", {})
    changed = [(ct, oc[ct].get("digest", ""), nc[ct].get("digest", ""))
               for ct in nc if ct in oc
               and oc[ct].get("digest") != nc[ct].get("digest")]
    if not changed:
        return [], []

    # Index the workspace's transform files by config_type.
    mig_dir = WORKSPACE / "apps" / app / "migrations"
    transforms: dict = {}
    for tj in sorted(mig_dir.glob("*.json")) if mig_dir.is_dir() else []:
        try:
            doc = _json.loads(tj.read_text())
        except Exception:  # noqa: BLE001
            continue
        if isinstance(doc, dict) and doc.get("config_type"):
            transforms[doc["config_type"]] = (tj, doc)

    def _has_review(x) -> bool:
        if isinstance(x, dict):
            return any(k == "_review" or _has_review(v) for k, v in x.items())
        if isinstance(x, list):
            return any(_has_review(v) for v in x)
        return False

    steps: list[dict] = []
    errs: list[str] = []
    for ct, frm, to in changed:
        got = transforms.get(ct)
        if got is None:
            errs.append(f"config '{ct}' shape changed ({frm} → {to}) but no "
                        f"transform for it in {mig_dir}/")
            continue
        tj, doc = got
        if (doc.get("from_digest"), doc.get("to_digest")) != (frm, to):
            errs.append(f"{tj.name}: STALE — declares "
                        f"{doc.get('from_digest')} → {doc.get('to_digest')}, "
                        f"actual diff is {frm} → {to} (re-scaffold: delete + "
                        f"gen-migration)")
            continue
        if _has_review(doc):
            errs.append(f"{tj.name}: unresolved _review note(s) — confirm the "
                        f"scaffold's guesses, remove the notes")
            continue
        nodes = (nc.get(ct, {}).get("nodes") or [])
        node = nodes[0] if nodes else ct.lower()
        steps.append({"config_type": ct, "from_digest": frm, "to_digest": to,
                      "node": node,
                      "plugin": f"libper_migrate_{node}.so",
                      "transform": tj.name})
    return steps, errs


def _publish_swp_plane(s3_url: str, fleet: str, app: str, ver: str,
                       mender: "Path | None", tarball: "Path",
                       swp_meta: dict) -> int:
    """Push the Software Package to the S3 package plane
    user-software/<fleet>/<app>/<ver>/. Uses the aws cli (S3-compatible) against
    MinIO. Writes an index.json the GW / ground-station reads to drive a Mender
    deployment. `swp_meta` (abi/arity/roles/on/requires_runtime) is DERIVED from
    the serialized manifest by the caller — the index needs no swp.json."""
    import json
    import os
    import subprocess
    if not shutil.which("aws"):
        print("theia release-swp: aws cli not found — cannot push to S3 (build "
              "the artifact, push from a host that has it).", file=sys.stderr)
        return 1
    key = f"user-software/{fleet}/{app}/{ver}"
    env = {**os.environ,
           "AWS_ACCESS_KEY_ID": os.environ.get("MINIO_USER", "theia"),
           "AWS_SECRET_ACCESS_KEY": os.environ.get("MINIO_PASSWORD", "theiaminio"),
           "AWS_DEFAULT_REGION": "us-east-1"}
    # The package plane bucket. (Renamed from theia-apps → theia-swp with the
    # app→Software-Package rename; GS settings.s3_swp_bucket reads the same.)
    bucket = os.environ.get("THEIA_SWP_BUCKET", "theia-swp")
    aws = ["aws", "--endpoint-url", s3_url, "s3"]

    def _aws(argv: list, check: bool = True) -> int:
        print(f"$ {' '.join(argv)}", file=sys.stderr)
        return subprocess.run(argv, env=env).returncode if not check else \
            subprocess.run(argv, env=env, check=False).returncode

    subprocess.run([*aws, "mb", f"s3://{bucket}"], env=env)  # idempotent
    objs = []
    # schema.json — the config-shape digests THIS release publishes. The NEXT
    # release's --migrate gate fetches it as the FROM schema (S3 <ver>/schema.json),
    # so it MUST land on the plane, not just in the .mender payload. Staged next to
    # the tarball at _stage/schema.json.
    schema_json = (tarball.parent / "_stage" / "schema.json") if tarball else None
    upload = [mender, tarball]
    if schema_json and schema_json.is_file():
        upload.append(schema_json)
    for f in upload:
        if f and f.is_file():
            if _aws([*aws, "cp", str(f), f"s3://{bucket}/{key}/{f.name}"]) != 0:
                return 1
            objs.append(f.name)
    # The index carries the SWP fields the GS catalog reads (abi/arity/roles/on +
    # requires_runtime) — all DERIVED from the serialized manifest by the caller,
    # so the catalog needs neither a swp.json nor a fetch of the artifact.
    roles = swp_meta.get("roles", []) or []
    idx = {"plane": "swp", "fleet": fleet, "app": app, "version": ver,
           "artifact": (mender.name if mender and mender.is_file() else None),
           "requires_runtime": swp_meta.get("requires_runtime", ""),
           "abi": swp_meta.get("abi", ""),
           "arity": swp_meta.get("arity", len(roles) or 1),
           "roles": roles, "on": swp_meta.get("on", roles),
           # A MAJOR SWP records its migration part + the flag so GS/on-device know
           # a migration must run (and that this is not a free swap).
           "migration": swp_meta.get("migration", ""),
           "major": bool(swp_meta.get("major", False)),
           "files": objs}
    # Write the index alongside the artifact (tarball.parent is the staged
    # dist/apps/<pkg>/ dir) — `app` here is the SWP/rig name, which may differ from
    # the on-disk package dir, so don't rebuild the path from it.
    idx_path = (tarball.parent if tarball else WORKSPACE) / f"index-{ver}.json"
    idx_path.write_text(json.dumps(idx, indent=2))
    if _aws([*aws, "cp", str(idx_path), f"s3://{bucket}/{key}/index.json"]) != 0:
        return 1
    # ── The per-machine MANIFEST as SEPARATE S3 objects (not only inside the
    # tarball). colony pulls <key>/manifest/<machine>/ directly from S3 to seed a
    # board's executor + config, symmetric with the runtime plane — so an operator
    # (or colony) can read the deploy shape without unpacking the .mender. The
    # tarball's sibling _stage/manifest holds machines.json + per-machine slices.
    stage_manifest = (tarball.parent / "_stage" / "manifest") if tarball else None
    if stage_manifest and stage_manifest.is_dir():
        if _aws([*aws, "sync", str(stage_manifest),
                 f"s3://{bucket}/{key}/manifest",
                 "--exclude", "*/certs/*", "--exclude", "*.key"]) != 0:   # no key material in S3
            return 1
        print(f"$ aws sync {stage_manifest} → s3://{bucket}/{key}/manifest/",
              file=sys.stderr)
    # ── The MIGRATION as a SEPARATE S3 object (a package part), so GS/an operator
    # can read/fetch it without unpacking the .mender — mirrors the manifest sync.
    stage_migration = (tarball.parent / "_stage" / "migration") if tarball else None
    if stage_migration and stage_migration.is_dir():
        if _aws([*aws, "sync", str(stage_migration),
                 f"s3://{bucket}/{key}/migration"]) != 0:
            return 1
        print(f"$ aws sync {stage_migration} → s3://{bucket}/{key}/migration/",
              file=sys.stderr)
    print(f"theia release-swp: published → s3://{bucket}/{key}/ "
          "(artifact + index + manifest)", file=sys.stderr)
    return 0


# Default scope for the compile DB: the in-tree, LINUX-buildable C++ trees
# clangd needs to index. Kept explicit (not `//...`) so the aquery doesn't
# drag in vendor 3pp / external repos with their own build systems. Override
# by passing target patterns after the verb (e.g. `theia compdb //services/...`).
_COMPDB_TARGETS = [
    "//services/...",
    "//platform/...",
    "//apps/...",
    "//gateway/libs/...",
]


def cmd_compdb(args: list[str]) -> int:
    """Regenerate compile_commands.json from Bazel (for clangd).

    Runs `bazel aquery mnemonic(CppCompile, <targets>)` and writes the
    {file, arguments, directory} entries to compile_commands.json at the
    workspace root. Pass target patterns to narrow the scope; default
    covers services/platform/apps/gateway. Pass `--config=<x>` (or any
    bazel flag starting with -) and it's forwarded to the aquery.
    """
    import json
    import shlex

    targets = [a for a in args if not a.startswith("-")] or _COMPDB_TARGETS
    bazel_flags = [a for a in args if a.startswith("-")]
    if not any(f.startswith("--config") for f in bazel_flags):
        bazel_flags.append("--config=linux")

    pattern = " union ".join(targets)
    aquery = [
        "bazel", "aquery", *bazel_flags,
        f'mnemonic("CppCompile", {pattern})',
        "--output=jsonproto",
        "--include_artifacts=false",  # we read the source from the args
        # Defensive: tolerate any package that fails to load/analyze, indexing
        # everything that DID. (The original offender — services/log:all_srcs +
        # com referencing the retired //platform/supervisor:proto_srcs over a
        # CMake/grpc edge — is GONE: log is a clean gen-fc FC and com's trace
        # gRPC moved to TraceForwarder. //services/... loads clean now. Kept as
        # a safety net so a future broken package degrades to a partial compdb
        # instead of aborting the whole regen.)
        "--keep_going",
    ]
    print(f"$ {' '.join(shlex.quote(a) for a in aquery)}", file=sys.stderr)
    try:
        proc = subprocess.run(aquery, capture_output=True, text=True)
    except FileNotFoundError as e:
        print(f"theia: {e}", file=sys.stderr)
        return 127
    if proc.returncode not in (0, 1):
        # rc >= 2 is a real invocation error (bad flag, missing bazel, query
        # syntax) — bail. rc 1 is --keep_going's "not all targets analyzed"
        # partial, which still writes valid jsonproto; fall through to it.
        sys.stderr.write(proc.stderr)
        return proc.returncode
    if proc.returncode == 1:
        # --keep_going partial: some targets failed to load/analyze. Show
        # bazel's reason (which packages) but proceed with what DID analyze.
        sys.stderr.write(proc.stderr)
        print("theia: compdb is PARTIAL — some targets were skipped "
              "(see errors above); regenerated from the rest.",
              file=sys.stderr)

    try:
        data = json.loads(proc.stdout)
    except json.JSONDecodeError as e:
        print(f"theia: aquery produced no/invalid jsonproto: {e}",
              file=sys.stderr)
        return 1

    _SRC_EXT = (".cc", ".cpp", ".cxx", ".c", ".c++")
    seen: set[str] = set()
    entries: list[dict] = []
    for act in data.get("actions", []):
        argv = act.get("arguments", [])
        # The source operand is the first non-output translation unit in
        # the compile args (outputs end in .o / .pic.o).
        src = next((a for a in argv
                    if a.endswith(_SRC_EXT) and not a.endswith(".o")), None)
        if not src or src in seen:
            continue
        seen.add(src)
        entries.append({
            "file": src,
            "arguments": argv,
            "directory": str(WORKSPACE),
        })

    out = WORKSPACE / "compile_commands.json"
    out.write_text(json.dumps(entries, indent=1) + "\n")
    print(f"theia: wrote {len(entries)} entries to {out}", file=sys.stderr)
    return 0


def _py_ident_safe(name: str) -> str:
    """A bazel-module-name-safe identifier from a workspace name (lower, digits,
    underscores; leading non-alpha gets an `m` prefix)."""
    s = "".join(c if (c.isalnum() or c == "_") else "_" for c in name.lower())
    return s if (s and (s[0].isalpha() or s[0] == "_")) else f"m_{s}"


def _read_or(path: "Path", default: str) -> str:
    try:
        return path.read_text()
    except OSError:
        return default + "\n"


class _Scaffold:
    """Shared file-emission helpers for the `theia init` scaffolders (_init_ws /
    _init_package / _init_lib). Holds the workspace dir + the running `created`
    list so the three kinds don't each re-define identical `_write`/`_link`/
    `_sync_pin` closures. (`_sub` stays per-kind — the placeholder set differs.)"""

    def __init__(self, ws: Path):
        self.ws = ws
        self.created: list[str] = []

    def write(self, rel: str, content: "str | bytes") -> bool:
        """Write `content` to `<ws>/<rel>` — never overwriting an existing file
        (user source is sacred). True when it was written."""
        p = self.ws / rel
        if p.exists():
            print(f"theia init: keep existing {rel}", file=sys.stderr)
            return False
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(content.encode() if isinstance(content, str) else content)
        self.created.append(rel)
        return True

    def link(self, rel: str, target: Path) -> None:
        """Relative symlink `<ws>/<rel>` → target (kept relative so the workspace
        stays relocatable as a pair with theia). Never clobbers."""
        p = self.ws / rel
        if p.exists() or p.is_symlink():
            print(f"theia init: keep existing {rel}", file=sys.stderr)
            return
        p.parent.mkdir(parents=True, exist_ok=True)
        rel_target = os.path.relpath(target, p.parent)
        p.symlink_to(rel_target)
        self.created.append(f"{rel} -> {rel_target}")

    def sync_pin(self, rel: str, content: str) -> None:
        """A framework-PINNED build file (.bazelversion): it must MATCH the
        framework, so re-sync it on mismatch rather than 'keep existing'. A stale
        .bazelversion from an earlier init against an older framework causes an
        incompatible bazel to load the framework's toolchain configs — e.g.
        `name 'set' is not defined` in rules_cc's cc_toolchain_config, aborting the
        build. This is generated config, not user-edited source, so overwriting is
        safe (unlike .art)."""
        p = self.ws / rel
        try:
            existing = p.read_text() if p.exists() else None
        except OSError:
            existing = None
        if existing is not None and existing.strip() == content.strip():
            return                       # already correct — silent
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content)
        self.created.append(rel + ("  (re-synced to framework)" if existing else ""))


def cmd_init(args: list[str]) -> int:
    """Scaffold the CURRENT directory as a Theia consuming workspace.

    The catkin-`catkin init` / ROS-`colcon` analogue: turns an empty repo into
    a workspace that builds apps against a SIBLING Theia source checkout (or an
    installed /opt/theia prefix later). Run it from your workspace root after
    sourcing the framework — `source ../theia/env.sh` for a source checkout, or
    `source /opt/theia/setup.sh` for the installed deb:

        cd ~/my_ws
        source ../theia/env.sh             # exports THEIA_ROOT (source checkout)
        theia init [--name <ws>]           # bare workspace (supervisor + your apps)
        theia init --with-services         # + the ARA services (com/log/per/sm/ucm/shwa)
        theia init --with-go               # + apps in Go (artheia gen-go)
        theia init --kind package --name <X>   # a reusable PACKAGE repo (node +
                                               # protocol + impl → src/{lib,impl}),
                                               # NOT a workspace — see _init_package
        theia init --kind plugin --name <X> --id <N>   # a process and a node that another,
                                               # running process loads — see _init_plugin

    --with-services bootstraps the workspace with the platform services: it links
    system/services and emits a rig built on the framework's ServicesSoftware, so
    a bare `theia start` brings the full service tree up under the supervisor.

    It creates, in the CWD (never overwriting an existing file):
      - system/<name>/{package,component}.art — this workspace's OWN app package,
        named after --name (FQN system.<name> ↔ this path 1:1; no symlink). <name>
        is the SWP/app name, propagated through the source package, the deploy dir,
        and the manifest target. You edit these.
      - system/system.art   — the workspace aggregator (imports system.<name>.*).
        You `theia manifest <name>` against it.
      - manifest/<name>/rig.py — the one-machine deploy rig, addressable as
        `theia manifest <name>`; imports the generated app manifest (gen-manifest
        writes manifest/<name>/manifest.py).
      - apps/, proto/       — homes for the GENERATED C++ (gen-fc --out apps →
        //apps/<Comp>/main) and proto (--proto-out proto); never mixed with the fwk.
      - .theia               — records THEIA_ROOT (the source it's bound to).

    Re-runnable: `theia init` is idempotent — it never overwrites your files
    (system/apps, impl/), only (re)links the framework deps + (re)writes the
    scaffold BUILD/shim files. Run it again (e.g. add --with-services) any time.

    A BARE workspace plants NO framework symlinks — its system.art imports only
    system.apps.*, and the supervisor is staged from the fixed framework target at
    manifest/install time. Only --with-services vendors the framework .art it
    imports (system/{platform/runtime,supervisor,services,platform/msgs}) as
    SYMLINKS into $THEIA_ROOT, so a Theia bump is a re-source, not a re-copy."""
    if "-h" in args or "--help" in args:
        print(cmd_init.__doc__, file=sys.stderr)
        return 0

    theia_root = os.environ.get("THEIA_ROOT")
    if not theia_root:
        print("theia init: THEIA_ROOT is unset — `source /path/to/theia/env.sh` "
              "(source checkout) or `source /opt/theia/setup.sh` (deb) first so "
              "the workspace knows where the Theia framework lives.",
              file=sys.stderr)
        return 2
    theia_root = Path(theia_root).resolve()
    # THEIA_ROOT is either a SOURCE checkout or an INSTALLED prefix (/opt/theia
    # from the debs) — but both now share ONE FQN-mirrored on-disk layout under
    # system/ (the deb ships the services .art at /opt/theia/system/services via
    # theia-services-dev, matching the source tree), so there's a single set of
    # paths. Each mirrors its package FQN 1:1 (the runtime is `package
    # system.platform.runtime` → system/platform/runtime/). We plant workspace
    # symlinks at these so the artheia resolver reaches the real files.
    runtime_pkg = theia_root / "system" / "platform" / "runtime"
    runtime_art = runtime_pkg / "package.art"
    supervisor_pkg = theia_root / "system" / "supervisor"
    services_pkg = theia_root / "system" / "services"
    msgs_pkg = theia_root / "system" / "platform" / "msgs"
    if not runtime_art.is_file():
        print(f"theia init: THEIA_ROOT={theia_root} doesn't look like a Theia "
              "source checkout OR an installed /opt/theia prefix "
              f"(no runtime package.art at {runtime_art}). Install the "
              "theia-runtime-dev deb, or source a source checkout's env.sh.",
              file=sys.stderr)
        return 2

    # The workspace to scaffold is the CALLER's cwd (main() chdir'd to the Theia
    # checkout before dispatch; THEIA_INVOCATION_CWD preserves where we started).
    ws = Path(os.environ.get("THEIA_INVOCATION_CWD", Path.cwd())).resolve()
    name = ws.name
    kind = "ws"
    for i, a in enumerate(args):
        if a == "--name" and i + 1 < len(args):
            name = args[i + 1]
        elif a == "--kind" and i + 1 < len(args):
            kind = args[i + 1]
    if kind not in ("ws", "package", "lib", "plugin"):
        print(f"theia init: --kind must be ws|package|lib|plugin (got {kind!r}).",
              file=sys.stderr)
        return 2
    # --with-services: bootstrap with the ARA platform services (com/log/per/sm/
    # ucm/shwa). Links system/services + the rig builds on ServicesSoftware, so a
    # bare `theia start` brings the full service tree up under the supervisor.
    with_services = "--with-services" in args
    if theia_root == ws:
        print("theia init: refusing to init the Theia checkout itself "
              "(run from your CONSUMING workspace dir).", file=sys.stderr)
        return 2

    # --kind package: a ROS-style PACKAGE repo (nodes + protocol + impl as a
    # composable unit + its own probe test), scaffolded so the WHOLE toolchain
    # runs unmodified: gen-fc-lib (→impl), gen-fc
    # component.art (→apps, gitignored), gen-manifest, serialize-manifest,
    # theia install/start, and `robot test/<name>.robot` (the probe drives the
    # node's ctl in isolation). A workspace CONSUMES packages; a package is its
    # own repo. See docs/tasks/BACKLOG/theia-packages.md.
    if kind == "package":
        return _init_package(ws, theia_root, name, with_services)
    if kind == "lib":
        return _init_lib(ws, theia_root, name)
    if kind == "plugin":
        return _init_plugin(ws, theia_root, name, args)

    # --name drives the app's identity end-to-end: the SWP name, the source
    # package (system/<slug>, FQN system.<slug>), the manifest/rig target
    # (manifest/<slug> → `theia manifest <slug>`), and the composition name
    # (<Cls>, CamelCase → apps/<Cls>/main). `slug` = py/bazel-safe form of --name;
    # `Cls` = CamelCase for the composition + node class.
    slug = _py_ident_safe(name)
    Cls = "".join(p.capitalize() for p in name.replace("-", "_").split("_"))

    # Shared file-emission helpers (see _Scaffold); `_sub` is kind-specific.
    _sc = _Scaffold(ws)
    _write, _link, _sync_pin, created = (
        _sc.write, _sc.link, _sc.sync_pin, _sc.created)

    def _sub(t: str) -> str:
        return t.replace("@NAME@", slug).replace("@CLS@", Cls)

    # The supervisor is a DEPLOY-time fabric: `theia manifest`/`install` stage it
    # from the FIXED framework target (//platform/supervisor/main:supervisor,
    # $THEIA_ROOT), NOT from this workspace's ART. A BARE workspace's system.art
    # therefore imports ONLY system.apps.* — no system.supervisor / system.platform
    # reference — so it needs neither the system/supervisor nor the
    # system/platform/runtime symlink. (Verified: parse → manifest → install →
    # start a bare supervisor all work without them.) Only --with-services, whose
    # service .art DOES import system.platform.runtime.* + system.platform.msgs.* +
    # system.services.*, needs the framework symlinks so those FQNs resolve.
    if with_services:
        # runtime: services import system.platform.runtime.* (ChildControlIf,
        # TraceControlPush, LogLevelPush) — resolver maps the FQN to
        # system/platform/runtime/.
        _link("system/platform/runtime", runtime_pkg)
        # supervisor: the services aggregator imports system.supervisor.* (the tree
        # that hosts the service FCs); link it so that FQN resolves.
        if supervisor_pkg.exists():
            _link("system/supervisor", supervisor_pkg)
        # the framework's ARA service FCs so `cluster Services` resolves in the .art
        # tree. (The rig gets the services MANIFEST by path-load from
        # $THEIA_ROOT/manifest/, not from this .art link.)
        _link("system/services", services_pkg)
        # ROS-shaped platform messages (system.platform.msgs.{std,geometry,
        # sensor,nav}.*) — no service FC imports them anymore (tsync dropped
        # nav.GnssSolution with the tsync/location inversion), but consuming
        # PACKAGES do (e.g. the location framework's providers publish
        # nav.GnssSolution) — one link covers all four subpackages
        # (FQN system.platform.msgs.<x> → msgs/<x>/).
        if msgs_pkg.exists():
            _link("system/platform/msgs", msgs_pkg)
    # The workspace's OWN empty app package (no compositions yet). gen-manifest
    # walks `cluster Applications` here — empty → an empty app manifest +
    # executor sidecar, which the rig imports as-is.
    #
    # The app is named after --name: system/<name> is the REAL, canonical app
    # source (FQN system.<name> maps to the dir 1:1 — no indirection, no symlink)
    # and <name> is this workspace's SWP/app name. The user edits these; gen-fc
    # emits the C++ to apps/<Composition>/ (gen-fc --out apps → //apps/<Comp>/main,
    # the demo convention) and the proto to proto/, gen-manifest writes the Python
    # sidecar to manifest/<name>/ — all SEPARATE from this source dir. (`slug` = a
    # py/bazel-safe form of --name for dir + module + label use.)
    _write(f"system/{slug}/package.art", _sub(_INIT_APPS_PACKAGE_ART))
    _write(f"system/{slug}/component.art", _sub(_INIT_APPS_COMPONENT_ART))
    # Python package marker for the generated C++ tree (apps/). NOTE: `manifest/`
    # here is the WORKSPACE's own manifest package (manifest.<name> / the rig),
    # local to this dir. The framework's services manifest is NOT part of this
    # package — the rig loads it by path from $THEIA_ROOT/manifest/ — so there's no
    # cross-root namespace-package coupling to preserve.
    _write("apps/__init__.py", "")

    sys_art = (_INIT_SYSTEM_ART_SERVICES if with_services else _INIT_SYSTEM_ART)
    rig_py = (_INIT_RIG_PY_SERVICES if with_services else _INIT_RIG_PY)
    _write("system/system.art", _sub(sys_art))
    # The deploy rig — a one-machine smoke-test target for verifying a fresh
    # workspace's toolchain. Named after --name (manifest/<name>/rig.py) so it's
    # addressable as `theia manifest <name>` (manifest.<target>.rig); real
    # per-target rigs a workspace grows later sit beside it.
    _write(f"manifest/{slug}/__init__.py", "")
    _write(f"manifest/{slug}/rig.py", _sub(rig_py))
    # Record THEIA_ROOT RELATIVE to the workspace when they share a prefix (keeps
    # the ws+theia pair relocatable, e.g. a workspace living next to the
    # framework checkout with a `../` link); fall back to absolute if they're
    # on different roots.
    try:
        _theia_root_rec = os.path.relpath(theia_root, ws)
    except ValueError:
        _theia_root_rec = str(theia_root)
    _write(".theia", f"THEIA_ROOT={_theia_root_rec}\nname={name}\n")
    # setup_local.sh — the workspace activation shim: `source <ws>/setup_local.sh`
    # from anywhere pins THEIA_WORKSPACE to this dir + sources the framework. The
    # deploy tooling (theia provision/orchestrate) reads $THEIA_WORKSPACE/deploy/
    # {registry,config}/, so a rig's data lives in ITS workspace, never the fwk.
    _write("setup_local.sh", _INIT_SETUP_LOCAL.replace("@NAME@", name))
    _setup_local = ws / "setup_local.sh"
    if _setup_local.exists():
        _setup_local.chmod(0o755)
    # .mcp.json — wire the MCP servers for a session in THIS workspace. The
    # theia/artheia/rf-theia servers fix their workspace to the launch cwd, so
    # they must run FROM here; artheia/rf-theia live in the workspace venv, the
    # theia server + work-with-me ship under $THEIA_ROOT (the deb's /opt/theia).
    _write(".mcp.json", _render_mcp_json(ws, theia_root))
    # .gitignore — the generated/host-local trees `theia manifest/install` write
    # into the workspace. Critically deploy/certs/ (the dev mTLS PRIVATE keys
    # `theia manifest` generates) and the signing keys, which must never be
    # committed; dist/ is regenerated from the rig on every `theia manifest`.
    _write(".gitignore", _INIT_GITIGNORE)
    # deploy/ homes for this workspace's rig data (registry + per-rig config
    # overrides). Empty + a .gitkeep so the dirs exist for the operator to drop
    # <rig>.yml / <rig>/<fc>.json into; the framework playbooks read them via
    # $THEIA_WORKSPACE/deploy/.
    _write("deploy/registry/.gitkeep", "")
    _write("deploy/config/.gitkeep", "")
    _write("README.md", _INIT_README.replace("@NAME@", name)
                                   .replace("@THEIA_ROOT@", str(theia_root)))

    # ── Bazel module: the workspace builds its OWN app C++ against the sibling
    # Theia (the consuming-workspace pattern). Its own MODULE.bazel consumes pero_theia
    # via local_path_override; gen-fc emits the framework labels already
    # qualified as @pero_theia//platform/... (it detects the consuming-workspace
    # layout), so they resolve directly against the sibling module — NO per-
    # workspace alias shims to write. The app's OWN proto
    # (//proto:platform_protos → system/apps) builds LOCALLY so a workspace whose
    # .art differs from the framework's gets its own wire types. Without this a
    # pure consumer fell back to building from THEIA_ROOT (wrong source tree). ──
    _mod_name = _py_ident_safe(name)
    # local_path_override path: relative ws→theia (keeps the ws+theia pair
    # relocatable), abs fallback if they share no useful common prefix.
    try:
        _theia_rel = os.path.relpath(theia_root, ws)
    except ValueError:
        _theia_rel = str(theia_root)
    _write("MODULE.bazel", _INIT_MODULE_BAZEL.replace("@MODNAME@", _mod_name)
                                             .replace("@THEIA_REL@", _theia_rel))
    if "--with-go" in args:
        _init_go(ws, theia_root, _mod_name, _theia_rel, _write)
    _write(".bazelrc", _INIT_BAZELRC)
    # .bazelversion MUST match the framework's — an incompatible bazel can't load
    # @pero_theia's toolchain configs. Re-sync (not keep-existing) so a re-init
    # against a bumped framework picks up the new pin. Default falls back to the
    # framework's current pin if the file is somehow unreadable.
    _sync_pin(".bazelversion", _read_or(theia_root / ".bazelversion", "9.1.0"))
    # The app's own proto package: gen-fc writes <slug>.proto + <slug>.options
    # under proto/system/<slug>/ (--proto-out proto keys the subpath off the FQN
    # system.<slug>); this BUILD nanopb-compiles them. //proto:platform_protos
    # aggregates it (+ the runtime proto from @pero_theia) so the gen-fc lib's
    # `//proto:platform_protos` dep resolves locally. The app proto lives under
    # proto/ (the workspace's own), NOT platform/proto/ — they never mix.
    _write("proto/BUILD.bazel", _sub(_INIT_PROTO_AGG))
    _write(f"proto/system/{slug}/BUILD.bazel", _sub(_INIT_APPS_PROTO_BUILD))

    flavour = "services workspace" if with_services else "empty workspace"
    print(f"\ntheia init: scaffolded '{name}' ({flavour}) against {theia_root}",
          file=sys.stderr)
    for c in created:
        print(f"  + {c}", file=sys.stderr)
    extra = ("\n  (the ARA services com/log/per/sm/ucm/shwa come up under the "
             "supervisor)" if with_services else "")
    print(f"\nThe scaffold ships a runnable placeholder app ('{Cls}'). Run the "
          f"toolchain end to end:\n"
          f"  # 1. generate the app C++ (→ apps/{Cls}/) + proto:\n"
          f"  artheia gen-fc system/{slug}/component.art "
          f"--out apps --proto-out proto\n"
          f"  # 2. manifest + install + run (theia manifest <{slug}>, the rig):\n"
          f"  artheia gen-manifest system/{slug}/component.art "
          f"manifest/{slug}/manifest.py\n"
          f"  theia manifest {slug} && theia install {slug} && theia start{extra}\n"
          f"  bazel build //apps/...        # (or let theia install build it)\n"
          f"\nThen edit system/{slug}/package.art (your nodes) + the write-once "
          f"apps/{Cls}/impl/{Cls}Node_handlers.cc (your handler bodies).",
          file=sys.stderr)
    return 0


def _stage_go(src: Path, dst: Path) -> None:
    """The Go runtime as a consumer needs it: no tests, no interoperability peer."""
    shutil.copytree(src, dst, dirs_exist_ok=True,
                    ignore=lambda d, names: [n for n in names if n.endswith("_test.go")
                                             or (Path(d) == src and n == "interop")])


def _init_go(ws: Path, theia_root: Path, module: str, theia_rel: str, write) -> None:
    """--with-go: the workspace's Go module on the framework's Go runtime, and its
    Bazel side. `write` keeps an existing file; MODULE.bazel gets the block once."""
    versions = (theia_root / "go" / "go.mod").read_text()
    go = re.search(r"^go (\S+)", versions, re.M).group(1)
    need = {m: re.search(rf"^\s*(?:require )?{re.escape(m)} (\S+)", versions, re.M).group(1)
            for m in ("google.golang.org/protobuf", "golang.org/x/sys")}
    rel = theia_rel if os.path.isabs(theia_rel) or theia_rel.startswith(".") else f"./{theia_rel}"
    write("go.mod",
          f"module {module}\n\ngo {go}\n\nrequire (\n"
          f"\tgithub.com/perotheia/theia/go v0.0.0\n"
          f"\tgoogle.golang.org/protobuf {need['google.golang.org/protobuf']}\n)\n\n"
          f"require golang.org/x/sys {need['golang.org/x/sys']} // indirect\n\n"
          f"// The runtime comes with the framework, not from the network.\n"
          f"replace github.com/perotheia/theia/go => {rel}/go\n")
    write("go.sum", (theia_root / "go" / "go.sum").read_text())
    write("BUILD.bazel", 'exports_files(["go.mod"])\n')
    mod = ws / "MODULE.bazel"
    if "gazelle" not in mod.read_text():
        with mod.open("a") as f:
            f.write(_INIT_GO_MODULE_BAZEL)


def _init_package(ws: Path, theia_root: Path, name: str,
                  with_services: bool) -> int:
    """Scaffold the CWD as a ROS-style Theia PACKAGE repo (theia init --kind
    package). A package is a self-contained, independently-repo'd, composable
    unit — nodes + protocol + impl + its own probe test — that a workspace
    consumes. Everything is parameterized by `name` so the whole toolchain runs
    on a FRESH scaffold with zero edits:

        gen-fc-lib system/<name>/package.art --out src --ns ara::<name> → src/{lib,impl}
        gen-fc      system/<name>_tester/component.art --out apps → apps/ (gitignored)
        gen-manifest / serialize-manifest (from manifest/rig.py)
        theia install / theia start
        robot test/<name>.robot   (the probe drives the node's ctl in isolation)
    """
    slug = _py_ident_safe(name)
    Cls = "".join(p.capitalize() for p in name.replace("-", "_").split("_"))

    # Shared file-emission helpers (see _Scaffold); `_sub` is kind-specific.
    _sc = _Scaffold(ws)
    _write, _link, _sync_pin, created = (
        _sc.write, _sc.link, _sc.sync_pin, _sc.created)

    def _sub(t: str) -> str:
        return (t.replace("@NAME@", name).replace("@SLUG@", slug)
                 .replace("@CLS@", Cls).replace("@TIPC@", _default_pkg_tipc(name)))

    # NO framework symlinks. A package's .art never imports system.supervisor /
    # system.platform — the supervisor is a DEPLOY-time fabric (it forks + runs the
    # app), resolved from $THEIA_ROOT by `theia manifest`, not referenced from ART.
    # (--with-services still links system/services since the tester CAN import an
    # ARA service interface; only the never-referenced supervisor/platform go.)
    if with_services:
        _link("system/services", theia_root / "system" / "services")
        if (theia_root / "system" / "platform" / "msgs").exists():
            _link("system/platform/msgs", theia_root / "system" / "platform" / "msgs")

    # TWO packages, TWO dirs under system/ (FQN mirrors the dir 1:1 — no tautological
    # `packages/` prefix, no symlinks). This models the ROS import/link relationship
    # in ONE workspace, exactly as an EXTERNAL consumer would:
    #
    #   system/<name>/package.art          `package system.<name>` — the NODE
    #     → gen-fc-lib --out system/<name> → system/<name>/{lib,impl}
    #       (a linkable //system/<name>/lib:<name>_lib — its dir IS its bazel pkg).
    #
    #   system/<name>_tester/component.art `package system.<name>_tester` — the APP
    #     IMPORTS system.<name>.* and prototypes its node into a composition. gen-fc
    #     --kind fc --out apps emits apps/<Comp>/main that LINKS //system/<name>/lib
    #     (the imported node is NOT regenerated — cross-package link, the payoff).
    #
    # They MUST be separate dirs: the loader auto-merges a package.art+component.art
    # PAIR in one dir as ONE package (their `package` lines must match), so two
    # different packages can't share a dir.
    _write(f"system/{name}/package.art", _sub(_PKG_PACKAGE_ART))
    _write(f"system/{name}_tester/component.art", _sub(_PKG_COMPONENT_ART))
    # The whole-tree parse entry: `package system` at system/system.art, importing
    # ONLY system.<name>_tester.* (which transitively pulls system.<name>). NO
    # supervisor import — the aggregate parse validates the package tree, not deploy.
    _write("system/system.art", _sub(_PKG_SYSTEM_ART))

    # The generic rig (one machine, this package's app). Reuse the WORKSPACE rig
    # templates verbatim: the dev/test app is `package system.apps` → gen-manifest
    # emits manifest/apps/manifest.py exactly as a workspace does, so the same
    # guarded-import rig (labels + process names come from the generated manifest,
    # NOT hand-written) works unchanged. With --with-services it also folds in the
    # framework's ARA services manifest.
    # (The package's OWN generated impl goes to packages/<name>/{lib,impl} via
    #  `gen-fc-lib … --out packages/<name>`, matching the //packages/
    #  <name> bazel label the composition derives from `import packages.<name>.*`.)
    _write("manifest/__init__.py", "")
    _write("manifest/rig/__init__.py", "")
    _write("manifest/rig/rig.py",
           (_INIT_RIG_PY_SERVICES if with_services else _INIT_RIG_PY)
           .replace("@NAME@", name))
    # test/ — the probe RF suite: binds a client identity and calls the node's
    # ProbeCtl over TIPC (the port connector; NO ProbeDaemon node in the exe).
    _write(f"test/{name}.robot", _sub(_PKG_TEST_ROBOT))
    _write(f"test/{name}_lib.py", _sub(_PKG_TEST_LIB))

    # Build wiring vs the sibling @pero_theia (same as a workspace).
    try:
        theia_rel = os.path.relpath(theia_root, ws)
    except ValueError:
        theia_rel = str(theia_root)
    _write(".theia", f"THEIA_ROOT={theia_rel}\nname={name}\nkind=package\n")
    _write("MODULE.bazel", _INIT_MODULE_BAZEL.replace("@MODNAME@", slug)
                                             .replace("@THEIA_REL@", theia_rel))
    _write(".bazelrc", _INIT_BAZELRC)
    _sync_pin(".bazelversion", _read_or(theia_root / ".bazelversion", "9.1.0"))
    # The TESTER app's proto shims. In the two-package layout the runnable app is
    # system.@NAME@_tester (NOT system.apps), so its proto lands at
    # proto/system/@NAME@_tester/@NAME@_tester.proto. gen-fc writes that
    # .proto but NOT its nanopb genrule BUILD (fc-mode emits no proto BUILD), so the
    # scaffold supplies it here + the //proto:platform_protos aggregate that links
    # it. (The PACKAGE's own proto, system/@NAME@, gets a self-contained BUILD from
    # gen-fc-lib — no shim needed.) apps/__init__.py + deploy/ gitkeeps
    # + .mcp.json round out the workspace shape so dev-loop tooling works unchanged.
    _write("proto/BUILD.bazel", _sub(_PKG_PROTO_AGG))
    _write(f"proto/system/{name}_tester/BUILD.bazel", _sub(_PKG_TESTER_PROTO_BUILD))
    _write("apps/__init__.py", "")
    _write("deploy/registry/.gitkeep", "")
    _write("deploy/config/.gitkeep", "")
    _write(".mcp.json", _render_mcp_json(ws, theia_root))
    _write("local_setup.sh", _INIT_SETUP_LOCAL.replace("@NAME@", name))
    if (ws / "local_setup.sh").exists():
        (ws / "local_setup.sh").chmod(0o755)
    # apps/ + proto/ generated trees are GITIGNORED (gen-fc output, not source).
    _write(".gitignore", _sub(_PKG_GITIGNORE))
    _write("README.md", _sub(_PKG_README))

    flavour = "package (+services)" if with_services else "package"
    print(f"\ntheia init: scaffolded '{name}' {flavour} against {theia_root}",
          file=sys.stderr)
    for c in created:
        print(f"  + {c}", file=sys.stderr)
    print(_sub(_PKG_NEXT_STEPS), file=sys.stderr)
    return 0


def _default_pkg_tipc(name: str) -> str:
    """Default TIPC service type for a package scaffold's node, derived from the
    package NAME so two packages scaffolded on one host don't collide (they all
    used to get 0x800100F0, which also sits inside the framework services'
    0x8001xxxx range).

    Layout 0xD0HHHH01: 0xD0 = the app/user range (the workspace scaffold's node is
    0xD0010001), HHHH = a 16-bit CRC of the name, low byte = the node index (01
    for the scaffold's one node; add your next nodes as 02, 03, ...). HHHH skips
    0x0000 and 0x0001 so a package never lands on the workspace default's slot.
    Deterministic: re-running init yields the same address. Not a registry:
    `artheia check-addresses system/system.art` still validates a composed tree."""
    import zlib
    h = zlib.crc32(name.encode()) & 0xFFFF
    if h in (0x0000, 0x0001):
        h += 2
    return f"0x{0xD0000001 | (h << 8):08X}"


# The two role addresses of a plugin system: one TIPC type for the plugins' processes, one
# for their loadable nodes; the instance is the plugin's id in both.
_PLUGIN_NODE_TYPE = "0xD0500001"
_PLUGIN_VIEW_TYPE = "0xD0500002"


def _plugin_shared(sources: "list[Path]", ws: Path, slug: str, Cls: str):
    """What the --shared files bring into a plugin's model. ValueError when they cannot."""
    import re
    from types import SimpleNamespace
    packages, files, faces, nodes, imports = [], [], [], [], []
    for src in sources:
        if not src.is_file():
            raise ValueError(f"no such file: {src}")
        data = src.read_bytes()
        text = re.sub(r"//[^\n]*|/\*.*?\*/", "", data.decode(), flags=re.S)
        m = re.search(r"^\s*package\s+([\w.]+)", text, re.M)
        if not m:
            raise ValueError(f"{src} has no package line")
        package = m.group(1)
        if package == f"system.{slug}" or package in packages:
            raise ValueError(f"{src} is the package {package}, which "
                             + ("was given twice" if package in packages else "is the plugin's own"))
        packages.append(package)
        files.append((ws.joinpath(*package.split("."), "package.art"), data))
        imports += [(src, i) for i in re.findall(r"^\s*import\s+([\w.]+?)(?:\.\*)?\s*$", text, re.M)]
        faces += re.findall(r"\binterface\s+(senderReceiver|clientServer)\s+(\w+)", text)
        for part in re.split(r"(?m)^\s*(?=node\s)", text)[1:]:
            node = re.match(r"node\s+\w+\s+(\w+)", part)
            if node:
                nodes.append((node.group(1), re.findall(r"\bserver\s+(\w+)\s+provides\s+(\w+)", part)))
    for src, i in imports:
        if i not in packages:
            raise ValueError(f"{src} imports {i}: give its file too, with a --shared of its own")
    if not faces:
        raise ValueError("no interface in " + ", ".join(map(str, sources)))

    def snake(name: str) -> str:
        return re.sub(r"(?<=[a-z0-9])(?=[A-Z])", "_", name).lower()

    ports, clients, taken = "", {}, {"events", "calls"}
    for kind, name in faces:
        port = f"shared_{snake(name)}" if snake(name) in taken else snake(name)
        taken.add(port)
        if kind == "clientServer":
            clients[name] = port
            ports += f"\n        client {port} requires {name}"
        else:
            ports += f"\n        sender {port} provides {name}"
    peers = wires = ""
    for node, servers in nodes:
        mine = [(clients[face], port) for port, face in servers if face in clients]
        if mine:
            peers += f"\n    prototype {node} {snake(node)}"
            wires += "".join(f"\n    connect process.{c} to {snake(node)}.{s}" for c, s in mine)
    return SimpleNamespace(
        packages=packages, files=files, ports=ports, wiring=peers + wires,
        imports="\n" + "".join(f"import {p}.*\n" for p in packages),
        ignore="".join("/" + "/".join(p.split(".")) + "/\n" for p in packages),
        readme="".join(f"| `{f.relative_to(ws)}` | shared with others of the system. Not yours and not "
                       "committed: read anew from its source at every `theia init` "
                       "(`shared=` in `.theia`) |\n" for f, _ in files))


def _plugin_template(folder: Path, ws: Path, sub, values: "dict[str, str]"):
    """What the --template folder writes: [(path in ws, bytes, executable)]. ValueError when a
    file has a placeholder without a value, or a place that is not its own."""
    import re
    if not folder.is_dir():
        raise ValueError(f"no such folder: {folder}")

    def fill(text: str, src: Path) -> str:
        text = sub(text)
        for k, v in values.items():
            text = text.replace(f"@{k}@", v)
        left = sorted(set(re.findall(r"@([A-Z][A-Z0-9_]*)@", text)))
        if left:
            raise ValueError(f"{src}: no value for @{left[0]}@; give --set {left[0]}=...")
        return text

    out = {}
    for src in sorted(folder.rglob("*")):
        if not src.is_file() or "__pycache__" in src.parts:
            continue
        rel = fill(str(src.relative_to(folder)), src)
        # So that a BUILD file or a .gitignore does nothing in the folder it waits in.
        rel = os.path.normpath(rel[:-len(".tmpl")] if rel.endswith(".tmpl") else rel)
        if rel == ".theia" or rel.startswith("..") or os.path.isabs(rel):
            raise ValueError(f"{src} would be written to {rel}")
        if rel in out:
            raise ValueError(f"{src}: a second file for {rel}")
        data = src.read_bytes()
        try:
            data = fill(data.decode(), src).encode()
        except UnicodeDecodeError:
            pass                                    # a picture, a sound: as it is
        out[rel] = (data, bool(src.stat().st_mode & 0o100))
    if not out:
        raise ValueError(f"{folder} is empty")
    return [(rel, *what) for rel, what in out.items()]


def _init_plugin(ws: Path, theia_root: Path, name: str, args: list[str]) -> int:
    """Scaffold the CWD as a PLUGIN (theia init --kind plugin --name radio --id 20): a
    process of its own, <Name>Plugin, and a node, <Name>View, in a shared library that another
    process loads while it runs and unloads again (runtime NodeLibrary.hh).

        [--node-type 0x...] [--view-type 0x...]   the two role addresses of your system
        [--shared FILE.art]...   packages of your system that the plugin imports: what all
                              plugins tell and ask the processes they serve ("I am here", "my
                              state changed"), and those processes' nodes. The plugin's process
                              gets a client port for each clientServer interface in them, a
                              sender port for each senderReceiver interface, and the address of
                              each node that serves one of them. The files stay where they are:
                              .theia remembers them, and every run reads them anew.
        [--template DIR]      what else every plugin of your system has: each file in DIR is
                              written to the same place in the plugin, unless a file is there.
                              It comes before the scaffold's own file of that name. In paths and
                              texts these are filled in: @NAME@ (my_radio), @PACKAGE@ (my-radio),
                              @CLS@ (MyRadio), @ID@, @NTYPE@, @VTYPE@ (the role addresses). An
                              ending .tmpl is dropped.
        [--set KEY=VALUE]...  a placeholder of your own, @KEY@; or another @PACKAGE@
                              .theia remembers both options.

    Writes the model, the handlers and the build, then generates the rest, so that
    `bazel build //apps/...` works with no edit. What it wrote is yours: run it again after a
    change of the model, and only the generated part (lib/, main/, library/) is made anew."""
    import re
    opt = {a: args[i + 1] for i, a in enumerate(args[:-1]) if a.startswith("--")}
    slug = _py_ident_safe(name)
    Cls = "".join(p[:1].upper() + p[1:] for p in slug.split("_") if p)
    first = not (ws / "system" / slug / "package.art").exists()
    pid = opt.get("--id", "")
    if first and not (pid.isdigit() and 0 < int(pid) < 0x7fff):
        print("theia init: --kind plugin needs --id N, the plugin's number in its system "
              "(1..32766): the TIPC instance of both its nodes.", file=sys.stderr)
        return 2
    types = (opt.get("--node-type", _PLUGIN_NODE_TYPE), opt.get("--view-type", _PLUGIN_VIEW_TYPE))
    if not all(re.fullmatch(r"0x[0-9A-Fa-f]{8}", t) for t in types) or types[0].lower() == types[1].lower():
        print("theia init: --node-type and --view-type are two different TIPC types, like "
              f"{_PLUGIN_NODE_TYPE}.", file=sys.stderr)
        return 2

    # Relative to the workspace, so that .theia says the same on every machine.
    cwd = Path(os.environ.get("THEIA_INVOCATION_CWD", os.getcwd()))
    given = [os.path.relpath(cwd / args[i + 1], ws) for i, a in enumerate(args[:-1]) if a == "--shared"]
    if args[-1:] == ["--shared"]:
        print("theia init: --shared needs a file", file=sys.stderr)
        return 2
    marker = ws / ".theia"
    if not given and marker.is_file():
        given = [l[len("shared="):] for l in marker.read_text().splitlines() if l.startswith("shared=")]
    shared = None
    if given:
        try:
            shared = _plugin_shared([ws / g for g in given], ws, slug, Cls)
        except ValueError as e:
            print(f"theia init: --shared: {e}", file=sys.stderr)
            return 2

    # The template, and what its placeholders stand for.
    recorded = marker.read_text().splitlines() if marker.is_file() else []
    for flag in ("--template", "--set"):
        if args[-1:] == [flag]:
            print(f"theia init: {flag} needs a value", file=sys.stderr)
            return 2
    told = [args[i + 1] for i, a in enumerate(args[:-1]) if a == "--set"]
    bad = [t for t in told if not re.fullmatch(r"[A-Z][A-Z0-9_]*=[^\n]*", t)
           or t.split("=")[0] in ("NAME", "CLS", "ID", "NTYPE", "VTYPE")]
    if bad:
        print(f"theia init: --set {bad[0]}: KEY=VALUE, with a KEY in capitals that is not one of "
              "the scaffold's own", file=sys.stderr)
        return 2
    values = {"PACKAGE": slug.replace("_", "-")}
    kept_values = dict(t.split("=", 1) for t in
                       [l[len("set="):] for l in recorded if l.startswith("set=")] + told)
    values.update(kept_values)
    template = os.path.relpath(cwd / opt["--template"], ws) if "--template" in opt else next(
        (l[len("template="):] for l in recorded if l.startswith("template=")), "")
    if not first:       # the model says who the plugin is
        text = (ws / "system" / slug / "package.art").read_text()
        said = [re.search(rf"node\s+atomic\s+{Cls}{role}\b.*?type\s*=\s*(\w+)\s+instance\s*=\s*(\d+)",
                          text, re.S) for role in ("Plugin", "View")]
        if all(said):
            pid, types = said[0].group(2), tuple(m.group(1) for m in said)

    sc = _Scaffold(ws)

    def _sub(t: str) -> str:
        for k, v in (("@NAME@", slug), ("@CLS@", Cls), ("@ID@", pid),
                     ("@NTYPE@", types[0]), ("@VTYPE@", types[1]),
                     ("@IMPORT@", shared.imports if shared else ""),
                     ("@SHARED_PORTS@", shared.ports if shared else ""),
                     ("@SHARED_WIRING@", shared.wiring if shared else ""),
                     ("@SHARED_IGNORE@", shared.ignore if shared else ""),
                     ("@SHARED_README@", shared.readme if shared else "")):
            t = t.replace(k, v)
        return t

    extra_files = []
    if template and "--template" not in opt and not (ws / template).is_dir():
        # Everything it wrote is the plugin's own by now.
        print(f"theia init: the template {template} is not here; go on without it", file=sys.stderr)
    elif template:
        try:
            extra_files = _plugin_template(ws / template, ws, _sub, values)
        except ValueError as e:
            print(f"theia init: --template: {e}", file=sys.stderr)
            return 2

    if shared:
        for f, data in shared.files:
            f.parent.mkdir(parents=True, exist_ok=True)
            if not f.is_file() or f.read_bytes() != data:
                f.write_bytes(data)
                sc.created.append(str(f.relative_to(ws)))
        model = "" if first else (ws / "system" / slug / "package.art").read_text()
        if not first and any(f"import {p}." not in model for p in shared.packages):
            print(f"theia init: system/{slug}/ is yours and does not import all of "
                  f"{', '.join(shared.packages)} yet. In package.art:{shared.imports}"
                  f"in node {Cls}Plugin's ports:{shared.ports}"
                  + (f"\nin component.art, composition {Cls}Wiring:{shared.wiring}" if shared.wiring else "")
                  + f"\nand in .gitignore:\n{shared.ignore}", file=sys.stderr)
    for rel, data, executable in extra_files:
        if sc.write(rel, data) and executable:
            (ws / rel).chmod(0o755)
    sc.write(f"system/{slug}/package.art", _sub(_PLUGIN_PACKAGE_ART))
    sc.write(f"system/{slug}/component.art", _sub(_PLUGIN_COMPONENT_ART))
    lower, view = f"apps/{Cls}Plugin/impl/{Cls}Plugin", f"apps/{Cls}View/impl/{Cls}View"
    sc.write(f"{lower}_state.hh", _sub(_PLUGIN_LOWER_STATE))
    sc.write(f"{lower}_handlers.cc", _sub(_PLUGIN_LOWER_HANDLERS))
    sc.write(f"{view}_state.hh", _sub(_PLUGIN_VIEW_STATE))
    sc.write(f"{view}_handlers.cc", _sub(_PLUGIN_VIEW_HANDLERS))
    sc.write("proto/BUILD.bazel", _sub(_PLUGIN_PROTO_AGG))
    # gen-fc writes this one, and anew each time, because it begins like this.
    sc.write(f"proto/system/{slug}/BUILD.bazel", "# AUTO-GENERATED by `artheia gen-fc`\n")
    theia_rel = os.path.relpath(theia_root, ws)
    sc.write(".theia", f"THEIA_ROOT={theia_rel}\nname={slug}\nkind=plugin\n")
    kept = [l for l in marker.read_text().splitlines() if not l.startswith(("shared=", "template=", "set="))]
    now = "\n".join(kept + [f"shared={g}" for g in given] + [f"template={template}"] * bool(template)
                    + [f"set={k}={v}" for k, v in kept_values.items()]) + "\n"
    if now != marker.read_text():
        marker.write_text(now)
    sc.write("MODULE.bazel", _INIT_MODULE_BAZEL.replace("@MODNAME@", slug)
                                               .replace("@THEIA_REL@", theia_rel))
    sc.write(".bazelrc", _INIT_BAZELRC)
    sc.sync_pin(".bazelversion", _read_or(theia_root / ".bazelversion", "9.1.0"))
    sc.write("setup_local.sh", _INIT_SETUP_LOCAL.replace("@NAME@", slug))
    sc.write("test/try_plugin.py", _sub(_PLUGIN_TRY))
    sc.write(".gitignore", _sub(_PLUGIN_GITIGNORE))
    sc.write("README.md", _sub(_PLUGIN_README))

    # The generated part. gen-fc skips the impl files that are there.
    art = f"system/{slug}/component.art"
    for extra in (["--composition", f"{Cls}Plugin"],
                  ["--composition", f"{Cls}View", "--library"]):
        r = subprocess.run(["artheia", "gen-fc", art, "--out", "apps", "--proto-out", "proto",
                            *extra], cwd=ws, stdout=subprocess.DEVNULL)
        if r.returncode:
            print(f"theia init: `artheia gen-fc {art} {' '.join(extra)}` failed", file=sys.stderr)
            return r.returncode
    print(f"theia init: plugin '{slug}' " + ("scaffolded" if first else "generated anew")
          + f" against {theia_root}", file=sys.stderr)
    for c in sc.created:
        print(f"  + {c}", file=sys.stderr)
    print(_sub(_PLUGIN_NEXT), file=sys.stderr)
    return 0


def _init_lib(ws: Path, theia_root: Path, name: str) -> int:
    """Scaffold the CWD as a SELF-CONTAINED VENDORED lib repo (theia init --kind
    lib). Like a package (a node + protocol + impl), but it VENDORS the Theia
    runtime and compiles into a STANDALONE Bazel artifact — no @pero_theia
    workspace dep — for an isolated target build. `gen-fc-lib --vendored` emits
    runtime/ + generated/ + a root BUILD.bazel; the app owns its own main (see
    main.example.cc). Everything is parameterized by `name` so a FRESH scaffold
    builds with zero edits:

        artheia gen-fc-lib --vendored system/<name>/package.art --out .
        bazel build //:<name>_impl
    """
    slug = _py_ident_safe(name)
    Cls = "".join(p.capitalize() for p in name.replace("-", "_").split("_"))

    # Shared file-emission helpers (see _Scaffold); `_sub` is kind-specific. A lib
    # plants no framework symlinks, so `.link` is unused here.
    _sc = _Scaffold(ws)
    _write, _sync_pin, created = _sc.write, _sc.sync_pin, _sc.created

    def _sub(t: str) -> str:
        return (t.replace("@NAME@", name).replace("@SLUG@", slug)
                 .replace("@CLS@", Cls).replace("@TIPC@", _default_pkg_tipc(name)))

    # The node package + the aggregate. gen-fc-lib --vendored runs on the
    # package.art directly (a bare node package needs no composition — generate_lib
    # emits all its nodes), keeping ONE package name (system.<name>) so the node's
    # codecs and its proto agree (a separate _lib composition in a DIFFERENT package
    # would diverge the codec/proto naming).
    _write(f"system/{name}/package.art", _sub(_PKG_PACKAGE_ART))
    _write("system/system.art", _sub(_LIB_SYSTEM_ART))

    # Build wiring — VENDORED: NO @pero_theia dep (the runtime is vendored under
    # runtime/ by gen-fc-lib --vendored). Only rules_cc + host nanopb (via the
    # .bazelrc -I copt). .bazelversion MUST match the framework (an incompatible
    # bazel can't load the vendored runtime's toolchain configs — the classic
    # `name 'set' is not defined` in rules_cc).
    _write(".theia", f"THEIA_ROOT={os.path.relpath(theia_root, ws)}\n"
                     f"name={name}\nkind=lib\n")
    _write("MODULE.bazel", _sub(_LIB_MODULE_BAZEL))
    # Without Theia's module there is no pinned nanopb: the host's, in either of its places.
    _write(".bazelrc", _INIT_BAZELRC + "build --copt=-I/usr/include/nanopb\n")
    _sync_pin(".bazelversion", _read_or(theia_root / ".bazelversion", "9.1.0"))
    _write(".mcp.json", _render_mcp_json(ws, theia_root))
    _write("local_setup.sh", _INIT_SETUP_LOCAL.replace("@NAME@", name))
    if (ws / "local_setup.sh").exists():
        (ws / "local_setup.sh").chmod(0o755)
    # The vendored codegen (runtime/ generated/ lib/ impl/ BUILD.bazel + the app
    # proto) is gen-fc-lib output — gitignored (regenerated), except the write-once
    # impl bodies. Standard scaffold gitignore is close enough; keep it simple.
    _write(".gitignore", _sub(_LIB_GITIGNORE))
    _write("README.md", _sub(_LIB_README))

    print(f"\ntheia init: scaffolded '{name}' vendored lib against {theia_root}",
          file=sys.stderr)
    for c in created:
        print(f"  + {c}", file=sys.stderr)
    print(_sub(_LIB_NEXT_STEPS), file=sys.stderr)
    return 0


_INIT_SYSTEM_ART = '''\
// @NAME@ — Theia consuming-workspace aggregator. `theia manifest` walks this file.
//
// It imports ONLY this workspace's own app package (system/@NAME@). The supervisor
// is a DEPLOY-time fabric — `theia manifest`/`install` stage it from the fixed
// framework target (//platform/supervisor/main:supervisor, $THEIA_ROOT), NOT from
// ART — so there is no system.supervisor import and no system/{platform,supervisor}
// symlink in a bare workspace.
//
// EMPTY-workspace shape: an empty Applications cluster. Add your app by declaring a
// `composition` in system/@NAME@/component.art and `cluster Applications { composition
// <Yours> <id> }` — it flows here via the import below, no edit needed.

package system

import system.@NAME@.*       // THIS workspace's app package (system/@NAME@, real dir)

cluster Applications { }     // empty until you add a composition in system/@NAME@/
'''

_INIT_APPS_PACKAGE_ART = '''\
// @NAME@ — messages + interfaces + node(s) for this workspace's application (the
// SWP named @NAME@). The package is `system.@NAME@`, sourced at system/@NAME@/
// (FQN ↔ dir 1:1). You EDIT this file: add your messages/interfaces/nodes.
//
// It ships ONE placeholder node (@CLS@Node) so the toolchain runs end to end on a
// fresh scaffold — parse → gen-fc → build → install → start a real supervised
// node. Rename it, add ports/messages, or add more nodes as your app grows.

package system.@NAME@

message @CLS@Empty { }

// A tiny request/reply surface so the node has something to serve (and so a probe
// / `theia call` can poke it). Replace with your real interface.
interface clientServer @CLS@CtlIf {
    operation Ping(in p: @CLS@Empty) returns @CLS@Empty
}

// The app's node. tipc 0xD0010001 (pick your own range as you add nodes). A
// GenServer serving @CLS@CtlIf; the impl body is the write-once
// apps/@CLS@/impl/@CLS@Node_handlers.cc after gen-fc.
node atomic @CLS@Node {
    tipc type=0xD0010001 instance=0
    reporting = true
    tag = "@CLS@"
    ports {
        server ctl provides @CLS@CtlIf
    }
}
'''

_INIT_APPS_COMPONENT_ART = '''\
// @NAME@ — composition + cluster wiring for this workspace's app (SWP @NAME@).
//
// It ships ONE composition (@CLS@) prototyping the placeholder @CLS@Node, and the
// `cluster Applications` member that deploys it — so `gen-fc … --out
// apps` emits apps/@CLS@/main (→ //apps/@CLS@/main), and manifest/install/start run
// a real supervised node on a fresh scaffold.
//
// To add another app: declare a node in package.art, then here:
//   composition MyApp   { prototype MyNode my_node }
//   cluster Applications { composition MyApp my_app }   (add the member)
// then re-run `artheia gen-fc system/@NAME@/component.art --out apps
// --proto-out proto` (--proto-out lands @NAME@.proto where proto/'s BUILD expects
// it) and `bazel build //apps/...` (compiles against @pero_theia).

package system.@NAME@

composition @CLS@ {
    prototype @CLS@Node @NAME@
}

cluster Applications {
    composition @CLS@ app
}
'''

_INIT_RIG_PY = '''\
"""@NAME@ BOOTSTRAP rig — one machine ("central") running this workspace's apps.

The smoke-test target for a FRESH workspace: it lets `theia manifest @NAME@
&& theia install && theia start` run before you have any real deploy targets,
so you can verify the toolchain end to end on a clean scaffold. Addressed as
`bootstrap` because it lives at manifest/@NAME@/rig.py (manifest.<target>.rig);
the real per-target rigs (manifest/single/rig.py, …) come later and sit beside
it, never replacing it.

A :class:`DeploymentLayer` on the orthogonal-ARA engine
(:mod:`artheia.manifest.deployment`). It combines the workspace's generated
apps manifest (the BASE — open machines) with a deploy delta: one machine and
every process bound to it. `theia manifest @NAME@` reads the RIG export.

The apps manifest is gen-manifest output. Until you run it the import fails, so
it is guarded — a fresh workspace resolves to an EMPTY deployment (one machine,
no processes), which is enough to verify the toolchain. As you add compositions
to system/@NAME@/component.art and regenerate (`artheia gen-manifest
system/@NAME@/component.art manifest/@NAME@/manifest.py`), the processes +
applications flow in automatically.

See the rig guide: https://github.com/perotheia/perotheia-skills/blob/main/skills/theia/rig/GUIDE.md
"""
from __future__ import annotations

from artheia.manifest.algebra import Append, Explicit
from artheia.manifest.deployment import (
    ApplicationLayer,
    ApplicationSetLayer,
    DeploymentLayer,
    ExecutionLayer,
    MachineLayer,
    MachineSetLayer,
    ProcessLayer,
)

# The generated apps manifest (a base DeploymentLayer with machines left open).
# Not present until the first `gen-manifest` — guard the import so a fresh
# workspace still imports + serializes (an empty deployment).
try:
    from manifest.@NAME@.manifest import DEPLOYMENT as _APPS
except Exception:               # not generated yet → empty workspace
    _APPS = DeploymentLayer()

# Every process + application the apps base declares (bind each to the one
# machine below). The base's application(s) come from gen-manifest, named after
# the composition's package (e.g. `sanity_tester`), NOT a fixed "apps" — so bind
# host_machine onto EACH by name rather than appending a hardcoded app (which
# would leave the real one host-less and add an empty duplicate).
from artheia.manifest.deployment import _members as _set_members
_PROCESS_NAMES = sorted(p.name for p in _set_members(_APPS.execution.processes))
_APP_NAMES = sorted(a.name for a in _set_members(_APPS.applications.applications))

# The deploy delta: one machine "central"; every app process + application bound
# to it. Combined onto the apps base. If the base declares no application yet
# (empty workspace), fall back to a single "apps" AA so the bootstrap still runs.
RIG = _APPS.combine(DeploymentLayer(
    machines=MachineSetLayer(machines={
        MachineLayer(name="central", arch=Explicit("x86_64"),
                     cores={0, 1, 2, 3}, machine_states={"Startup", "Running"}),
    }),
    execution=ExecutionLayer(processes={
        Append(ProcessLayer(name=n, machine=Explicit("central")))
        for n in _PROCESS_NAMES
    }),
    applications=ApplicationSetLayer(applications={
        Append(ApplicationLayer(name=a, host_machine=Explicit("central")))
        for a in (_APP_NAMES or ["apps"])
    }),
))

# Optional supervisor sidecar (gen-manifest writes manifest/@NAME@/executor.py).
# serialize-manifest reads SUPERVISORS off this module if present.
try:
    from manifest.@NAME@.executor import SUPERVISORS
except Exception:
    SUPERVISORS = []

# Per-process node/module metadata for the executor.json worker leaves.
# gen-manifest emits PROCESS_NODES onto manifest.@NAME@.manifest.
try:
    from manifest.@NAME@.manifest import PROCESS_NODES
except Exception:
    PROCESS_NODES = {}

# Static params defaults (params{} declared in .art) for config/<fc>.json.
try:
    from manifest.@NAME@.manifest import PROCESS_PARAMS
except Exception:
    PROCESS_PARAMS = {}

# Etcd config-defaults (config{} declared values + digest) for first-boot seed.
try:
    from manifest.@NAME@.manifest import PROCESS_CONFIG_DEFAULTS
except Exception:
    PROCESS_CONFIG_DEFAULTS = {}
'''

_INIT_GO_MODULE_BAZEL = '''
# Go apps (artheia gen-go). The Go SDK is downloaded when a Go target is built; the
# versions of the Go modules come from go.mod.
bazel_dep(name = "rules_go", version = "0.66.0")
bazel_dep(name = "gazelle", version = "0.55.0")

go_deps = use_extension("@gazelle//:extensions.bzl", "go_deps")
go_deps.from_file(go_mod = "//:go.mod")
use_repo(go_deps, "org_golang_google_protobuf")
'''

# --- --with-services variants ---------------------------------------------

_INIT_SYSTEM_ART_SERVICES = '''\
// @NAME@ — Theia consuming-workspace aggregator (WITH the ARA services).
//
// Imports the platform services (com / log / per / sm / ucm / shwa) + the
// supervisor + THIS workspace's app package. `theia start` brings the full
// service tree up under the supervisor; add your apps under apps/.

package system

import system.services.*     // the ARA platform FCs (system/services → framework)
import system.supervisor.*   // the OTP-style supervisor (the runtime fabric)
import system.@NAME@.*       // THIS workspace's app package (system/@NAME@, real dir)

// --- forward-decl: the clusters this workspace deploys --------------------
cluster Services     { }     // the platform FCs (materialized from the import)
cluster Applications { }     // empty until you add a composition in apps/

composition Supervisor { }

// --- this workspace's deployment ------------------------------------------
cluster Platform {
    composition Supervisor  sup
}
'''

_INIT_RIG_PY_SERVICES = '''\
"""@NAME@ BOOTSTRAP rig — one machine: the ARA services + this workspace's apps.

The smoke-test target for a fresh WITH-SERVICES workspace, addressed as
`bootstrap` (manifest/@NAME@/rig.py): `theia manifest @NAME@ && theia
install && theia start` verifies the toolchain before real deploy targets exist.

A :class:`DeploymentLayer` (orthogonal-ARA engine) built by combining the
framework's services manifest (the full FC set: com/log/per/sm/ucm/shwa…) with
this workspace's generated apps manifest, then a deploy delta binding everything
to one machine ("central"). `theia install` builds the FC binaries + the
supervisor; `theia start` runs the whole service tree with your apps under it.

As you add compositions to system/@NAME@/component.art and regenerate
(`artheia gen-manifest system/@NAME@/component.art manifest/@NAME@/manifest.py`),
the app processes + applications flow in automatically.

See the rig guide: https://github.com/perotheia/perotheia-skills/blob/main/skills/theia/rig/GUIDE.md
"""
from __future__ import annotations

import importlib.util as _ilu
import os as _os
import sys as _sys

from artheia.manifest.algebra import Append, Explicit
from artheia.manifest.deployment import (
    ApplicationLayer,
    ApplicationSetLayer,
    DeploymentLayer,
    ExecutionLayer,
    MachineLayer,
    MachineSetLayer,
    ProcessLayer,
    _members as _set_members,
)


def _load_services_manifest(mod):
    """Load the framework's services manifest module (``manifest.py`` /
    ``executor.py``) by PATH from $THEIA_ROOT/manifest/services/ — NOT via a
    generic top-level ``manifest`` package on PYTHONPATH. The framework ships
    this tree at /opt/theia/manifest (or the source checkout's manifest/), so
    nothing pollutes the user's global import namespace. Returns the module, or
    None if the framework has no services manifest (a bare, no-services rig)."""
    root = _os.environ.get("THEIA_ROOT")
    if not root:
        return None
    path = _os.path.join(root, "manifest", "services", mod + ".py")
    if not _os.path.isfile(path):
        return None
    name = "_theia_services_" + mod
    spec = _ilu.spec_from_file_location(name, path)
    m = _ilu.module_from_spec(spec)
    _sys.modules[name] = m
    spec.loader.exec_module(m)
    return m


_svc_manifest = _load_services_manifest("manifest")
_svc_executor = _load_services_manifest("executor")

# The framework's ARA services manifest (a base DeploymentLayer, machines open).
_SERVICES = _svc_manifest.DEPLOYMENT if _svc_manifest else DeploymentLayer()

# This workspace's generated apps manifest (empty until you add apps). Guarded:
# a fresh workspace has no manifest/@NAME@/manifest.py yet → services-only.
# manifest.@NAME@ is the WORKSPACE's own package (this dir is on sys.path when the
# rig runs), so a plain import is correct — no global-namespace concern.
try:
    from manifest.@NAME@.manifest import DEPLOYMENT as _APPS
except Exception:               # not generated yet → services-only
    _APPS = DeploymentLayer()

# The assembled base: services ⊕ apps (machines still open).
_BASE = _SERVICES.combine(_APPS)
_PROCESS_NAMES = sorted(p.name for p in _set_members(_BASE.execution.processes))
# Every application the base declares (platform "services" AA + the app AA, which
# gen-manifest names after the composition's package, e.g. `sanity_tester`). Bind
# host_machine onto EACH by name — don't hardcode "apps" (would leave the real
# app AA host-less). "services" is always present (from the framework manifest).
_APP_NAMES = sorted(a.name for a in _set_members(_BASE.applications.applications))

# The deploy delta: one machine "central"; every process + application bound to it.
RIG = _BASE.combine(DeploymentLayer(
    machines=MachineSetLayer(machines={
        MachineLayer(name="central", arch=Explicit("x86_64"),
                     cores={0, 1, 2, 3}, machine_states={"Startup", "Running"}),
    }),
    execution=ExecutionLayer(processes={
        Append(ProcessLayer(name=n, machine=Explicit("central")))
        for n in _PROCESS_NAMES
    }),
    applications=ApplicationSetLayer(applications={
        Append(ApplicationLayer(name=a, host_machine=Explicit("central")))
        for a in (_APP_NAMES or ["services", "apps"])
    }),
))

# Merged supervisor sidecar (services + apps executor trees under one root).
# Read by serialize-manifest off this module if present.
try:
    from artheia.manifest.supervisor import RestartStrategy, SupervisorNode
    _SVC_SUP = _svc_executor.SUPERVISORS if _svc_executor else []
    try:
        from manifest.@NAME@.executor import SUPERVISORS as _APP_SUP
    except Exception:
        _APP_SUP = []
    _SUBTREES = [n for n in (_SVC_SUP + _APP_SUP) if n.name != "root"]
    SUPERVISORS = [
        SupervisorNode(name="root", strategy=RestartStrategy.ONE_FOR_ALL,
                       children=[n.name for n in _SUBTREES]),
        *_SUBTREES,
    ]
except Exception:
    SUPERVISORS = []

# Merged per-process node/module metadata (services ⊕ apps) for the
# executor.json worker leaves.
try:
    _SVC_NODES = _svc_manifest.PROCESS_NODES if _svc_manifest else {}
    try:
        from manifest.@NAME@.manifest import PROCESS_NODES as _APP_NODES
    except Exception:
        _APP_NODES = {}
    PROCESS_NODES = {**_SVC_NODES, **_APP_NODES}
except Exception:
    PROCESS_NODES = {}

# Static params defaults (services ⊕ apps) for config/<fc>.json.
try:
    _SVC_PARAMS = _svc_manifest.PROCESS_PARAMS if _svc_manifest else {}
    try:
        from manifest.@NAME@.manifest import PROCESS_PARAMS as _APP_PARAMS
    except Exception:
        _APP_PARAMS = {}
    PROCESS_PARAMS = {**_SVC_PARAMS, **_APP_PARAMS}
except Exception:
    PROCESS_PARAMS = {}

# Etcd config-defaults (services ⊕ apps) for first-boot seed.
try:
    _SVC_CD = _svc_manifest.PROCESS_CONFIG_DEFAULTS if _svc_manifest else {}
    try:
        from manifest.@NAME@.manifest import PROCESS_CONFIG_DEFAULTS as _APP_CD
    except Exception:
        _APP_CD = {}
    PROCESS_CONFIG_DEFAULTS = {**_SVC_CD, **_APP_CD}
except Exception:
    PROCESS_CONFIG_DEFAULTS = {}
'''

# setup_local.sh — the per-workspace activation shim (theia init writes it).
#
# Source THIS from anywhere (`source /path/to/@NAME@/setup_local.sh`) — it knows
# its OWN location (the workspace root), so THEIA_WORKSPACE is always THIS dir,
# not $PWD-at-source-time (the fragile part of sourcing env.sh directly). It:
#   1. resolves its own dir   → THEIA_WORKSPACE
#   2. finds the framework    → from .theia's THEIA_ROOT (source checkout) or
#                               /opt/theia (the installed deb)
#   3. sources it             → $THEIA_ROOT/env.sh | /opt/theia/setup.sh
#   4. RE-pins THEIA_WORKSPACE → this dir (the framework activation may have set
#                               it to $PWD; we override with the authoritative one)
# Idempotent + relocatable: re-sourcing is safe; moving the ws+theia pair keeps
# working (THEIA_ROOT in .theia is relative when they share a prefix).
# .mcp.json — MCP servers for a Claude Code session in THIS consuming workspace.
# @THEIA_ROOT@ is the installed framework prefix (/opt/theia from the deb, or a
# source checkout). artheia + rf-theia run from the workspace .venv (pip-installed
# there); the theia dev-loop server + work-with-me ship under $THEIA_ROOT. Each
# server is launched with cwd = this workspace (Claude Code runs the command from
# the .mcp.json dir), so `.venv/bin/python` + THEIA_INVOCATION_CWD resolve here.
_INIT_MCP_JSON = '''\
{
  "mcpServers": {
    "artheia": {
      "type": "stdio",
      "command": "@PY@",
      "args": ["-m", "artheia.adapters.mcp_server"]
    },
    "theia": {
      "type": "stdio",
      "command": "@PY@",
      "args": ["@THEIA_ROOT@/tools/theia_mcp.py"],
      "env": { "PYTHONPATH": "@THEIA_ROOT@/tools" }
    },
    "rf-theia": {
      "type": "stdio",
      "command": "@PY@",
      "args": ["-m", "rf_theia.adapters.mcp_server"]
    },
    "work-with-me": {
      "type": "stdio",
      "command": "@PY@",
      "args": ["@THEIA_ROOT@/contrib/skills/work-with-me/server.py"]
    }
  }
}
'''


_INIT_GITIGNORE = '''\
# GENERATED / host-local trees (theia manifest / install / bazel) — never committed.
/bazel-*
MODULE.bazel.lock
/install/
# dist/manifest/ is re-serialized from the rig by every `theia manifest`.
/dist/
# Dev mTLS cert set (PRIVATE keys) generated by `theia manifest`, and the SWP
# signing keys (`theia cert generate`).
/deploy/certs/
/deploy/signing/
__pycache__/
*.pyc
'''


def _render_mcp_json(ws: Path, theia_root: Path) -> str:
    """The workspace .mcp.json. Paths are RELATIVE to the workspace (the MCP
    servers launch with cwd = the workspace) so the ws+framework pair stays
    relocatable. Interpreter: a SOURCE checkout's framework venv (a consuming
    workspace borrows it — see env.sh), else the workspace's own .venv (the deb
    flow: `pip install --no-index --find-links /opt/theia/wheels ...`)."""
    try:
        root = os.path.relpath(theia_root, ws)
    except ValueError:
        root = str(theia_root)
    fw_py = theia_root / ".venv" / "bin" / "python"
    py = f"{root}/.venv/bin/python" if fw_py.exists() else ".venv/bin/python"
    return _INIT_MCP_JSON.replace("@THEIA_ROOT@", root).replace("@PY@", py)


_INIT_SETUP_LOCAL = '''\
#!/bin/sh
# AUTO-GENERATED by `theia init` for the @NAME@ workspace. Source from anywhere:
#   source /path/to/@NAME@/setup_local.sh
# It activates the framework AND pins THEIA_WORKSPACE to this dir.

# 1. This script's dir = the workspace root (works under bash + zsh + sh).
if [ -n "${ZSH_VERSION:-}" ]; then _src="${(%):-%x}"; else _src="${BASH_SOURCE[0]:-$0}"; fi
_THEIA_WS="$(cd "$(dirname "$_src")" && pwd)"

# 2. Find the framework: .theia records THEIA_ROOT (relative to the ws, or abs);
#    fall back to the installed deb prefix.
_THEIA_ROOT=""
if [ -f "$_THEIA_WS/.theia" ]; then
    _rec="$(sed -n 's/^THEIA_ROOT=//p' "$_THEIA_WS/.theia" | head -1)"
    case "$_rec" in
        /*) _THEIA_ROOT="$_rec" ;;                       # absolute
        ?*) _THEIA_ROOT="$(cd "$_THEIA_WS/$_rec" 2>/dev/null && pwd)" ;;  # relative to ws
    esac
fi
[ -z "$_THEIA_ROOT" ] && [ -d /opt/theia ] && _THEIA_ROOT=/opt/theia

# 3. Source the framework activation (env.sh for a source checkout; setup.sh for
#    the deb). Quietly skip if neither is present (caller sees the unset vars).
if [ -f "$_THEIA_ROOT/env.sh" ]; then
    . "$_THEIA_ROOT/env.sh"
elif [ -f "$_THEIA_ROOT/setup.sh" ]; then
    . "$_THEIA_ROOT/setup.sh"
else
    echo "setup_local.sh: framework not found (THEIA_ROOT='$_THEIA_ROOT') — " \\
         "set it in .theia or install /opt/theia" >&2
fi

# 4. Authoritative THEIA_WORKSPACE = this dir (override whatever step 3 set from
#    $PWD). Deploy tooling reads $THEIA_WORKSPACE/deploy/{registry,config}/.
export THEIA_WORKSPACE="$_THEIA_WS"
'''


_INIT_README = '''\
# @NAME@ — Theia consuming workspace

Built against a SIBLING Theia source checkout (THEIA_ROOT=@THEIA_ROOT@),
not vendored. A bare workspace plants NO framework symlinks — system.art imports
only system.apps.*, and the supervisor is staged from $THEIA_ROOT at manifest/
install time. Only `--with-services` symlinks the framework .art it imports
(system/{platform/runtime,supervisor,services}).

```sh
source @THEIA_ROOT@/env.sh       # activate the sibling framework checkout:
                                 # THEIA_ROOT + its .venv + `theia`/`tdb` on PATH,
                                 # THEIA_WORKSPACE=this dir
theia init                       # (already run — scaffolded this dir)
# link your app/gateway spec, import it in system/system.art, then:
theia manifest
theia install
theia start && tdb ps
```

When Theia ships as a deb, swap the sibling source checkout for the installed
prefix: `source /opt/theia/setup.sh` (THEIA_ROOT=/opt/theia) — the symlinks +
rig stay the same. (env.sh is the source-checkout activation; setup.sh ships
only inside the deb.)
'''

# ── Bazel-module scaffold (the workspace builds its OWN app C++) ────────────

_INIT_MODULE_BAZEL = '''\
# @MODNAME@ — a Theia consuming workspace's Bazel module. Builds this workspace's
# OWN app C++ (apps/<App>/...) against the sibling Theia source tree, consumed as
# the `pero_theia` module via local_path_override (the consuming-workspace pattern). The
# gen-fc BUILD files reference //platform/runtime, //proto,
# //platform/supervisor/tombstone — resolved by the alias shims under platform/
# that forward to @pero_theia//... (the app's OWN proto under proto/system/apps
# builds locally).
module(name = "@MODNAME@", version = "0.1.0")

bazel_dep(name = "platforms", version = "0.0.11")
bazel_dep(name = "rules_cc", version = "0.2.17")
bazel_dep(name = "rules_pkg", version = "1.1.0")
bazel_dep(name = "rules_python", version = "1.7.0")

# The Theia source tree — the runtime/supervisor/proto labels the apps compile
# against. Sibling checkout ($THEIA_ROOT); swap for /opt/theia once Theia is a deb.
bazel_dep(name = "pero_theia", version = "0.1.0")
local_path_override(module_name = "pero_theia", path = "@THEIA_REL@")
'''

_INIT_BAZELRC = '''\
# Consuming-workspace Bazel config (mirrors the framework, host-only).
build --enable_bzlmod
build --incompatible_enable_cc_toolchain_resolution
build --action_env=PATH
# OPTIMIZED by default. Bazel's stock `fastbuild` is -O0 — unsafe for real-time
# nodes (observed: a 20 Hz feed vs ~4 Hz -O0 planning → the brake landed late).
# Keep frame pointers so libtombstone backtraces stay walkable at -O2. Debug
# builds are explicit: `bazel build -c dbg //...`.
build -c opt
build --copt=-fno-omit-frame-pointer
build:linux --cpu=k8
build:linux --compiler=gcc
build --config=linux
'''

_INIT_PROTO_AGG = '''\
# //proto:platform_protos — the nanopb wire types the gen-fc lib links. This
# workspace builds its OWN app proto (system/@NAME@, nanopb-compiled below) + pulls
# the runtime control proto from @pero_theia. (The framework aggregates all the
# FC protos under //platform/proto; a consuming workspace only needs its own app
# proto + the runtime one — the lib #includes "system/@NAME@/@NAME@.pb.h". The app
# proto lives under proto/, never mixed with the framework's platform/proto/.)
load("@rules_cc//cc:defs.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

cc_library(
    name = "platform_protos",
    srcs = ["//proto/system/@NAME@:@NAME@_pb_c"],
    hdrs = ["//proto/system/@NAME@:@NAME@_pb_h"],
    includes = ["."],   # callers #include "system/@NAME@/@NAME@.pb.h"
    copts = ["-fPIC"],
    deps = ["@pero_theia//platform/runtime:runtime_proto_cc"],
)
'''

_INIT_APPS_PROTO_BUILD = '''\
# nanopb sources for the system.@NAME@ package. gen-fc (--proto-out proto)
# writes @NAME@.proto AND @NAME@.options here (it auto-pins every string/bytes field
# to a fixed char[]; override per field with an .art `[max_size:N]`). Both feed
# this genrule (.options auto-loaded by nanopb). .pb.{c,h} are BUILT, not committed.
load("@pero_theia//platform/runtime:nanopb.bzl", "nanopb_codec")

package(default_visibility = ["//visibility:public"])

nanopb_codec(
    name = "@NAME@_pb",
    options = "@NAME@.options" if glob(["@NAME@.options"], allow_empty = True) else None,
    proto = "@NAME@.proto",
)
filegroup(name = "@NAME@_pb_c", srcs = ["@NAME@.pb.c"])
filegroup(name = "@NAME@_pb_h", srcs = ["@NAME@.pb.h"])
filegroup(name = "@NAME@_proto", srcs = ["@NAME@.proto"])
'''

# ── package-flavour proto shims ─────────────────────────────────────────────
# A PACKAGE workspace has TWO proto trees (mirroring its two .art packages):
#   proto/system/@NAME@/          — the package's own messages. gen-fc-lib
#                                   package emits a SELF-CONTAINED BUILD there
#                                   (//proto/system/@NAME@:@NAME@_proto), so no
#                                   scaffold shim is needed for it.
#   proto/system/@NAME@_tester/   — the tester app's messages (its no-arg-op
#                                   request wrappers etc.). gen-fc
#                                   writes ONLY the .proto here (fc-mode emits no
#                                   proto BUILD), so the scaffold MUST provide the
#                                   nanopb genrule BUILD, exactly as a ws does for
#                                   system/apps. The aggregate //proto:platform_protos
#                                   the tester lib links points at THIS tree.
_PKG_PROTO_AGG = '''\
# //proto:platform_protos — the nanopb wire types the TESTER app lib links. The
# tester (system.@NAME@_tester) #includes "system/@NAME@_tester/@NAME@_tester.pb.h";
# this aggregate nanopb-compiles that proto (genrule below) + pulls the runtime
# control proto from @pero_theia. The PACKAGE's own proto (system/@NAME@) is a
# SEPARATE, self-contained target (//proto/system/@NAME@:@NAME@_proto) the tester
# lib links directly — not folded in here. Proto lives under proto/, never mixed
# with the framework's platform/proto/.
load("@rules_cc//cc:defs.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

cc_library(
    name = "platform_protos",
    srcs = ["//proto/system/@NAME@_tester:@NAME@_tester_pb_c"],
    hdrs = ["//proto/system/@NAME@_tester:@NAME@_tester_pb_h"],
    includes = ["."],   # callers #include "system/@NAME@_tester/@NAME@_tester.pb.h"
    copts = ["-fPIC"],
    deps = ["@pero_theia//platform/runtime:runtime_proto_cc"],
)
'''

_PKG_TESTER_PROTO_BUILD = '''\
# nanopb sources for the system.@NAME@_tester package (the tester app). gen-fc
# --kind fc (--proto-out proto) writes @NAME@_tester.proto AND @NAME@_tester.options
# here (auto-pins every string/bytes field to a fixed char[]; override per field
# with an .art `[max_size:N]`). Both feed this genrule (.options auto-loaded by
# nanopb). .pb.{c,h} are BUILT, not committed. fc-mode emits no proto BUILD, so
# this scaffold shim supplies it (the aggregate //proto:platform_protos links it).
load("@pero_theia//platform/runtime:nanopb.bzl", "nanopb_codec")

package(default_visibility = ["//visibility:public"])

nanopb_codec(
    name = "@NAME@_tester_pb",
    options = "@NAME@_tester.options" if glob(["@NAME@_tester.options"], allow_empty = True) else None,
    proto = "@NAME@_tester.proto",
)
filegroup(name = "@NAME@_tester_pb_c", srcs = ["@NAME@_tester.pb.c"])
filegroup(name = "@NAME@_tester_pb_h", srcs = ["@NAME@_tester.pb.h"])
filegroup(name = "@NAME@_tester_proto", srcs = ["@NAME@_tester.proto"])
'''


# ── theia init --kind package templates ─────────────────────────────────────
# A generic package: ONE real node (@CLS@Node) with a ProbeCtl the test drives,
# ONE composition that starts it, a forward-decl aggregator, a generic rig, and
# an RF probe test. @NAME@=name, @SLUG@=py-ident, @CLS@=CamelCase.

_PKG_PACKAGE_ART = '''\
// @NAME@ — a Theia PACKAGE: messages + interfaces + node(s), ONE linkable unit.
// `package system.@NAME@` — the FQN mirrors the dir (system/@NAME@/) 1:1, no
// tautological `packages/` prefix. Built ONCE as a lib via
//   artheia gen-fc-lib system/@NAME@/package.art --out src
// → src/{lib,impl} → //src/lib:@NAME@_lib. A composition (the tester below, or a
// real user workspace) IMPORTS system.@NAME@ and links that prebuilt lib.
//
// Edit this: add your messages, interfaces, and node ports. Multiple nodes are
// fine — they build as ONE package lib. The ProbeCtl below is the test surface:
// the RF probe (test/@NAME@.robot) calls Ping over TIPC to prove the node serves.

package system.@NAME@


message @CLS@Empty { }

message @CLS@Status {
    uint32 seq   = 1
    bool   ready = 2
}

// The test/probe surface: the RF suite binds a client and calls these over TIPC
// (the "node impersonated by a probe" — a port connector, no ProbeDaemon node in
// the executable). Ping proves the node is up + serving in isolation.
interface clientServer CtlIf {
    operation Ping(in p: @CLS@Empty) returns @CLS@Status
}

// The package's real node. tipc @TIPC@ (derived from the package name; keep
// your nodes in 0x....HHHH01..FF, or pick your own range). A GenServer
// serving CtlIf. Add real ports (senderReceiver streams, more ops) as your
// package grows; the impl handler lives in src/impl/@CLS@Ctrl_handlers.cc.
node atomic @CLS@Ctrl {
    tipc type=@TIPC@ instance=0
    reporting = true
    tag = "@CLS@"
    ports {
        server ctl provides CtlIf
    }
}
'''

_PKG_COMPONENT_ART = '''\
// @NAME@_tester — the dev/test app that assembles this package's node(s) into a
// runnable, in ISOLATION. It is a SEPARATE package (`package system.@NAME@_tester`,
// at system/@NAME@_tester/) that IMPORTS system.@NAME@ and prototypes its node —
// exactly how an EXTERNAL workspace consumes the package: the composition LINKS
// the prebuilt //src/lib:@NAME@_lib (the imported node is NOT regenerated). This
// in-repo tester proves the import/link path without a second repo.
//
// gen-fc on THIS file emits apps/@CLS@Tester/main (gitignored) that
// `theia install` stages + `theia start` runs; gen-manifest reads the cluster.
//
// ONE composition = one process. The RF probe (test/@NAME@.robot) is the test
// node — a port connector calling @CLS@Ctrl's CtlIf over TIPC, NOT a second
// composition and NOT a ProbeDaemon baked into the executable.

package system.@NAME@_tester

import system.@NAME@.*

composition @CLS@Tester {
    prototype @CLS@Ctrl @SLUG@
}

cluster @CLS@TesterRig {
    composition @CLS@Tester app
}
'''

_PKG_SYSTEM_ART = '''\
// @NAME@ — workspace aggregator: `artheia parse system/system.art` validates the
// whole package tree. `package system`, importing ONLY system.@NAME@_tester.*
// (which transitively pulls system.@NAME@). NO supervisor/platform import — the
// supervisor is a DEPLOY-time fabric resolved from $THEIA_ROOT by `theia
// manifest`, never referenced from ART. The tester's cluster (@CLS@TesterRig) is
// forward-declared here so the aggregate parse resolves before the C++ exists;
// its real body is in system/@NAME@_tester/component.art.

package system

import system.@NAME@_tester.*

extern cluster @CLS@TesterRig { }
'''


_PKG_TEST_ROBOT = '''\
*** Settings ***
Documentation     @NAME@ package probe — drives the live @CLS@Ctrl in isolation.
...
...               Runs the canonical Python probe (test/@NAME@_lib.py) which binds
...               a client identity via artheia.probe and calls @CLS@Ctrl's CtlIf
...               over TIPC (the "node impersonated by a probe" port connector). No
...               ProbeDaemon node in the executable — the probe IS the test agent.
...
...               Needs the node up (`theia start`); SKIPS cleanly otherwise.
Library           ${CURDIR}/@NAME@_lib.py

Force Tags        package-@NAME@    live    probe


*** Test Cases ***
@CLS@Ctrl Serves CtlIf Over TIPC
    [Documentation]    Ping the live node over TIPC; assert the call round-trips
    ...                (proves the cross-package link + wire). The node's `ready`
    ...                semantic is yours to implement in the handler.
    Require @CLS@Ctrl Listening
    Run @CLS@ Probe
'''

_PKG_TEST_LIB = '''\
"""Robot library: drive the @NAME@ package's @CLS@Ctrl via artheia.probe.

The probe binds a CLIENT identity and calls @CLS@Ctrl's CtlIf (Ping) over real
TIPC — the port connector that impersonates a peer, so the node is tested in
isolation with no ProbeDaemon node in the executable. Skips when the node isn't
bound (hermetic lane).
"""
from __future__ import annotations

import os
import sys
from pathlib import Path

from robot.api import logger
from robot.api.deco import keyword, library

# test/@NAME@_lib.py → package repo root.
_WS = Path(__file__).resolve().parents[1]
# @CLS@Ctrl's TIPC service type, read from the package's own .art so the probe
# follows the node when you change its address (no hardcoded constant).
def _node_tipc_type():
    import re
    src = (_WS / "system" / "@NAME@" / "package.art").read_text()
    m = re.search(r"node\s+\w+\s+@CLS@Ctrl\s*\{[^}]*?tipc\s+type=(0x[0-9A-Fa-f]+)",
                  src, re.S)
    return int(m.group(1), 16) if m else None


@library(scope="SUITE")
class @CLS@ProbeLib:
    ROBOT_LIBRARY_SCOPE = "SUITE"

    @keyword("Require @CLS@Ctrl Listening")
    def require_listening(self) -> None:
        import subprocess
        try:
            out = subprocess.run(["tipc", "nametable", "show"],
                                 capture_output=True, text=True, timeout=10).stdout
        except (FileNotFoundError, subprocess.SubprocessError):
            logger.info("`tipc` unavailable — deferring to the probe's own gate.")
            return
        node_type = _node_tipc_type()
        if node_type is None:
            logger.info("no tipc type found for @CLS@Ctrl in package.art — "
                        "deferring to the probe's own gate.")
            return
        if str(node_type) not in out:
            from robot.api import SkipExecution
            raise SkipExecution(
                "@CLS@Ctrl not bound (TIPC %s absent) — `theia start` first."
                % hex(node_type))

    @keyword("Run @CLS@ Probe")
    def run_probe(self) -> None:
        sys.path.insert(0, str(Path(_WS).parent))   # allow artheia on the venv
        sys.path.insert(0, str(_WS / ".." / "artheia"))
        from artheia.gen_server.probe import ArtheiaContext
        # Parse the PACKAGE .art (system/@NAME@/package.art) — @CLS@Ctrl is a real
        # NodeDecl there (tipc addr + CtlIf ports). The tester component.art only
        # PROTOTYPES it, so it has no NodeDecl for the probe's RemoteRef namespace.
        art = _WS / "system" / "@NAME@" / "package.art"
        proto = _WS / "proto"
        ctx = ArtheiaContext(str(art), proto_root=str(proto))
        # CRITICAL: bind the probe's OWN source at a UNIQUE instance, NOT @CLS@Ctrl's
        # declared instance (0). Without the override the probe IMPERSONATES the node
        # — it binds the SAME TIPC address the live @CLS@Ctrl mux listens on; TIPC
        # anycast then routes the probe's own connect onto ITS OWN socket, not the
        # node's mux, and the call times out. A pid-derived source instance (the
        # tdb_client trick) gives the probe a distinct address; replies route by TYPE.
        probe_inst = (os.getpid() & 0x7FFF) | 0x8000
        probe = ctx.probe("@CLS@Ctrl", instance=probe_inst).start()
        try:
            rep = probe.call("@CLS@Ctrl", "Ping")
            # REACHABILITY is what this test proves: a well-formed reply means the
            # probe's connect reached @CLS@Ctrl's mux over TIPC, the op dispatched,
            # and the reply routed back — i.e. the whole cross-package link + wire
            # works. A None reply = the call never round-tripped (the real failure).
            if rep is None:
                raise AssertionError(
                    "@CLS@Ctrl did not answer Ping — no reply round-tripped "
                    "(is the node bound + the mux pumping?)")
            # `ready` is the node's OWN semantic — the fresh scaffold's write-once
            # handler (src/impl/@CLS@Ctrl_handlers.cc) returns a zero @CLS@Status
            # (ready=false) until you implement it. So log it as a HINT, don't fail
            # the reachability test on the stub. Once you set ready=true in the
            # handler, flip this to an assertion for a real readiness gate.
            ready = getattr(rep, "ready", rep.get("ready") if isinstance(rep, dict)
                            else None)
            logger.info("@CLS@Ctrl Ping round-tripped; ready=%s "
                        "(implement handle_call to set it true)" % ready)
        finally:
            probe.stop()
'''

_PKG_GITIGNORE = '''\
# GENERATED trees (gen-fc / gen-manifest / install output — never committed).
# The scaffold's hand-written build shims + the WRITE-ONCE impl (handler bodies,
# state structs — user-owned after first emit) ARE committed, so they are
# re-included below and survive a fresh clone before any gen-fc.
#
# The tester app tree — pure codegen, regenerated every gen-fc.
/apps/*
!/apps/__init__.py
# The PACKAGE's generated tree lives under src/. Its lib/ + BUILD.bazel are pure
# codegen (regen every gen-fc-lib). Its impl/ is WRITE-ONCE — the
# user owns the handler bodies + state structs + that BUILD after first emit — so
# src/impl/ is TRACKED (re-included) while src/lib/ is ignored.
/src/lib/
!/src/impl/
# Proto: the .pb.{c,h} are BUILT by the nanopb genrule (never committed). The
# .proto/.options are codegen too, but the hand-written shim BUILDs + the package's
# self-contained proto BUILD are re-included so a fresh clone builds.
/proto/*
!/proto/BUILD.bazel
!/proto/system/
/proto/system/@NAME@_tester/*
!/proto/system/@NAME@_tester/BUILD.bazel
/proto/system/@NAME@/*
!/proto/system/@NAME@/BUILD.bazel
/install/
/dist/
/deploy/certs/
/deploy/signing/
MODULE.bazel.lock
/manifest/@NAME@/manifest.py
/manifest/@NAME@/executor.py
/bazel-*
__pycache__/
*.pyc
'''

_PKG_README = '''\
# @NAME@ — a Theia package

A composable Theia PACKAGE (nodes + protocol + impl) a workspace consumes.

## Dev/test loop (runs unmodified after `theia init --kind package`)

This repo holds TWO .art packages, modelling the ROS import/link relationship:

- `system/@NAME@/package.art` (`package system.@NAME@`) — the package: messages +
  interfaces + node(s), built ONCE into a linkable lib under `src/`.
- `system/@NAME@_tester/component.art` (`package system.@NAME@_tester`) — a dev/test
  app that IMPORTS `system.@NAME@` and prototypes its node, exactly as an external
  workspace would. It LINKS the prebuilt `//src/lib:@NAME@_lib` (the imported node
  is NOT regenerated) — this in-repo tester proves the cross-package link.

```sh
source local_setup.sh
# 1. the PACKAGE (node/lib) — system/@NAME@ source → src/{lib,impl}:
artheia gen-fc-lib system/@NAME@/package.art --out src --proto-out proto --ns ara::@NAME@
# 2. the TESTER app — imports system.@NAME@, links //src/lib:@NAME@_lib (apps/ gitignored):
artheia gen-fc      system/@NAME@_tester/component.art --out apps --proto-out proto
# 3. manifest + install + run:
artheia gen-manifest system/@NAME@_tester/component.art manifest/@NAME@/manifest.py
theia manifest rig && theia install rig && theia start
# 4. probe test the node in isolation:
robot test/@NAME@.robot
```

## Consuming this package from another workspace

Clone this repo next to your workspace and depend on its bazel module; its
library is `@@NAME@//src/lib:@NAME@_lib`. In your app's
`.art`:  `import system.@NAME@.*`  then prototype `@CLS@Ctrl` in a composition —
gen-fc links the prebuilt lib, it is never regenerated in your tree.
'''

_PKG_NEXT_STEPS = '''
Scaffold complete. The whole toolchain runs UNMODIFIED:
  source local_setup.sh
  # 1. the PACKAGE (node/lib) — system/@NAME@ source → src/{lib,impl}:
  artheia gen-fc-lib system/@NAME@/package.art --out src --proto-out proto --ns ara::@NAME@
  # 2. the TESTER app (imports system.@NAME@, links //src/lib:@NAME@_lib):
  artheia gen-fc      system/@NAME@_tester/component.art --out apps --proto-out proto
  artheia gen-manifest system/@NAME@_tester/component.art manifest/@NAME@/manifest.py
  theia manifest rig && theia install rig && theia start
  robot test/@NAME@.robot

Edit system/@NAME@/package.art (your nodes + protocol) +
src/impl/@CLS@Ctrl_handlers.cc (write-once, your bodies).
'''


# ── theia init --kind plugin templates ──────────────────────────────────────
_PLUGIN_PACKAGE_ART = '''\
// @NAME@ — a plugin: a process of its own (@CLS@Plugin) and a node that another process loads
// from a library while it runs (@CLS@View). They reach each other by address alone: one TIPC
// type for all plugins, one for all views, and the instance is the plugin's id in both.
//
// After a change here run `theia init --kind plugin --name @NAME@` again (README.md).

package system.@NAME@
@IMPORT@
message @CLS@Event     { uint32 seq }                       // the plugin tells
message @CLS@StatusReq { }                                  // the view asks
message @CLS@Status    { uint32 sent  uint32 listeners }

interface senderReceiver @CLS@Events { data @CLS@Event event }
interface clientServer   @CLS@Calls  { operation Status(in r: @CLS@StatusReq) returns @CLS@Status }

node atomic @CLS@Plugin {
    tipc type=@NTYPE@ instance=@ID@
    requires_timers
    reporting = true
    ports {
        sender events provides @CLS@Events
        server calls  provides @CLS@Calls@SHARED_PORTS@
    }
}

node atomic @CLS@View {
    tipc type=@VTYPE@ instance=@ID@
    reporting = true
    ports {
        receiver events requires @CLS@Events
        client   plugin requires @CLS@Calls
    }
}
'''

_PLUGIN_COMPONENT_ART = '''\
package system.@NAME@

composition @CLS@Plugin { prototype @CLS@Plugin @NAME@_plugin }    // a process
composition @CLS@View   { prototype @CLS@View   @NAME@_view }      // a library (gen-fc --library)

// Who talks to whom: gives the handlers their peers' addresses (lib/*_netgraph.hh). Not built.
composition @CLS@Wiring {
    prototype @CLS@Plugin process
    prototype @CLS@View   view@SHARED_WIRING@
    connect view.plugin to process.calls
}

// What is deployed. The view is not: the process that loads it is another system's.
cluster Applications { composition @CLS@Plugin @NAME@ }
'''

_PLUGIN_LOWER_STATE = '''\
// State of @CLS@Plugin. WRITE-ONCE, yours.
#pragma once
#include <cstdint>

namespace system_@NAME@ {

struct @CLS@PluginState {
    uint32_t sent = 0;
};

}  // namespace system_@NAME@
'''

_PLUGIN_LOWER_HANDLERS = '''\
// The plugin's process. WRITE-ONCE, yours: the declarations are in lib/@CLS@Plugin.hh.
#include "lib/@CLS@Plugin.hh"
#include "TimerService.hh"

#include <cstring>
#include <string>

namespace system_@NAME@ {

void @CLS@Plugin::init(@CLS@PluginState&) {
    // Who listens. A view that is loaded joins, one that is unloaded leaves, a process that
    // dies is taken out by the supervisor.
    pg_watch<@CLS@Event>([this] {
        log().info("listeners: " + std::to_string(pg_members<@CLS@Event>().size()));
    });
    ::theia::runtime::post_info(*this, "tick");
}

void @CLS@Plugin::handle_info(const char* info, @CLS@PluginState& s) {
    if (std::strcmp(info, "tick") != 0) return;
    if (!pg_members<@CLS@Event>().empty()) {
        @CLS@Event e{};
        e.seq = ++s.sent;
        broadcast_events_event(e);
    }
    ::theia::runtime::process_timers().send_after(500, *this, "tick");
}

@CLS@Status @CLS@Plugin::handle_call(const @CLS@StatusReq&, @CLS@PluginState& s) {
    @CLS@Status r{};
    r.sent = s.sent;
    r.listeners = static_cast<uint32_t>(pg_members<@CLS@Event>().size());
    return r;
}

}  // namespace system_@NAME@
'''

_PLUGIN_VIEW_STATE = '''\
// State of @CLS@View. WRITE-ONCE, yours.
#pragma once
#include "lib/@CLS@View_netgraph.hh"

#include <memory>

namespace system_@NAME@ {

struct @CLS@ViewState {
    std::unique_ptr<netgraph::@CLS@PluginRef> plugin;    // set while connected
};

}  // namespace system_@NAME@
'''

_PLUGIN_VIEW_HANDLERS = '''\
// The node that another process loads. WRITE-ONCE, yours: the declarations are in
// lib/@CLS@View.hh, what happens at the load and the unload in @CLS@View_library.hh.
#include "lib/@CLS@View.hh"

#include <cstring>
#include <string>

namespace system_@NAME@ {

namespace rt = ::theia::runtime;

void @CLS@View::init(@CLS@ViewState&) {
    pg_join<@CLS@Event>();
}

void @CLS@View::handle_cast(const @CLS@Event& e, @CLS@ViewState& s) {
    if (!s.plugin) {
        s.plugin = std::make_unique<netgraph::@CLS@PluginRef>();
        if (!s.plugin->connect_instance(tipc_instance(), 1000)) { s.plugin.reset(); return; }
        s.plugin->monitor(*this);
    }
    auto r = rt::call<@CLS@Status>(*s.plugin, @CLS@StatusReq{}, 0, 1000);
    if (r.tag != rt::CallTag::Reply) return;
    log().info("event " + std::to_string(e.seq) + "; the plugin says: sent " +
               std::to_string(r.reply.sent) + ", listeners " + std::to_string(r.reply.listeners));
}

void @CLS@View::handle_info(const char* info, @CLS@ViewState& s) {
    if (std::strncmp(info, "down:", 5) == 0) {      // the plugin's process went away
        log().info("the plugin is gone");
        s.plugin.reset();
    }
}

}  // namespace system_@NAME@
'''

_PLUGIN_PROTO_AGG = '''\
# //proto:platform_protos — this plugin's messages, for its process and for its library. Only
# the runtime's headers: a library must not hold a runtime of its own.
load("@rules_cc//cc:defs.bzl", "cc_library")

package(default_visibility = ["//visibility:public"])

cc_library(
    name = "platform_protos",
    deps = [
        "//proto/system/@NAME@:@NAME@_proto",
        "@pero_theia//platform/runtime:node_library_headers",
    ],
)
'''

_PLUGIN_TRY = '''\
#!/usr/bin/env python3
"""Try the plugin whole, in a network of its own: a supervisor with the plugin's process, and
@pero_theia's node_host, which was built without it, loading and unloading its view.

    bazel build //apps/... @pero_theia//platform/runtime:node_host \\\\
                @pero_theia//platform/supervisor/main:supervisor
    python3 test/try_plugin.py
"""
import json, os, re, shutil, signal, subprocess, sys, tempfile, time
from pathlib import Path

WS = Path(__file__).resolve().parents[1]
BIN = WS / "bazel-bin"
FWK = BIN / "external" / "pero_theia+" / "platform"
ART = (WS / "system/@NAME@/package.art").read_text()
VIEW_TYPE, ID = (int(x, 0) for x in re.search(
    r"node atomic @CLS@View [{]\\s*tipc type=(\\w+) instance=(\\w+)", ART).groups())

if os.environ.get("TRY_PLUGIN_NET") != "own":
    if subprocess.run(["unshare", "-Urn", "true"], capture_output=True).returncode:
        sys.exit("This system does not let a user make a network of their own. Ubuntu 24.04:\\n"
                 "    sudo sysctl -w kernel.apparmor_restrict_unprivileged_userns=0")
    os.environ["TRY_PLUGIN_NET"] = "own"
    os.execvp("unshare", ["unshare", "-Urn", sys.executable, *sys.argv])

tmp = Path(tempfile.mkdtemp(prefix="try-@NAME@."))
(tmp / "executor.json").write_text(json.dumps(dict(
    name="root", machine="m", strategy="one_for_one", max_restarts=3, max_seconds=5,
    children=[dict(name="apps", strategy="one_for_one", max_restarts=3, max_seconds=5, children=[
        dict(name="@NAME@", type="worker", restart="permanent", shutdown=1000,
             start_cmd=[str(BIN / "apps/@CLS@Plugin/main/@NAME@")])])])))
env = {k: v for k, v in os.environ.items() if not k.startswith("THEIA_")}
env.update(THEIA_SUPERVISOR_MANIFEST=str(tmp / "executor.json"), THEIA_INSTALL_DIR=str(tmp),
           THEIA_ROOT_DIR=str(tmp))
sup_log, host_log = tmp / "supervisor.log", tmp / "host.log"
sup = subprocess.Popen([str(FWK / "supervisor/main/supervisor")], env=env, cwd=tmp,
                       stdout=open(sup_log, "w"), stderr=subprocess.STDOUT)
host = subprocess.Popen([str(FWK / "runtime/node_host")], env=env, cwd=tmp, text=True, bufsize=1,
                        stdin=subprocess.PIPE, stdout=open(host_log, "w"), stderr=subprocess.STDOUT)


def expect(log, pattern, what, since=0, wait=10.0):
    end = time.time() + wait
    while time.time() < end:
        m = re.search(pattern, log.read_text(errors="replace")[since:])
        if m:
            print("ok   -", what + ":", m.group(0))
            return m
        time.sleep(0.05)
    sys.exit(f"FAIL - {what}: no /{pattern}/ in {log}\\n" + log.read_text(errors="replace")[-3000:])


def published():
    out = subprocess.run(["tipc", "nametable", "show"], capture_output=True, text=True).stdout
    return sum(l.split()[:2] == [str(VIEW_TYPE), str(ID)] for l in out.splitlines())


try:
    expect(sup_log, r"@NAME@_plugin.*up", "the plugin's process runs")
    for turn in (1, 2):
        at, sat = len(host_log.read_text()), len(sup_log.read_text())
        print(f"load {BIN / 'apps/@CLS@View/library/lib@CLS@View.so'} {ID}", file=host.stdin)
        expect(host_log, rf"(?m)^loaded {ID}$", f"turn {turn}: loaded", at)
        expect(host_log, r"event \\d+; the plugin says: sent \\d+, listeners 1", "an event, and a call answered", at)
        assert published() == 1
        time.sleep(4)                                     # longer than the supervisor's patience
        at, sat = len(host_log.read_text()), len(sup_log.read_text())
        print(f"unload {ID}", file=host.stdin)
        expect(host_log, rf"(?m)^unloaded {ID} in \\d+ ms$", "unloaded", at)
        expect(sup_log, r"listeners: 0", "the plugin sees it leave", sat)
        assert published() == 0, "the view's address is still there"
        lib = "lib@CLS@View.so"
        assert lib not in Path(f"/proc/{host.pid}/maps").read_text(), f"{lib} is still in the process"
        at = len(host_log.read_text())
        time.sleep(4)
        assert host.poll() is None and "event" not in host_log.read_text()[at:]
        print("ok   - nothing of it is left, the process runs on")
    host.stdin.close()
    assert host.wait(5) == 0
    sup.send_signal(signal.SIGTERM)
    assert sup.wait(10) == 0
    shutil.rmtree(tmp)
    print("PASS")
finally:
    for p in (host, sup):
        if p.poll() is None: p.kill()
'''

_PLUGIN_GITIGNORE = '''\
# Generated: `theia init --kind plugin --name @NAME@` makes it anew.
/apps/*/lib/
/apps/*/main/
/apps/*/library/
/proto/*/
@SHARED_IGNORE@/bazel-*
MODULE.bazel.lock
__pycache__/
'''

_PLUGIN_README = '''\
# @NAME@ — a Theia plugin

`@CLS@Plugin` is a process of its own. `@CLS@View` is a node in a shared library, which another
process loads while it runs (`theia::runtime::NodeLibrary`) and unloads again.

| File | |
|---|---|
| `system/@NAME@/*.art` | the model: messages, the two nodes, their addresses |
@SHARED_README@| `apps/*/impl/` | yours: handlers, state, `@CLS@View_library.hh` (what happens at the load and the unload), and the build of your own sources and dependencies |
| `apps/*/lib`, `main`, `library`, `proto/*/` | generated |

```sh
source setup_local.sh
theia init --kind plugin --name @NAME@      # after a change of the model, or a fresh clone
bazel build //apps/...                      # apps/@CLS@View/library/lib@CLS@View.so and the process
bazel build @pero_theia//platform/runtime:node_host @pero_theia//platform/supervisor/main:supervisor
python3 test/try_plugin.py                  # both, a supervisor and a host, in a network of their own
```

**The library fits one build of Theia's runtime only.** A process with another refuses it and
names both ids, so build it anew with every update of Theia. What else it shares with the
process (Qt, a common library) goes into `THEIA_CONSUMER_ID` in `@CLS@View_library.hh`.

Dependencies of the library must not link `//platform/runtime:runtime`, only
`:node_library_headers`, and need `-fno-gnu-unique`. The build checks both. A dependency that
brings its own static libstdc++ needs `linkopts = ["-Wl,--exclude-libs,ALL"]` as well: its
symbols must not come before the process's.
'''

_PLUGIN_NEXT = '''
Next:
  bazel build //apps/...      # the process and lib@CLS@View.so, with no edit
  README.md                   # how to try both; your files are in apps/*/impl/
'''


# ── theia init --kind lib (vendored standalone) templates ────────────────────
_LIB_SYSTEM_ART = '''\
// @NAME@ — vendored-lib aggregate: `artheia parse system/system.art` validates
// the tree. `package system`, importing system.@NAME@.*. No supervisor/platform
// import — a vendored lib is a build artifact, not a deployed rig.

package system

import system.@NAME@.*
'''

_LIB_MODULE_BAZEL = '''\
# @NAME@ — a SELF-CONTAINED vendored Theia lib. It VENDORS platform/runtime under
# runtime/ (gen-fc-lib --vendored), so it has NO @pero_theia dep — it compiles as a
# standalone Bazel artifact on its target. nanopb is a HOST dep (pb.h via the
# .bazelrc -I copt + libprotobuf-nanopb.a linkopt), like the framework runtime.
module(name = "@SLUG@", version = "0.1.0")

bazel_dep(name = "rules_cc", version = "0.2.17")
'''

_LIB_GITIGNORE = '''\
# GENERATED / VENDORED trees (gen-fc-lib --vendored output — regenerated, never
# committed) EXCEPT the write-once impl bodies (src/impl/*_handlers.cc, *_state.hh)
# which you own after first emit.
/runtime/
/generated/
/src/lib/
/BUILD.bazel
/main.example.cc
/proto/*
!/proto/BUILD.bazel
/bazel-*
MODULE.bazel.lock
__pycache__/
*.pyc
'''

_LIB_README = '''\
# @NAME@ — Theia vendored lib

A SELF-CONTAINED node library: it VENDORS the Theia runtime and compiles into a
standalone Bazel artifact (no @pero_theia workspace dep) for an isolated target
build. The app that consumes it owns its own main (see `main.example.cc`).

```sh
source local_setup.sh
# generate the vendored slice (runtime/ + generated/ + lib/impl + BUILD.bazel):
artheia gen-fc-lib --vendored system/@NAME@/package.art --out . --ns ara::@NAME@
bazel build //:@NAME@_impl        # the whole vendored stack, standalone
```

Edit `system/@NAME@/package.art` (nodes + protocol) + the write-once
`impl/@CLS@Ctrl_handlers.cc`. Regenerate with the same gen-fc-lib command.
'''

_LIB_NEXT_STEPS = '''
Scaffold complete (vendored lib). Generate + build standalone:
  source local_setup.sh
  artheia gen-fc-lib --vendored system/@NAME@/package.art --out . --ns ara::@NAME@
  bazel build //:@NAME@_impl

Edit system/@NAME@/package.art (nodes + protocol) + the write-once
impl/@CLS@Ctrl_handlers.cc (your bodies).
'''


# ── Fleet deploy + rollout (the CLI analog of the Ground Station UI) ──────────
#
# These verbs drive the SAME Ground Station API the GS web UI calls, so a
# headless operator (CI, a script, a terminal) gets the exact deploy/rollout
# flow without the browser. The GS orchestrates BOTH planes for a Distribution
# deploy — colony (the runtime .debs over SSH) + Mender (the app SWP) — and owns
# the stateful rollout entity; theia just wraps the HTTP.
#
#   base URL : $THEIA_GS_URL         (default http://localhost:8088)
#
# The ground station has two doors, and the URL says which one a call takes:
#   https://<gs>:<port>      the page's port (gs-web). The caller shows an operator's
#                            certificate of the fleet and checks the page against the
#                            fleet CA: $THEIA_GS_CA, $THEIA_GS_CERT, $THEIA_GS_CERT_KEY
#                            (default: ca.crt, operator.crt, operator.key in
#                            ~/.config/theia-fleet or $THEIA_FLEET_DIR, where the
#                            ground station's tools/operator-cert.sh writes them).
#                            No key is sent there, and one would change nothing.
#   http://127.0.0.1:<port>  the host's door (gs-api), on the ground station's own
#                            host. It asks for X-GS-Key: $THEIA_GS_KEY_FILE names the
#                            file that holds it (so that it is on no command line),
#                            or $THEIA_GS_KEY. The key never leaves that host: to any
#                            other http address the CLI sends none.
import json as _json_gs   # noqa: E402  (local alias; json is imported per-fn elsewhere)
import urllib.request as _url_gs
import urllib.error as _urlerr_gs

_GS_URL = os.environ.get("THEIA_GS_URL", "http://localhost:8088").rstrip("/")
_GS_KEY = os.environ.get("THEIA_GS_KEY", "")


def _gs_door(url: str):
    """What a call shows at the door `url` names: (tls_context, key).
    https, the page's port: an operator's certificate of the fleet, and no key.
    http, the host's door: the key, and no TLS. Raises OSError with what is
    missing when the page's port is named and the certificate is not there."""
    if not url.lower().startswith("https://"):
        from urllib.parse import urlsplit
        if urlsplit(url).hostname not in ("127.0.0.1", "localhost", "::1"):
            return None, ""             # the host's key goes over no network
        key = _GS_KEY
        f = os.environ.get("THEIA_GS_KEY_FILE", "")
        if f and not key:
            with open(f) as fh:
                key = fh.read().strip()
        return None, key
    import ssl
    d = os.environ.get("THEIA_FLEET_DIR") or os.path.join(os.path.expanduser("~"), ".config", "theia-fleet")
    ca = os.environ.get("THEIA_GS_CA") or os.path.join(d, "ca.crt")
    crt = os.environ.get("THEIA_GS_CERT") or os.path.join(d, "operator.crt")
    key = os.environ.get("THEIA_GS_CERT_KEY") or os.path.join(d, "operator.key")
    missing = [p for p in (ca, crt, key) if not os.path.isfile(p)]
    if missing:
        raise OSError("the ground station's page asks for an operator's certificate of the fleet; missing: "
                      + ", ".join(missing) + " (the ground station's tools/operator-cert.sh makes them; "
                      "or set THEIA_GS_CA, THEIA_GS_CERT, THEIA_GS_CERT_KEY)")
    ctx = ssl.create_default_context(cafile=ca)
    ctx.load_cert_chain(crt, key)
    return ctx, ""


def _gs(method: str, path: str, body: dict | None = None, *, timeout: float = 120.0):
    """Call the Ground Station API. Returns (status_code, parsed_json_or_text).
    At the page's port (https) the call shows an operator's certificate and no
    key; at the host's door (http) it sends X-GS-Key (gs-api asks for it on every
    /api route except /api/health). See _gs_door."""
    url = f"{_GS_URL}{path}"
    data = _json_gs.dumps(body).encode() if body is not None else None
    req = _url_gs.Request(url, data=data, method=method)
    if data is not None:
        req.add_header("Content-Type", "application/json")
    try:
        tls, key = _gs_door(_GS_URL)
    except OSError as e:
        return 0, str(e)
    if key:
        req.add_header("X-GS-Key", key)
    try:
        with _url_gs.urlopen(req, timeout=timeout, context=tls) as r:
            raw = r.read().decode(errors="replace")
            code = r.status
    except _urlerr_gs.HTTPError as e:
        raw, code = e.read().decode(errors="replace"), e.code
    except Exception as e:  # noqa: BLE001  (connection refused etc.)
        return 0, str(e)
    try:
        return code, _json_gs.loads(raw)
    except ValueError:
        return code, raw


def _gs_device_id(name_or_id: str) -> "str | None":
    """Resolve a device NAME (rig-a) → its GS device id (UUID). A value
    that is already an id (contains a '-' and matches a known id) passes through.
    Returns None if no device matches."""
    code, devs = _gs("GET", "/api/devices")
    if code != 200 or not isinstance(devs, (list, dict)):
        return None
    rows = devs if isinstance(devs, list) else devs.get("devices", devs.get("rows", []))
    for r in rows:
        did = str(r.get("device_id") or r.get("id") or "")
        if name_or_id in (r.get("name"), r.get("hostname"), did):
            return did
    return None


def cmd_provision(args: list[str]) -> int:
    """Provision a rig's RUNTIME plane via colony — install the theia runtime
    (+services) debs and the boot-time systemd unit over SSH, WITHOUT touching
    the app plane. The base-plane half of `theia deploy`, on its own.

    This is the CLI analog of the GS "provision" action: it POSTs
    /api/deployments/base, which the GS proxies to `colony create` +
    `colony orchestrate` (the SSH provision + theia-supervisor.service install).
    The app SWP is a SEPARATE concern — ship it with `theia deploy` (a full
    Distribution) or `theia rollout` (a phased fleet campaign).

    The runtime/app split mirrors the two planes: `provision` is the runtime
    (base) plane a rig needs ONCE to become a supervised host; `deploy`/`rollout`
    are the day-2 app plane on top of it.

    Usage:
      theia provision <rig> --run-file FILE [--version V] [--host HOST] [--watch]
      theia provision status [rig]     the colony (base-plane) rows only
      theia provision --list           the published runtime builds (S3)

    <rig> is a device NAME (rig-a) or its GS id. The colony backend
    resolves its SSH host from the fleet registry; pass --host for a
    registry-free rig (a raw IP/hostname colony SSHes to directly).

    Options:
      --run-file F  the station's signed run for this rig (a fleet's ground station
                    provisions for nothing else): made at the station with
                    ground-station's `tools/station.py run <rig> --worker WHO --out F`.
                    It is a secret for its hour: read from the file, sent in the
                    body, never printed.
      --version V   the runtime build key (default: the newest for the rig's
                    inferred abi — see `theia provision --list`).
      --host HOST   SSH host/IP for a rig not in colony's registry.
      --watch       poll the colony action to a terminal state and print it.
      --list        list the published runtime builds (S3) and exit.

    Env: $THEIA_GS_URL (default http://localhost:8088), $THEIA_GS_KEY (mutating).
    Colony/GS are STATELESS over S3: the runtime builds come from the runtime
    plane (`theia release <target> --s3`), not from GS-side state."""
    if "-h" in args or "--help" in args:
        print(cmd_provision.__doc__, file=sys.stderr)
        return 0

    def _opt(name, default=None):
        for i, a in enumerate(args):
            if a == name and i + 1 < len(args):
                return args[i + 1]
        return default

    # --list — the published runtime builds colony provisions from (S3, via GS).
    if "--list" in args:
        code, r = _gs("GET", "/api/planes/runtime")
        if code != 200:
            print(f"theia provision: GS /api/planes/runtime → {code}: {r}",
                  file=sys.stderr)
            return 1
        rels = r.get("releases", []) if isinstance(r, dict) else []
        if not rels:
            print("theia provision: no runtime builds published "
                  "(`theia release <target> --s3` first).")
            return 0
        print("Runtime builds (base plane):")
        for rel in rels:
            debs = ", ".join(d["file"].split("/")[-1] for d in rel.get("debs", []))
            print(f"  {rel.get('key', rel.get('version','?')):28} {debs}")
        return 0

    # status [rig] — the colony/base rows from the aggregated deployment view.
    if args and args[0] == "status":
        rig = args[1] if len(args) > 1 else None
        code, d = _gs("GET", "/api/deployments")
        if code != 200:
            print(f"theia provision: GS /api/deployments → {code}: {d}",
                  file=sys.stderr)
            return 1
        rows = d if isinstance(d, list) else (
            d.get("deployments", d.get("rows", [])) if isinstance(d, dict) else [])
        base_rows = [r for r in rows if isinstance(r, dict)
                     and (r.get("plane") == "base" or r.get("base"))
                     and (rig is None or rig in (r.get("device"), r.get("rig"),
                                                 r.get("name")))]
        if not base_rows:
            print(f"theia provision: no base-plane actions"
                  f"{' for ' + rig if rig else ''}.")
            return 0
        for r in base_rows:
            print(f"  {r.get('rig', r.get('device','?')):12} "
                  f"runtime {r.get('base', r.get('version','—'))} "
                  f"colony={r.get('colony_id','?')} "
                  f"status={r.get('status', r.get('state','?'))}")
        return 0

    if not args or args[0].startswith("-"):
        print(cmd_provision.__doc__, file=sys.stderr)
        return 2

    rig = args[0]
    version = _opt("--version")
    host = _opt("--host")

    body: dict = {"rig": rig}
    run_file = _opt("--run-file")
    if run_file:
        try:
            run = Path(run_file).read_text().strip()
        except OSError as e:
            print(f"theia provision: cannot read the run file: {e.strerror}", file=sys.stderr)
            return 2
        if not run:
            print("theia provision: the run file is empty", file=sys.stderr)
            return 2
        body["run"] = run
    if version:
        body["runtime_version"] = version
    if host:
        # `ip` may carry the ssh port ("192.0.2.7:2201"): the GS hands it to colony's
        # --host as it is. Without the port colony uses :22.
        body["ip"] = host

    # The GS answers when colony has FINISHED (it waits up to 600 s itself).
    print(f"theia provision: colony is provisioning {rig} (some minutes)...",
          file=sys.stderr)
    code, res = _gs("POST", "/api/deployments/base", body, timeout=660.0)
    if code not in (200, 201, 202):
        print(f"theia provision: colony base deploy → {code}: {res}",
              file=sys.stderr)
        if code == 403 and not run_file:
            print("  (a fleet's ground station provisions only for a station's signed run: at the "
                  "station `tools/station.py run " + rig + " --worker WHO --out FILE`, then "
                  "--run-file FILE.)", file=sys.stderr)
        if code == 502:
            print("  (colony backend rejected it — a rig not in the registry "
                  "needs --host; a device not on the VPN needs a reachable IP.)",
                  file=sys.stderr)
        return 1

    dep = (res.get("deployment") or {}) if isinstance(res, dict) else {}
    act = f" (action {dep['id']})" if dep.get("id") else ""
    if dep.get("status") == "finished":
        if res.get("ok"):
            print(f"theia provision: {rig} runtime provisioned{act}.")
            return 0
        why = (dep.get("progress") or {}).get("failed_msg") or res.get("vpn") or "no reason given"
        print(f"theia provision: {rig} FAILED{act}: {why}", file=sys.stderr)
        return 1
    print(f"theia provision: {rig} still running{act}.")

    if "--watch" not in args:
        print("  (poll with `theia provision status "
              f"{rig}`, or pass --watch)")
        return 0

    # --watch — poll the base row to a terminal state.
    import time as _time
    for _ in range(120):
        _time.sleep(5)
        code, d = _gs("GET", "/api/deployments")
        if code != 200:
            continue
        rows = d if isinstance(d, list) else (
            d.get("deployments", d.get("rows", [])) if isinstance(d, dict) else [])
        for r in rows:
            if isinstance(r, dict) and \
               rig in (r.get("device"), r.get("rig"), r.get("name")) and \
               (r.get("plane") == "base" or r.get("base")):
                st = str(r.get("status", r.get("state", ""))).lower()
                if st in ("success", "finished", "done", "complete"):
                    print(f"theia provision: {rig} runtime provisioned "
                          f"(colony {st}).")
                    return 0
                if st in ("failed", "error", "aborted"):
                    print(f"theia provision: {rig} FAILED ({st}): "
                          f"{r.get('base_error', r.get('error',''))}",
                          file=sys.stderr)
                    return 1
    print(f"theia provision: {rig} still running after ~10m — "
          f"check `theia provision status {rig}`.", file=sys.stderr)
    return 0


def cmd_deploy(args: list[str]) -> int:
    """Deploy a Distribution to a device — the CLI analog of the GS Deployment tab.

    Usage:
      theia deploy <distribution> <device> [--version V] [--ip IP]
                   [--publish] [--watch]
      theia deploy status [device]    the Action History (both planes)
      theia deploy --list             the available Distributions

    <distribution> is a GS Distribution name (see `theia deploy --list`). <device>
    is a device NAME (rig-a) or its GS id. This drives the SAME GS
    two-plane deploy the UI does: colony orchestrate (the role's runtime_build via
    SSH) + Mender (the app SWP). ABI compatibility is enforced GS-side (the
    device's inferred abi must equal the role's).

    Options:
      --version V   the Distribution version (default: the newest for that name)
      --ip IP       the device IP colony SSHes to (default: its reachable_ip)
      --publish     bridge the app SWP .mender into the Mender store first (the
                    GS `apps/publish` step) — needed the first time an app version
                    is deployed, harmless to repeat.
      --watch       poll BOTH planes to completion (colony action + Mender
                    deployment) and print the terminal state.
      --list        list the available Distributions and exit.

    Env: $THEIA_GS_URL (default http://localhost:8088), $THEIA_GS_KEY (mutating)."""
    if "-h" in args or "--help" in args:
        print(cmd_deploy.__doc__, file=sys.stderr)
        return 0

    def _opt(name, default=None):
        for i, a in enumerate(args):
            if a == name and i + 1 < len(args):
                return args[i + 1]
        return default

    # `theia deploy status [device]` — the Deployment tab's Action History. Lists
    # the aggregated colony(base) + Mender(app) rows; a device filters to its own.
    if args and args[0] == "status":
        # optional device filter: the aggregate rows carry no device-id list, only
        # a `name` (orchestrate-<dev> / <dev>-<swp>), so we match the device name as
        # a substring — the same linkage the GS Action History surfaces.
        want_name = args[1] if len(args) > 1 else None
        code, d = _gs("GET", "/api/deployments")
        if code != 200:
            print(f"theia deploy status: [{code}] {d}", file=sys.stderr)
            return 1
        rows = d.get("deployments", []) if isinstance(d, dict) else (d if isinstance(d, list) else [])
        if want_name:
            rows = [r for r in rows if isinstance(r, dict)
                    and want_name in (r.get("name") or "")]
        if not rows:
            print("(no deployments)")
            return 0
        for r in rows:
            if not isinstance(r, dict):
                continue
            auth = r.get("authority", "?")
            stats = (r.get("statistics", {}) or {}).get("status", {}) or {}
            tail = ""
            if stats:
                nz = {k: v for k, v in stats.items() if v}
                tail = "  " + " ".join(f"{k}={v}" for k, v in nz.items()) if nz else ""
            print(f"  [{auth:4}] {str(r.get('id',''))[:12]}  {r.get('status','?'):10} "
                  f"{r.get('name') or r.get('artifact_name') or ''}{tail}")
        return 0

    if "--list" in args:
        code, dists = _gs("GET", "/api/planes/distributions")
        if code != 200:
            print(f"theia deploy: GS distributions [{code}]: {dists}", file=sys.stderr)
            return 1
        rows = dists.get("distributions", dists) if isinstance(dists, dict) else dists
        print("Distributions:")
        for d in (rows if isinstance(rows, list) else []):
            if not isinstance(d, dict) or "_error" in d:
                continue
            roles = d.get("roles", [])
            rstr = ", ".join(f"{r['role']}:{r.get('abi','?')}→{r.get('runtime_build','?')}"
                             f"+{r.get('swp_build') or r.get('app_build','')}" for r in roles)
            print(f"  {d.get('name')} {d.get('version')}  [{rstr}]")
        return 0

    pos = [a for a in args if not a.startswith("--")
           and args[max(0, args.index(a) - 1)] not in ("--version", "--ip")]
    if len(pos) < 2:
        print("theia deploy: need <distribution> <device> "
              "(see `theia deploy --list` / `--help`).", file=sys.stderr)
        return 2
    dist_name, device = pos[0], pos[1]
    version = _opt("--version")
    ip = _opt("--ip")

    # Resolve the distribution version (newest for the name) if not given.
    code, dists = _gs("GET", "/api/planes/distributions")
    if code != 200:
        print(f"theia deploy: GS distributions [{code}]: {dists}", file=sys.stderr)
        return 1
    rows = dists.get("distributions", dists) if isinstance(dists, dict) else dists
    cand = [d for d in rows if isinstance(d, dict) and d.get("name") == dist_name]
    if not cand:
        print(f"theia deploy: no Distribution named '{dist_name}' "
              f"(see `theia deploy --list`).", file=sys.stderr)
        return 1
    if not version:
        version = sorted(c.get("version", "") for c in cand)[-1]
    dist = next((c for c in cand if str(c.get("version")) == str(version)), cand[0])

    device_id = _gs_device_id(device)
    if not device_id:
        print(f"theia deploy: no device '{device}' known to the GS.", file=sys.stderr)
        return 1

    # Optional: bridge each role's app SWP into the Mender store first.
    if "--publish" in args:
        for role in dist.get("roles", []):
            swp = role.get("swp_build") or role.get("app_build")
            if not swp:
                continue
            # swp is <app>-<ver> (e.g. base-0.1.0-noble-amd64) → app, version.
            app = swp.split("-", 1)[0]
            ver = swp[len(app) + 1:]
            pc, pr = _gs("POST", "/api/planes/apps/publish",
                         {"app": app, "version": ver, "fleet": "theia-rig"})
            tag = "ok" if pc == 200 else f"[{pc}] {pr}"
            print(f"theia deploy: publish {swp} → mender: {tag}", file=sys.stderr)

    # The deploy: ONE distribution, arity-1 here (a role → this device). A
    # multi-role distribution would take repeated --device role=dev args; this
    # verb handles the common arity-1 board case (extend when a multi-board CLI
    # deploy is needed).
    roles = dist.get("roles", [])
    if len(roles) != 1:
        print(f"theia deploy: distribution has {len(roles)} roles; the CLI verb "
              f"deploys arity-1 (one role → one device). Use the GS UI for "
              f"multi-role assignment.", file=sys.stderr)
        return 2
    assign = {"role": roles[0]["role"], "device_id": device_id}
    if ip:
        assign["ip"] = ip
    code, res = _gs("POST", "/api/deployments/distribution",
                    {"name": dist_name, "version": version, "assignments": [assign]})
    if code != 200:
        print(f"theia deploy: [{code}] {res}", file=sys.stderr)
        return 1
    steps = res.get("steps", []) if isinstance(res, dict) else []
    print(f"theia deploy: {dist_name}:{version} → {device}")
    colony_id = mender_id = None
    for st in steps:
        base = st.get("base", "—"); colony_id = st.get("colony_id") or colony_id
        swp = st.get("swp") or st.get("app", "—"); mender_id = st.get("mender_id") or mender_id
        print(f"  role {st.get('role')}: runtime {base} "
              f"(colony {colony_id or '?'}) + swp {swp} (mender {mender_id or '?'})")
        for k in ("base_error", "app_error"):
            if st.get(k):
                print(f"    {k}: {st[k]}", file=sys.stderr)

    if "--watch" in args:
        return _deploy_watch(colony_id, mender_id, device_id)
    return 0


def _deploy_watch(colony_id, mender_id, device_id) -> int:
    """Poll the colony action + the Mender deployment device-status to terminal.
    Best-effort: prints the final state of each plane, returns non-zero on a
    failure of either. Both planes are read from GET /api/deployments (the GS
    aggregates colony `base` rows + Mender `app` rows there, each with a
    statistics.status)."""
    import time

    def _find_row(dep_id):
        code, d = _gs("GET", "/api/deployments")
        if code != 200:
            return None
        rows = d if isinstance(d, list) else (d.get("deployments", d.get("rows", []))
                                              if isinstance(d, dict) else [])
        return next((r for r in rows if isinstance(r, dict) and r.get("id") == dep_id), None)

    rc = 0
    # colony action (the runtime plane) — a `base`-authority row, status
    # finished/failed with statistics.status success/failure counts.
    if colony_id:
        for _ in range(30):   # ~5 min cap
            row = _find_row(colony_id) or {}
            st = row.get("status") or ""
            if st in ("finished", "failed"):
                stats = (row.get("statistics", {}) or {}).get("status", {})
                ok = stats.get("success", 0) and not stats.get("failure", 0)
                print(f"  colony {colony_id[:12]}: {st} "
                      f"({'ok' if ok else 'FAILED'})")
                if not ok:
                    rc = 1
                break
            time.sleep(10)
        else:
            print(f"  colony {colony_id[:12]}: still running after watch window")
    # Mender deployment (the app plane) — device-level status via the dedicated
    # per-deployment devices route (authoritative per-board terminal state).
    if mender_id:
        st = "pending"
        for _ in range(40):   # ~7 min cap (download+install+commit)
            code, devs = _gs("GET", f"/api/deployments/{mender_id}/devices")
            rows = devs if isinstance(devs, list) else (
                devs.get("devices", []) if isinstance(devs, dict) else [])
            st = (rows[0].get("status") if rows and isinstance(rows[0], dict)
                  else "") or "pending"
            if st in ("success", "failure", "already-installed",
                      "noartifact", "aborted"):
                print(f"  mender {mender_id[:12]}: {st}")
                if st in ("failure", "aborted"):
                    rc = 1
                break
            time.sleep(10)
        else:
            print(f"  mender {mender_id[:12]}: still {st} after watch window")
    return rc


def _models_env():
    """MinIO/S3 creds env for the model plane (mirrors the runtime/SWP planes)."""
    import os
    return {**os.environ,
            "AWS_ACCESS_KEY_ID": os.environ.get("MINIO_USER", "theia"),
            "AWS_SECRET_ACCESS_KEY": os.environ.get("MINIO_PASSWORD", "theiaminio"),
            "AWS_DEFAULT_REGION": "us-east-1"}


def cmd_models(args: list[str]) -> int:
    """The MODEL PLANE — versioned ML artifacts (onnx / TensorRT engines / LUTs)
    on S3, delivered to a rig OUT-OF-BAND from code (percept needs a YOLO engine
    + geometry LUTs without git-LFS and without building TensorRT on the target).

    Models are DATA, independent of the SWP/Deb: an SWP declares which models it
    needs (a model descriptor); the rig pulls them after the SWP lands. See
    docs/tasks/PROGRESS/theia-models-plane.md.

      theia models push <category>/<name>[@<ver>] [opts]   (from a registry host)
        --registry DIR   model registry root (default /bigdata/models)
        --fleet F        the fleet key (default theia-rig) — s3 dir is per-fleet
        --s3 URL         MinIO/S3 endpoint (default $THEIA_S3; one of them is needed)
        --bucket B       plane bucket (default theia-models)
      theia models list [<category>] [--fleet F] [--s3 URL] [--bucket B]
        what's in the plane (per fleet), by category/name/version.
      theia models pull <category>/<name>[@ver] --fc <fc> [--as <local>] [--dest DIR]
      theia models pull --descriptor models.json [--dest DIR]
        ON-RIG: materialize the LAZY resources (models) an SWP declared — download
        each ref into <dest>/<fc>/data/<local>/<ver>/ (sha256-verified) and flip a
        `current` symlink. --dest is the share root ($THEIA_SHARE_DIR or
        /opt/theia/share). --descriptor is the models.json release-swp bakes into
        the SWP payload (read by the post-flip hook).
      theia models gc [--keep N] [--dest DIR]
        prune old on-device model versions, keeping `current` + the newest N.

    Models are LAZY RESOURCES: a component declares them in the manifest as a
    resource whose src is `model:<category>/<name>[@ver]` (vs a baked resource
    whose src is a local file). `theia dist` SKIPS lazy resources; `theia models
    pull` fetches them at runtime into the SAME share/<fc>/data dir. push copies
    the PORTABLE artifacts — export/model.onnx + the registry's metadata/ + a
    synthesized metadata.json — to s3://<bucket>/<fleet>/<category>/<name>/<ver>/.
    Arch-keyed engine build (trtexec, GPU-only) is the remaining deferred piece."""
    import os
    import json
    import hashlib
    import subprocess
    if not args or args[0] in ("-h", "--help"):
        print(cmd_models.__doc__, file=sys.stderr)
        return 0
    sub = args[0]
    rest = args[1:]

    def _opt(name, default=None):
        for i, a in enumerate(rest):
            if a == name and i + 1 < len(rest):
                return rest[i + 1]
        return default

    fleet = _opt("--fleet", "theia-rig")
    s3_url = _opt("--s3") or os.environ.get("THEIA_S3")
    if not s3_url:
        print("theia models: no store address: pass --s3 URL or set $THEIA_S3.",
              file=sys.stderr)
        return 1
    bucket = _opt("--bucket") or os.environ.get("THEIA_MODELS_BUCKET",
                                                "theia-models")
    if not shutil.which("aws"):
        print("theia models: aws cli not found (install awscli).", file=sys.stderr)
        return 1
    env = _models_env()
    aws = ["aws", "--endpoint-url", s3_url, "s3"]

    def _split_ref(ref):
        """<category>/<name>[@<ver>] → (category, name, ver|None)."""
        ver = None
        if "@" in ref:
            ref, ver = ref.split("@", 1)
        cat, _, name = ref.partition("/")
        return cat, name, ver

    if sub == "push":
        ref = next((a for a in rest if not a.startswith("-")), None)
        if not ref or "/" not in ref:
            print("theia models push: needs <category>/<name>[@<ver>] "
                  "(e.g. yolo/yolo26n@v2).", file=sys.stderr)
            return 2
        registry = Path(_opt("--registry", "/bigdata/models"))
        cat, name, ver = _split_ref(ref)
        # Resolve the model dir in the registry. The registry lays models under
        # <modality>/<family>/<name>/<ver>/; the plane's <category> is the family
        # (yolo/lut/…). Search for the <name> dir under the registry so the caller
        # need not spell the full modality/family path.
        hits = list(registry.glob(f"*/{cat}/{name}")) \
            or list(registry.glob(f"*/*/{name}")) \
            or ([registry / cat / name] if (registry / cat / name).is_dir() else [])
        model_root = next((h for h in hits if h.is_dir()), None)
        if not model_root:
            print(f"theia models push: no model '{name}' under {registry} "
                  f"(looked for */{cat}/{name}).", file=sys.stderr)
            return 1
        # Version: explicit @ver, else the highest v<N> dir present.
        vers = sorted((p.name for p in model_root.iterdir()
                       if p.is_dir() and p.name.startswith("v")),
                      key=lambda s: int(s[1:]) if s[1:].isdigit() else -1)
        if ver is None:
            ver = vers[-1] if vers else None
        if not ver or not (model_root / ver).is_dir():
            print(f"theia models push: no version {ver or '(any)'} for {name} "
                  f"(have: {', '.join(vers) or 'none'}).", file=sys.stderr)
            return 1
        vdir = model_root / ver
        key = f"{fleet}/{cat}/{name}/{ver}"
        # NO-KEYS GATE: the metadata/ files are uploaded raw (git/system
        # provenance can carry a token); scan them before the push. The weights
        # are opaque tensors and are not scanned.
        if (vdir / "metadata").is_dir() and not _keys_gate(
                "theia models push", [vdir / "metadata"]):
            return 1
        subprocess.run([*aws, "mb", f"s3://{bucket}"], env=env,
                       capture_output=True)   # idempotent
        pushed, meta_files = [], []

        # 1. The portable ONNX (export/model.onnx, else weights/best.onnx).
        onnx = next((vdir / p for p in ("export/model.onnx",
                                        "weights/best.onnx")
                     if (vdir / p).is_file()), None)
        if onnx:
            dst = f"s3://{bucket}/{key}/model.onnx"
            print(f"$ aws cp model.onnx {dst}", file=sys.stderr)
            if subprocess.run([*aws, "cp", str(onnx), dst], env=env).returncode == 0:
                pushed.append("model.onnx")
        else:
            print(f"theia models push: WARNING — no onnx under {vdir} "
                  "(export/ or weights/); pushing metadata only.", file=sys.stderr)

        # 2. The registry metadata/ tree (classes/metrics/system/git → descriptor).
        mdir = vdir / "metadata"
        descriptor = {"category": cat, "name": name, "version": ver,
                      "fleet": fleet, "registry": str(model_root)}
        if mdir.is_dir():
            for f in sorted(mdir.iterdir()):
                if not f.is_file():
                    continue
                dst = f"s3://{bucket}/{key}/metadata/{f.name}"
                subprocess.run([*aws, "cp", str(f), dst], env=env,
                               capture_output=True)
                meta_files.append(f.name)
                # Fold JSON metadata into the descriptor for a single-file read.
                if f.suffix == ".json":
                    try:
                        descriptor[f.stem] = json.loads(f.read_text())
                    except (ValueError, OSError):
                        pass
        if onnx:
            descriptor["onnx_sha256"] = hashlib.sha256(
                onnx.read_bytes()).hexdigest()
            descriptor["onnx_bytes"] = onnx.stat().st_size

        # 3. metadata.json — the single descriptor (registry entry + provenance).
        desc_local = WORKSPACE / "dist" / "models" / cat / name / ver \
            / "metadata.json"
        desc_local.parent.mkdir(parents=True, exist_ok=True)
        desc_local.write_text(json.dumps(descriptor, indent=2) + "\n")
        subprocess.run([*aws, "cp", str(desc_local),
                        f"s3://{bucket}/{key}/metadata.json"], env=env,
                       capture_output=True)

        # 4. index.json — versions + which engine arch-keys exist (none yet in v1).
        idx = {"plane": "models", "fleet": fleet, "category": cat, "name": name,
               "version": ver, "artifacts": pushed, "metadata": meta_files,
               "engines": []}
        idx_local = desc_local.parent / "index.json"
        idx_local.write_text(json.dumps(idx, indent=2) + "\n")
        subprocess.run([*aws, "cp", str(idx_local),
                        f"s3://{bucket}/{key}/index.json"], env=env,
                       capture_output=True)
        print(f"theia models: pushed {cat}/{name}@{ver} → "
              f"s3://{bucket}/{key}/ ({', '.join(pushed) or 'metadata only'})",
              file=sys.stderr)
        return 0

    if sub == "list":
        cat = next((a for a in rest if not a.startswith("-")), None)
        prefix = f"{fleet}/{cat}/" if cat else f"{fleet}/"
        r = subprocess.run([*aws, "ls", "--recursive",
                            f"s3://{bucket}/{prefix}"],
                           env=env, capture_output=True, text=True)
        if r.returncode != 0:
            print(f"theia models list: nothing under s3://{bucket}/{prefix} "
                  "(empty plane / wrong fleet?).", file=sys.stderr)
            return 0
        # Collapse the object listing to category/name/version rows.
        seen = {}
        for line in r.stdout.splitlines():
            parts = line.split()
            if len(parts) < 4:
                continue
            objkey = parts[3]                      # <fleet>/<cat>/<name>/<ver>/…
            segs = objkey.split("/")
            if len(segs) >= 4:
                c, n, v = segs[1], segs[2], segs[3]
                seen.setdefault((c, n, v), []).append(segs[-1])
        if not seen:
            print(f"  (no models under fleet '{fleet}'"
                  + (f" category '{cat}'" if cat else "") + ")")
            return 0
        print(f"models plane (fleet {fleet}):")
        for (c, n, v) in sorted(seen):
            has_onnx = "model.onnx" in seen[(c, n, v)]
            print(f"  {c}/{n}@{v}" + ("  [onnx]" if has_onnx else "  [meta]"))
        return 0

    if sub == "pull":
        # ON-RIG: materialize the LAZY resources (models) an SWP declared. Reads
        # model refs from either an explicit <category>/<name>[@ver] arg or a
        # --descriptor models.json (the list release-swp bakes into the SWP
        # payload, and that the on-device post-flip hook passes here). Each ref is
        # resolved against the S3 plane and downloaded into the FC's share/data
        # dir with an atomic `current` symlink, sha256-verified from metadata.json.
        #
        #   theia models pull <category>/<name>[@ver] --fc <fc> [--dest DIR]
        #   theia models pull --descriptor models.json [--dest DIR]
        #
        # --dest is the SHARE ROOT (default $THEIA_SHARE_DIR or /opt/theia/share);
        # a model lands at <dest>/<fc>/data/<local>/current → <version>/.
        #
        # A descriptor may carry an `s3` block {endpoint,bucket,fleet} — this is how
        # the SWP conveys the plane ENDPOINT to the device (release-swp stamps it),
        # so the on-device pull self-configures with no separately-provisioned
        # endpoint. Explicit --s3/--bucket/--fleet still win. The MinIO key/secret
        # are never in the descriptor — they stay the plane default (MINIO_USER/
        # MINIO_PASSWORD via _models_env).
        import os
        import json
        import hashlib
        desc_path = _opt("--descriptor")
        dest_root = Path(_opt("--dest")
                         or os.environ.get("THEIA_SHARE_DIR", "/opt/theia/share"))
        # Build the work list: (fc, category, name, ver|None, local_name).
        # local_name is the on-disk basename under share/<fc>/data (the resource
        # `dest`); default = the model name.
        wants: list[tuple] = []
        if desc_path:
            doc = json.loads(Path(desc_path).read_text())
            # An `s3` block in the descriptor overrides the endpoint/bucket/fleet
            # (unless the caller passed --s3/--bucket/--fleet explicitly). This is
            # how the SWP carries the plane's ENDPOINT to the device — the secret
            # stays the plane default (MINIO_USER/PASSWORD), only the non-secret
            # endpoint/bucket/fleet ride in the artifact. See release-swp.
            s3blk = doc.get("s3") or {}
            if s3blk.get("endpoint") and not _opt("--s3"):
                s3_url = s3blk["endpoint"]
                aws = ["aws", "--endpoint-url", s3_url, "s3"]
            if s3blk.get("bucket") and not _opt("--bucket"):
                bucket = s3blk["bucket"]
            if s3blk.get("fleet") and not _opt("--fleet"):
                fleet = s3blk["fleet"]
            for m in doc.get("models", []):
                ref = m.get("ref", "")
                if ref.startswith(_MODEL_SCHEME):
                    ref = ref[len(_MODEL_SCHEME):]
                c, n, v = _split_ref(ref)
                wants.append((m.get("fc", "shared"), c, n, v,
                              m.get("dest") or n))
        else:
            ref = next((a for a in rest if not a.startswith("-")), None)
            if not ref or "/" not in ref:
                print("theia models pull: needs <category>/<name>[@ver] --fc <fc> "
                      "or --descriptor models.json.", file=sys.stderr)
                return 2
            if ref.startswith(_MODEL_SCHEME):
                ref = ref[len(_MODEL_SCHEME):]
            c, n, v = _split_ref(ref)
            wants.append((_opt("--fc", "shared"), c, n, v, _opt("--as") or n))
        if not wants:
            print("theia models pull: descriptor declared no models — nothing to "
                  "do.", file=sys.stderr)
            return 0

        rc_final = 0
        for (fc, cat, name, ver, local) in wants:
            key_ver = ver
            # Resolve @latest / unversioned to the highest v<N> in the plane.
            if key_ver in (None, "latest"):
                lr = subprocess.run(
                    [*aws, "ls", f"s3://{bucket}/{fleet}/{cat}/{name}/"],
                    env=env, capture_output=True, text=True)
                vs = sorted((ln.split()[-1].rstrip("/")
                             for ln in lr.stdout.splitlines()
                             if ln.strip().endswith("/")),
                            key=lambda s: int(s[1:]) if s[1:].isdigit() else -1)
                if not vs:
                    print(f"theia models pull: no versions for {cat}/{name} "
                          f"under fleet {fleet}.", file=sys.stderr)
                    rc_final = 1
                    continue
                key_ver = vs[-1]
            src_prefix = f"s3://{bucket}/{fleet}/{cat}/{name}/{key_ver}"
            # Stage into <dest>/<fc>/data/<local>/<ver>/ then flip `current`.
            data_dir = dest_root / fc / "data" / local
            vdir = data_dir / key_ver
            vdir.mkdir(parents=True, exist_ok=True)
            # Pull the portable set: model.onnx, metadata.json, luts/*, and this
            # rig's matching engine (engines/<gpu-key>/…) if present. v1: onnx +
            # luts + metadata; the arch-keyed engine sync is a TODO (needs the GPU
            # key — deferred with the trtexec build).
            got = subprocess.run(
                [*aws, "cp", "--recursive", src_prefix + "/", str(vdir),
                 "--exclude", "engines/*"],
                env=env, capture_output=True, text=True)
            if got.returncode != 0:
                print(f"theia models pull: {cat}/{name}@{key_ver}: download "
                      f"failed:\n{got.stderr}", file=sys.stderr)
                rc_final = 1
                continue
            # Verify onnx sha256 against metadata.json, if both present.
            meta_f = vdir / "metadata.json"
            onnx_f = vdir / "model.onnx"
            if meta_f.is_file() and onnx_f.is_file():
                want_sha = json.loads(meta_f.read_text()).get("onnx_sha256")
                if want_sha:
                    got_sha = hashlib.sha256(onnx_f.read_bytes()).hexdigest()
                    if got_sha != want_sha:
                        print(f"theia models pull: {cat}/{name}@{key_ver}: "
                              f"onnx sha256 MISMATCH (want {want_sha[:12]}, got "
                              f"{got_sha[:12]}) — refusing to activate.",
                              file=sys.stderr)
                        rc_final = 1
                        continue
            # Atomic activation: flip <local>/current → <ver> (a running FC reads
            # through current, so the swap is a single rename — no half-update).
            cur = data_dir / "current"
            tmp = data_dir / ".current.new"
            if tmp.is_symlink() or tmp.exists():
                tmp.unlink()
            tmp.symlink_to(key_ver)
            os.replace(tmp, cur)
            print(f"theia models pull: {cat}/{name}@{key_ver} → "
                  f"{data_dir}/current ({fc})", file=sys.stderr)
        return rc_final

    if sub == "gc":
        # Prune OLD model versions on device, keeping `current` (+ the newest
        # --keep N). Walks <dest>/<fc>/data/<local>/ dirs, drops v<N> that are not
        # the current target and beyond the keep window.
        import os
        keep = int(_opt("--keep", "1"))
        dest_root = Path(_opt("--dest")
                         or os.environ.get("THEIA_SHARE_DIR", "/opt/theia/share"))
        if not dest_root.is_dir():
            print(f"theia models gc: no share root at {dest_root}.",
                  file=sys.stderr)
            return 0
        pruned = 0
        for data_dir in dest_root.glob("*/data/*"):
            if not data_dir.is_dir():
                continue
            cur = data_dir / "current"
            keep_target = os.readlink(cur) if cur.is_symlink() else None
            vers = sorted((p.name for p in data_dir.iterdir()
                           if p.is_dir() and p.name.startswith("v")),
                          key=lambda s: int(s[1:]) if s[1:].isdigit() else -1)
            # Keep the current target + the newest `keep`; drop the rest.
            survivors = set(vers[-keep:]) | ({keep_target} if keep_target else set())
            for v in vers:
                if v not in survivors:
                    shutil.rmtree(data_dir / v, ignore_errors=True)
                    pruned += 1
                    print(f"theia models gc: pruned {data_dir}/{v}",
                          file=sys.stderr)
        print(f"theia models gc: pruned {pruned} version(s).", file=sys.stderr)
        return 0

    print(f"theia models: unknown subcommand '{sub}' (push | list | pull | gc).",
          file=sys.stderr)
    return 2


def cmd_rollout(args: list[str]) -> int:
    """Phased app-SWP rollout across a fleet — the CLI analog of the GS Rollouts tab.

    A rollout is a NAMED, STATEFUL entity: it splits the target fleet/group into N
    phases, deploys phase 1 now, and the operator gates each next phase. APP PLANE
    ONLY (a published app SWP) — the runtime/base is (re)provisioned, never rolled.

    Subcommands:
      theia rollout create <name> --app <app> --to <ver> [--fleet F | --group G]
                          [--from <ver>] [--phases N] [--scheduled]
      theia rollout advance <name>            launch the next phase
      theia rollout status  <name> [--ucm]    phases + per-board SW compare;
                                              --ucm adds the on-device UCM/SM
                                              install FSM per device (over com)
      theia rollout abort   <name>            halt (deployed phases stay)
      theia rollout list                      every named rollout
      theia rollout delete  <name>            remove the entity

    Env: $THEIA_GS_URL, $THEIA_GS_KEY."""
    if "-h" in args or "--help" in args or not args:
        print(cmd_rollout.__doc__, file=sys.stderr)
        return 0 if ("-h" in args or "--help" in args) else 2

    def _opt(name, default=None):
        for i, a in enumerate(args):
            if a == name and i + 1 < len(args):
                return args[i + 1]
        return default

    sub = args[0]
    # the rollout name is the first NON-flag positional after the subcommand, so
    # `status --ucm chair-fix` and `status chair-fix --ucm` both resolve the name.
    name = next((a for a in args[1:] if not a.startswith("--")), None)

    if sub == "list":
        code, r = _gs("GET", "/api/deployments/rollouts")
        if code != 200:
            print(f"theia rollout list: [{code}] {r}", file=sys.stderr)
            return 1
        rolls = r.get("rollouts", r) if isinstance(r, dict) else r
        if not rolls or not isinstance(rolls, list):
            print("(no rollouts)")
            return 0
        for ro in rolls:
            if not isinstance(ro, dict) or "_error" in ro:
                continue
            tgt = ro.get("target", {}) or {}
            nph = len(ro.get("phases", []) or [])
            cur = ro.get("current_phase", 0)
            print(f"  {ro.get('name')}  {ro.get('app')} → {ro.get('to_version')}  "
                  f"phase {cur}/{nph}  "
                  f"[{tgt.get('fleet') or tgt.get('group') or '?'}]  {ro.get('status','')}")
        return 0

    if not name:
        print(f"theia rollout {sub}: needs a rollout <name>.", file=sys.stderr)
        return 2

    if sub == "create":
        app = _opt("--app"); to = _opt("--to")
        if not (app and to):
            print("theia rollout create: --app <app> and --to <version> required.",
                  file=sys.stderr)
            return 2
        body = {"name": name, "app": app, "to_version": to,
                "phases": int(_opt("--phases", "2")),
                "when": "scheduled" if "--scheduled" in args else "now"}
        if _opt("--from"): body["from_version"] = _opt("--from")
        if _opt("--fleet"): body["fleet"] = _opt("--fleet")
        if _opt("--group"): body["group"] = _opt("--group")
        if not (body.get("fleet") or body.get("group")):
            body["fleet"] = "theia-rig"   # the lab fleet default
        code, r = _gs("POST", "/api/deployments/rollouts", body)
        if code != 200:
            print(f"theia rollout create: [{code}] {r}", file=sys.stderr)
            return 1
        print(f"theia rollout: created '{name}' — {app} → {to}, "
              f"{body['phases']} phase(s), "
              f"{'scheduled (not launched)' if '--scheduled' in args else 'phase 1 launched'}")
        return 0

    if sub == "advance":
        code, r = _gs("POST", "/api/deployments/rollouts/advance", {"name": name})
        if code != 200:
            print(f"theia rollout advance: [{code}] {r}", file=sys.stderr)
            return 1
        ph = r.get("phase") if isinstance(r, dict) else "?"
        print(f"theia rollout: '{name}' advanced → phase {ph}")
        return 0

    if sub == "abort":
        code, r = _gs("POST", f"/api/deployments/rollouts/{name}/abort", {})
        print(f"theia rollout: abort '{name}' [{code}]"
              + ("" if code == 200 else f" {r}"), file=sys.stderr)
        return 0 if code == 200 else 1

    if sub == "delete":
        code, r = _gs("DELETE", f"/api/deployments/rollouts/{name}")
        print(f"theia rollout: delete '{name}' [{code}]"
              + ("" if code == 200 else f" {r}"), file=sys.stderr)
        return 0 if code == 200 else 1

    if sub == "status":
        code, r = _gs("GET", f"/api/deployments/rollouts/{name}")
        if code != 200:
            print(f"theia rollout status: [{code}] {r}", file=sys.stderr)
            return 1
        ro = (r.get("rollout", r) if isinstance(r, dict) else r)
        if not isinstance(ro, dict):
            print(f"theia rollout status: unexpected response: {ro}", file=sys.stderr)
            return 1
        tgt = ro.get("target", {}) or {}
        phases = ro.get("phases", []) or []
        cur = ro.get("current_phase", 0)
        print(f"rollout {ro.get('name')}: {ro.get('app')} → {ro.get('to_version')} "
              f"({ro.get('status','?')})")
        print(f"  target: {tgt.get('fleet') or tgt.get('group')}  "
              f"phase {cur}/{len(phases)}  ({ro.get('total_devices','?')} devices)")
        # --ucm: beside Mender's word, what each board's own update wrote (its step or result) and its state machine.
        want_ucm = "--ucm" in args
        for ph in phases:
            if not isinstance(ph, dict):
                continue
            dep_id = ph.get("deployment_id")
            print(f"    phase {ph.get('phase')}: {ph.get('count')} device(s) "
                  f"— {ph.get('status', 'queued')}"
                  + (f" (mender {str(dep_id)[:12]})" if dep_id else ""))
            if want_ucm and dep_id:
                ec, ed = _gs("GET", f"/api/deployments/{dep_id}/rollout")
                ecu = (ed.get("ecu", []) if isinstance(ed, dict) else []) if ec == 200 else []
                if ec != 200:
                    print(f"      ucm: [{ec}] {ed}", file=sys.stderr)
                for d in (ecu or []):
                    if not isinstance(d, dict):
                        continue
                    dev = str(d.get("device", ""))[:12]
                    if d.get("error"):
                        print(f"      · {dev}: com unreachable ({d['error']})")
                        continue
                    p = d.get("progress", {}) or {}
                    ucm = p.get("state_name") or "—"
                    sm = p.get("sm_state_name") or ("ok" if p.get("sm_ok") else "—")
                    print(f"      · {dev}: {ucm} {p.get('release') or ''}  ·  SM {sm}"
                          + (f"  ({p['reason']})" if p.get("reason") else ""))
        for row in (r.get("sw", []) if isinstance(r, dict) else []):
            if not isinstance(row, dict):
                continue
            mark = "✓" if row.get("at_target") else "·"
            print(f"    {mark} {row.get('machine')}: {row.get('current')} → "
                  f"{row.get('target')}")
        return 0

    print(f"theia rollout: unknown subcommand '{sub}' "
          f"(create|advance|status|abort|list|delete).", file=sys.stderr)
    return 2


def _gs_opt(args, name, default=None):
    """--name VALUE lookup shared by the GS operator verbs."""
    for i, a in enumerate(args):
        if a == name and i + 1 < len(args):
            return args[i + 1]
    return default


def cmd_enroll(args: list[str]) -> int:
    """Onboard a board into the fleet — the CLI analog of the GS Connect / Create-Target flow.

    A board must be enrolled before it can be a deploy target: GS accepts its
    Mender auth-set (so Mender will deploy to it) and confirms it in the
    Observability cluster. Two paths, matching the GS Connect modal:

    Subcommands:
      theia enroll pending
          List boards Mender has seen but NOT yet accepted (Connect candidates,
          keyed by MAC).

      theia enroll connect <mac> [--name N] [--fleet F] [--group G] [--watch]
          Accept a PENDING board by its MAC (it must already be checking in).
          --name tags it (the display name, survives re-enrol — Mender ties it to
          the immutable MAC). --watch polls until it shows present in the cluster.

      theia enroll preauth [--id UUID] --pubkey <pem|@file> [--name N] [--fleet F]
                           [--description D]
          Pre-authorize a board BEFORE it checks in: it auto-accepts when it first
          connects reporting the UUID identity + this key. --id defaults to a fresh
          UUID (printed). --pubkey takes a PEM/openssh key or @path.

      theia enroll identity <host> <uuid>
          Give a REACHABLE board a STABLE mender identity = the UUID (via colony
          SSH), so Mender matches it by device_id across reflashes. Pair with
          preauth <same uuid> for a stable-identity onboard.

      theia enroll probe <host>
          SSH-probe a host for its MAC + hostname (prefill), no state change.

    Env: $THEIA_GS_URL, $THEIA_GS_KEY (all mutating sub-verbs need the key)."""
    if not args or "-h" in args or "--help" in args:
        print(cmd_enroll.__doc__, file=sys.stderr)
        return 0 if ("-h" in args or "--help" in args) else 2
    sub = args[0]

    if sub == "pending":
        code, r = _gs("GET", "/api/devices/pending")
        if code != 200:
            print(f"theia enroll pending: [{code}] {r}", file=sys.stderr)
            return 1
        pend = r.get("pending", []) if isinstance(r, dict) else []
        if not pend:
            print("(no pending boards — none checking in unaccepted)")
            return 0
        print(f"pending ({len(pend)}):")
        for p in pend:
            print(f"  mac {p.get('mac')}  id {str(p.get('id',''))[:12]}  {p.get('status')}")
        return 0

    if sub == "probe":
        if len(args) < 2:
            print("theia enroll probe: needs <host>.", file=sys.stderr)
            return 2
        code, r = _gs("GET", f"/api/devices/probe?host={args[1]}")
        if code != 200:
            print(f"theia enroll probe: [{code}] {r}", file=sys.stderr)
            return 1
        print(f"probe {args[1]}: mac={r.get('mac')} hostname={r.get('hostname')}"
              if isinstance(r, dict) else r)
        return 0

    if sub == "connect":
        mac = args[1] if len(args) > 1 and not args[1].startswith("--") else None
        if not mac:
            print("theia enroll connect: needs <mac>.", file=sys.stderr)
            return 2
        body: dict = {"mac": mac}
        for k, flag in (("name", "--name"), ("fleet", "--fleet"), ("group", "--group")):
            v = _gs_opt(args, flag)
            if v:
                body[k] = v
        code, r = _gs("POST", "/api/devices/connect", body)
        if code != 200:
            print(f"theia enroll connect: [{code}] {r}", file=sys.stderr)
            return 1
        did = r.get("device_id") if isinstance(r, dict) else None
        newly = (r.get("mender", {}) or {}).get("newly_accepted") if isinstance(r, dict) else None
        present = (r.get("observability", {}) or {}).get("present_in_cluster") if isinstance(r, dict) else None
        print(f"theia enroll: connected {mac} → device {str(did or '')[:12]} "
              f"({'accepted' if newly else 'already accepted'}); "
              f"cluster-present={present}")
        if "--watch" in args and did:
            return _enroll_watch(did, mac)
        return 0

    if sub == "preauth":
        pub = _gs_opt(args, "--pubkey")
        if pub and pub.startswith("@"):
            try:
                with open(pub[1:], encoding="utf-8") as fh:
                    pub = fh.read()
            except OSError as e:
                print(f"theia enroll preauth: --pubkey {e}", file=sys.stderr)
                return 1
        if not pub:
            print("theia enroll preauth: --pubkey <pem|@file> required.", file=sys.stderr)
            return 2
        body: dict = {"pubkey": pub}
        cid = _gs_opt(args, "--id")
        if cid: body["controller_id"] = cid
        for k, flag in (("name", "--name"), ("fleet", "--fleet"),
                        ("description", "--description")):
            v = _gs_opt(args, flag)
            if v:
                body[k] = v
        code, r = _gs("POST", "/api/devices/preauthorize", body)
        if code != 200:
            print(f"theia enroll preauth: [{code}] {r}", file=sys.stderr)
            return 1
        cid = r.get("controller_id") if isinstance(r, dict) else None
        print(f"theia enroll: preauthorized — controller id {cid} "
              f"(board auto-accepts when it reports this identity + key)")
        return 0

    if sub == "identity":
        if len(args) < 3:
            print("theia enroll identity: needs <host> <uuid>.", file=sys.stderr)
            return 2
        code, r = _gs("POST", "/api/devices/set-identity",
                      {"host": args[1], "controller_id": args[2]})
        if code != 200:
            print(f"theia enroll identity: [{code}] {r}", file=sys.stderr)
            return 1
        print(f"theia enroll: set identity of {args[1]} → {args[2]} "
              f"(mender-auth restarted on the board)")
        return 0

    print(f"theia enroll: unknown subcommand '{sub}' "
          f"(pending|connect|preauth|identity|probe).", file=sys.stderr)
    return 2


def _enroll_watch(device_id, mac) -> int:
    """Poll the device's Observability presence until it warms up in the cluster.
    Mender-accept is immediate; TIPC/com presence appears on the next self-publish
    poll. Best-effort; returns 0 either way (accept already succeeded)."""
    import time
    for _ in range(18):   # ~3 min
        _code, devs = _gs("GET", "/api/devices")
        rows = (devs.get("devices", []) if isinstance(devs, dict) else devs) or []
        row = next((r for r in rows if isinstance(r, dict) and r.get("id") == device_id), None)
        obs = (devs.get("observed", {}) if isinstance(devs, dict) else {}) or {}
        present = bool(row and row.get("base_version")) or \
            any(obs.get("by_name", {}).values()) if isinstance(obs, dict) else False
        if present:
            print(f"  {mac}: present in Observability cluster")
            return 0
        time.sleep(10)
    print(f"  {mac}: accepted, but not yet visible in the cluster (warms up on next poll)")
    return 0


def cmd_fleet(args: list[str]) -> int:
    """List the fleet — the CLI analog of the GS device table (the Fleet view).

    Subcommands (default: list):
      theia fleet [list] [--fleet F | --group G]   every enrolled device
      theia fleet types                            the device Type options
      theia fleet groups                           the named groups + counts
      theia fleet group <device> <group>           move a device into a group
      theia fleet ungroup <device> [group]         remove a device from its group

    The device rows show: name, fleet (hardware class), base_version (the
    live-reported runtime), reachable IP, group, pinned. Env: $THEIA_GS_URL,
    $THEIA_GS_KEY (group/ungroup mutate)."""
    if "-h" in args or "--help" in args:
        print(cmd_fleet.__doc__, file=sys.stderr)
        return 0
    sub = args[0] if args and not args[0].startswith("--") else "list"

    if sub in ("group", "ungroup"):
        if len(args) < 2:
            print(f"theia fleet {sub}: needs <device>"
                  f"{' <group>' if sub == 'group' else ' [group]'}.", file=sys.stderr)
            return 2
        did = _gs_device_id(args[1])
        if not did:
            print(f"theia fleet {sub}: no device '{args[1]}' known.", file=sys.stderr)
            return 1
        if sub == "group":
            if len(args) < 3:
                print("theia fleet group: needs <group>.", file=sys.stderr)
                return 2
            grp = args[2]
            code, r = _gs("POST", f"/api/devices/{did}/group", {"group": grp})
            if code != 200:
                print(f"theia fleet group: [{code}] {r}", file=sys.stderr)
                return 1
            print(f"theia fleet: {args[1]} → group '{grp}'")
            return 0
        # ungroup — group name is the membership key; resolve from the device if omitted
        grp = args[2] if len(args) > 2 else None
        if not grp:
            _c, devs = _gs("GET", "/api/devices")
            rows = (devs.get("devices", []) if isinstance(devs, dict) else devs) or []
            row = next((x for x in rows if isinstance(x, dict) and x.get("id") == did), {})
            grp = row.get("group")
            if not grp:
                print(f"theia fleet ungroup: {args[1]} is in no group.", file=sys.stderr)
                return 1
        code, r = _gs("DELETE", f"/api/devices/{did}/group?group={grp}")
        if code != 200:
            print(f"theia fleet ungroup: [{code}] {r}", file=sys.stderr)
            return 1
        print(f"theia fleet: {args[1]} removed from group '{grp}'")
        return 0

    if sub == "types":
        code, r = _gs("GET", "/api/devices/types")
        if code != 200:
            print(f"theia fleet types: [{code}] {r}", file=sys.stderr)
            return 1
        print("types: " + ", ".join(r.get("types", []) if isinstance(r, dict) else []))
        return 0

    if sub == "groups":
        code, r = _gs("GET", "/api/devices/groups/list")
        if code != 200:
            print(f"theia fleet groups: [{code}] {r}", file=sys.stderr)
            return 1
        groups = r.get("groups", []) if isinstance(r, dict) else []
        if not groups:
            print("(no groups)")
            return 0
        for g in groups:
            if isinstance(g, dict):
                print(f"  {g.get('name')}  ({g.get('count', '?')} device(s))")
            else:
                print(f"  {g}")
        return 0

    # list
    code, devs = _gs("GET", "/api/devices")
    if code != 200:
        print(f"theia fleet: [{code}] {devs}", file=sys.stderr)
        return 1
    rows = (devs.get("devices", []) if isinstance(devs, dict) else devs) or []
    want_fleet, want_group = _gs_opt(args, "--fleet"), _gs_opt(args, "--group")
    print(f"  {'NAME':<14} {'FLEET':<13} {'RUNTIME':<20} {'IP':<15} GROUP")
    shown = 0
    for r in rows:
        if not isinstance(r, dict):
            continue
        if want_fleet and r.get("fleet") != want_fleet:
            continue
        if want_group and r.get("group") != want_group:
            continue
        pin = " 📌" if r.get("pinned") else ""
        print(f"  {r.get('name',''):<14} {r.get('fleet') or '-':<13} "
              f"{r.get('base_version') or '-':<20} {r.get('reachable_ip') or '-':<15} "
              f"{r.get('group') or ''}{pin}")
        shown += 1
    if not shown:
        print("(no devices match)")
    return 0


def cmd_releases(args: list[str]) -> int:
    """List / pin / delete published builds — the CLI analog of the GS Releases tab.

    A release is a published, S3-vendored build. TWO kinds + roles:
      base    the runtime plane — platform builds per ABI (key = <ver>-<abi>)
      app     the SWP plane — the user's Applications (fleet/app/version)
      roles   per-board role .mender bundles (L4-C campaign; list-only)

    List (bare = base + app; a kind narrows it):
      theia releases                 base + app (the deployable release kinds)
      theia releases base            runtime builds
      theia releases app             Application SWPs (+ requires_runtime)
      theia releases roles           role bundles

    Pin / unpin (an operator delete-guard, a `.pinned` marker in S3):
      theia releases pin   base <key>                 e.g. 0.3.0-noble-amd64
      theia releases unpin base <key>
      theia releases pin   app  <fleet> <app> <ver>
      theia releases unpin app  <fleet> <app> <ver>

    Delete (GUARDED — a pinned build 409s, unpin first):
      theia releases delete base <key>
      theia releases delete app  <fleet> <app> <ver>

    `L` = locked (deployed → immutable; re-iterate = a new version, never a
    clobber). `P` = pinned. Combined bundles are a SEPARATE verb: `theia
    distributions`. Env: $THEIA_GS_URL, $THEIA_GS_KEY (pin/delete mutate)."""
    if "-h" in args or "--help" in args:
        print(cmd_releases.__doc__, file=sys.stderr)
        return 0

    if args and args[0] in ("pin", "unpin"):
        return _releases_pin(args[0] == "pin", args[1:])
    if args and args[0] == "delete":
        return _releases_delete(args[1:])

    kind = args[0] if args and not args[0].startswith("--") else None
    # aliases: runtime==base, apps==app (back-compat / GS vocabulary).
    if kind in ("runtime",):
        kind = "base"
    if kind in ("apps",):
        kind = "app"

    def _list_base() -> int:
        code, r = _gs("GET", "/api/planes/runtime")
        if code != 200:
            print(f"theia releases base: [{code}] {r}", file=sys.stderr)
            return 1
        rel = r.get("releases", []) if isinstance(r, dict) else []
        print("base (runtime) releases:")
        for x in rel:
            if not isinstance(x, dict) or "_error" in x:
                continue
            marks = ("L" if x.get("locked") else " ") + ("P" if x.get("pinned") else " ")
            print(f"  [{marks}] {x.get('key') or x.get('version')}")
        return 0

    def _list_app() -> int:
        code, r = _gs("GET", "/api/planes/apps")
        if code != 200:
            print(f"theia releases app: [{code}] {r}", file=sys.stderr)
            return 1
        tree = r.get("tree", {}) if isinstance(r, dict) else {}
        print("app (Application) releases:")
        if not tree:
            print("  (none)")
            return 0
        for fleet, apps in tree.items():
            print(f"  {fleet}:")
            for app, vers in apps.items():
                for v in vers:
                    marks = ("L" if v.get("locked") else " ") + ("P" if v.get("pinned") else " ")
                    rr = v.get("requires_runtime") or "-"
                    print(f"    [{marks}] {app} {v.get('version')}  "
                          f"(arity {v.get('arity')}, needs base {rr})")
        return 0

    if kind == "base":
        return _list_base()
    if kind == "app":
        return _list_app()
    if kind == "roles":
        code, r = _gs("GET", "/api/planes/roles")
        if code != 200:
            print(f"theia releases roles: [{code}] {r}", file=sys.stderr)
            return 1
        tree = r.get("tree", {}) if isinstance(r, dict) else {}
        if not tree:
            print("(no roles)")
            return 0
        for fleet, vers in tree.items():
            print(f"{fleet}:")
            for ver, roles in vers.items():
                names = ", ".join(x.get("role", "?") for x in roles)
                lock = "L" if any(x.get("locked") for x in roles) else " "
                print(f"  [{lock} ] {ver}: {names}")
        return 0
    if kind in ("distributions", "dist"):
        print("theia releases: distributions are a separate verb now — "
              "use `theia distributions [list]`.", file=sys.stderr)
        return 2
    if kind is None:
        rc = _list_base()
        print()
        return _list_app() or rc

    print(f"theia releases: unknown kind '{kind}' (base|app|roles).",
          file=sys.stderr)
    return 2


def _releases_ref(kind: str, rest: list[str], verb: str):
    """Resolve a (kind, args) into (path, body, label) for a pin/delete call, or
    None on a usage error (already printed). base <key> | app <fleet> <app> <ver>."""
    if kind == "base":
        if len(rest) < 1:
            print(f"theia releases {verb} base: needs <key> "
                  f"(e.g. 0.3.0-noble-amd64).", file=sys.stderr)
            return None
        return "/api/planes/runtime", {"key": rest[0]}, rest[0]
    if kind == "app":
        if len(rest) < 3:
            print(f"theia releases {verb} app: needs <fleet> <app> <version>.",
                  file=sys.stderr)
            return None
        return ("/api/planes/apps",
                {"fleet": rest[0], "app": rest[1], "version": rest[2]},
                f"{rest[0]}/{rest[1]}/{rest[2]}")
    if kind == "roles":
        print(f"theia releases {verb}: the roles plane has no {verb} action "
              f"(role bundles prune with their fleet/version).", file=sys.stderr)
        return None
    print(f"theia releases {verb}: unknown kind '{kind}' (base|app).",
          file=sys.stderr)
    return None


def _releases_pin(pin: bool, args: list[str]) -> int:
    """theia releases {pin|unpin} <kind> <ref...> — set/clear the S3 delete-guard."""
    verb = "pin" if pin else "unpin"
    if not args:
        print(f"theia releases {verb}: needs <kind> (base|app) + ref.",
              file=sys.stderr)
        return 2
    kind = "base" if args[0] in ("base", "runtime") else \
           "app" if args[0] in ("app", "apps") else args[0]
    ref = _releases_ref(kind, args[1:], verb)
    if ref is None:
        return 2
    path, body, label = ref
    code, r = _gs("POST", f"{path}/pin", {**body, "pinned": pin})
    if code != 200:
        detail = str(r.get("detail", "")) if isinstance(r, dict) else str(r)
        print(f"theia releases {verb} {kind}: [{code}] {detail or r}",
              file=sys.stderr)
        return 1
    print(f"theia releases: {verb}ned {kind} {label}")
    return 0


def _releases_delete(args: list[str]) -> int:
    """theia releases delete <kind> <ref...> — remove a published build.
    Guarded GS-side: a pinned build 409s (unpin first)."""
    if not args:
        print("theia releases delete: needs <kind> (base|app) + ref.",
              file=sys.stderr)
        return 2
    kind = "base" if args[0] in ("base", "runtime") else \
           "app" if args[0] in ("app", "apps") else args[0]
    ref = _releases_ref(kind, args[1:], "delete")
    if ref is None:
        return 2
    path, body, label = ref
    code, r = _gs("DELETE", path, body)
    if code != 200:
        detail = str(r.get("detail", "")) if isinstance(r, dict) else str(r)
        hint = "  (unpin it first)" if "pin" in detail.lower() else ""
        print(f"theia releases delete {kind}: [{code}] {detail or r}{hint}",
              file=sys.stderr)
        return 1
    n = r.get("deleted_objects", "?") if isinstance(r, dict) else "?"
    print(f"theia releases: deleted {kind} {label} ({n} object(s))")
    return 0


def cmd_distributions(args: list[str]) -> int:
    """Distribution bundles — the CLI analog of the GS Distributions tab.

    A Distribution binds per-role builds into one deployable unit:
    {name, version, roles:[{role, abi, base(runtime) build, app(swp) build}]}. It
    is what `theia deploy <distribution> <device>` consumes. Distinct from a
    `release` (a single base or app build) — a Distribution COMBINES them.

    Subcommands (default: list):
      theia distributions [list]
      theia distributions create <name> <version>
                          --role <role>:<abi>:<base_key>[:<app_swp>] ...
      theia distributions delete <name> <version>

    create takes one --role per role (arity = number of roles); each is
    role:abi:base_build[:app_swp], e.g.
      --role central:noble-amd64:0.3.0-noble-amd64:base-0.1.0-noble-amd64
    Env: $THEIA_GS_URL, $THEIA_GS_KEY (create/delete mutate)."""
    if "-h" in args or "--help" in args:
        print(cmd_distributions.__doc__, file=sys.stderr)
        return 0
    sub = args[0] if args and not args[0].startswith("--") else "list"

    if sub == "list":
        code, r = _gs("GET", "/api/planes/distributions")
        if code != 200:
            print(f"theia distributions: [{code}] {r}", file=sys.stderr)
            return 1
        dists = r.get("distributions", r) if isinstance(r, dict) else r
        if not dists or not isinstance(dists, list):
            print("(no distributions)")
            return 0
        print("distributions:")
        for d in dists:
            if not isinstance(d, dict) or "_error" in d:
                continue
            roles = d.get("roles", [])
            rstr = ", ".join(f"{x.get('role')}:{x.get('abi','?')}→"
                             f"{x.get('runtime_build','?')}"
                             f"+{x.get('swp_build') or x.get('app_build','')}"
                             for x in roles)
            print(f"  {d.get('name')} {d.get('version')}  [{rstr}]")
        return 0

    if sub == "create":
        pos = [a for a in args[1:] if not a.startswith("--")]
        if len(pos) < 2:
            print("theia distributions create: needs <name> <version> "
                  "(+ >=1 --role).", file=sys.stderr)
            return 2
        name, version = pos[0], pos[1]
        roles = []
        for i, a in enumerate(args):
            if a == "--role" and i + 1 < len(args):
                spec = args[i + 1]
                parts = spec.split(":")
                if len(parts) < 3:
                    print(f"theia distributions create: bad --role '{spec}' "
                          f"(want role:abi:base_build[:app_swp]).", file=sys.stderr)
                    return 2
                role, abi, base = parts[0], parts[1], parts[2]
                app = parts[3] if len(parts) > 3 else ""
                roles.append({"role": role, "abi": abi,
                              "runtime_build": base, "swp_build": app})
        if not roles:
            print("theia distributions create: needs >=1 --role "
                  "role:abi:base_build[:app_swp].", file=sys.stderr)
            return 2
        code, r = _gs("POST", "/api/planes/distributions",
                      {"name": name, "version": version, "roles": roles})
        if code != 200:
            detail = str(r.get("detail", "")) if isinstance(r, dict) else str(r)
            print(f"theia distributions create: [{code}] {detail or r}",
                  file=sys.stderr)
            return 1
        print(f"theia distributions: created {name}:{version} "
              f"(arity {r.get('arity', len(roles)) if isinstance(r, dict) else len(roles)})")
        return 0

    if sub == "delete":
        pos = [a for a in args[1:] if not a.startswith("--")]
        if len(pos) < 2:
            print("theia distributions delete: needs <name> <version>.",
                  file=sys.stderr)
            return 2
        code, r = _gs("DELETE", "/api/planes/distributions",
                      {"name": pos[0], "version": pos[1]})
        if code != 200:
            detail = str(r.get("detail", "")) if isinstance(r, dict) else str(r)
            print(f"theia distributions delete: [{code}] {detail or r}",
                  file=sys.stderr)
            return 1
        n = r.get("deleted_objects", "?") if isinstance(r, dict) else "?"
        print(f"theia distributions: deleted {pos[0]}:{pos[1]} ({n} object(s))")
        return 0

    print(f"theia distributions: unknown subcommand '{sub}' (list|create|delete).",
          file=sys.stderr)
    return 2


def cmd_target(args: list[str]) -> int:
    """Manage a deploy target device — the CLI analog of the GS Target actions.

    Subcommands:
      theia target list                every target + its manageable state
      theia target pin   <device>      guard the device from deletion
      theia target unpin <device>      remove the guard
      theia target delete <device>     decommission (Mender delete) — GUARDED:
                                       a pinned device must be unpinned first
      theia target clear  [device]     clear FINISHED deploy history (Action
                                       History). No device = GLOBAL prune.

    <device> is a NAME (rig-a) or GS id. delete is the inverse of enroll —
    the board leaves the fleet. Env: $THEIA_GS_URL, $THEIA_GS_KEY."""
    if not args or "-h" in args or "--help" in args:
        print(cmd_target.__doc__, file=sys.stderr)
        return 0 if ("-h" in args or "--help" in args) else 2
    sub = args[0]

    if sub == "list":
        code, devs = _gs("GET", "/api/devices")
        if code != 200:
            print(f"theia target list: [{code}] {devs}", file=sys.stderr)
            return 1
        rows = (devs.get("devices", []) if isinstance(devs, dict) else devs) or []
        if not rows:
            print("(no targets)")
            return 0
        # target-management view: id + manageable state (pin/runtime/app) + a
        # ghost flag for empty-inventory orphans (accepted auth-set, no runtime —
        # the `fleet` view hides these, but they ARE deletable targets).
        print(f"  {'NAME':<20} {'ID':<14} {'RUNTIME':<20} {'PIN':<4} STATE")
        for r in rows:
            if not isinstance(r, dict):
                continue
            name = r.get("name") or r.get("mac") or "?"
            did = str(r.get("id") or "")[:12]
            runtime = r.get("base_version") or "—"
            pin = "📌" if r.get("pinned") else ""
            # ghost = accepted in deviceauth but no inventory (no fleet/runtime) —
            # a stale re-enrol orphan; `target delete` purges it.
            ghost = (not r.get("fleet")) and (not r.get("base_version")) \
                and r.get("auth_status") == "accepted"
            state = "GHOST (deletable orphan)" if ghost else (r.get("auth_status") or "")
            print(f"  {name:<20} {did:<14} {runtime:<20} {pin:<4} {state}")
        return 0

    if sub == "clear":
        body = {}
        if len(args) > 1 and not args[1].startswith("--"):
            # scope the colony prune to this device's rig name
            body["rig"] = args[1]
        code, r = _gs("POST", "/api/deployments/clear", body)
        if code != 200:
            print(f"theia target clear: [{code}] {r}", file=sys.stderr)
            return 1
        n = r.get("colony_pruned", "?") if isinstance(r, dict) else "?"
        scope = "global" if not body.get("rig") else body["rig"]
        print(f"theia target: cleared finished history ({scope}) — {n} base action(s) pruned")
        return 0

    if sub in ("pin", "unpin", "delete"):
        if len(args) < 2:
            print(f"theia target {sub}: needs <device>.", file=sys.stderr)
            return 2
        did = _gs_device_id(args[1])
        if not did:
            print(f"theia target {sub}: no device '{args[1]}' known.", file=sys.stderr)
            return 1
        if sub == "delete":
            code, r = _gs("DELETE", f"/api/devices/{did}")
            if code != 200:
                # the GS purge is honest now: a stuck/orphan record that couldn't
                # be cleared returns 502 "decommission incomplete" (not a false
                # 200). Surface the pin-guard hint + the incomplete case distinctly.
                detail = str(r.get("detail", "")) if isinstance(r, dict) else str(r)
                extra = ""
                if "pin" in detail.lower():
                    extra = f"  (unpin it first: `theia target unpin {args[1]}`)"
                print(f"theia target delete: [{code}] {detail or r}{extra}",
                      file=sys.stderr)
                return 1
            # report what actually cleared — an orphaned accepted auth-set (a stale
            # re-enrol) is purged too, so this is no longer a silent no-op.
            cleared = r.get("auth_sets_cleared", []) if isinstance(r, dict) else []
            tail = f" ({len(cleared)} auth-set(s) cleared)" if cleared else ""
            print(f"theia target: decommissioned {args[1]} — left the fleet{tail}")
            return 0
        code, r = _gs("POST", f"/api/devices/{did}/pin", {"pinned": sub == "pin"})
        if code != 200:
            print(f"theia target {sub}: [{code}] {r}", file=sys.stderr)
            return 1
        print(f"theia target: {args[1]} {'pinned' if sub == 'pin' else 'unpinned'}")
        return 0

    print(f"theia target: unknown subcommand '{sub}' (list|pin|unpin|delete|clear).",
          file=sys.stderr)
    return 2


COMMANDS = {
    "init":        (cmd_init,        "scaffold the CWD as a Theia consuming workspace (source or /opt/theia)"),
    "rig":         (cmd_rig,         "docker compose {up|down|status} the deploy stack (status: containers + live rtdb cluster)"),
    # The colony deploy-adapter is driven through the (stateless, S3-backed) GS
    # API, not a local repo: `provision` runs the runtime/base plane (colony
    # orchestrate over SSH — runtime debs + the systemd unit); `deploy`/`rollout`
    # ship the app plane on top. theia emits the per-rig bundle via manifest/dist.
    "provision":   (cmd_provision,   "<rig> [--version V --host H --watch] | status [rig] | --list — colony runtime-plane install (debs + systemd unit), no app"),
    "install":     (cmd_install,     "build + populate install/<machine>/ (local host)"),
    "clean":       (cmd_clean,       "remove install/ + dist/manifest/; --bazel also runs bazel clean"),
    "stage-local": (cmd_install,     "alias for `install` (back-compat)"),
    "start":       (cmd_start,       "run the staged supervisor from install/<machine>/ (foreground; -d to background)"),
    "stop":        (cmd_stop,        "stop the supervisor started by `theia start` (graceful)"),
    "cast":        (cmd_cast,        "cast <node> <msg> --data '{json}' [--instance N|--machine M] (test/demo)"),
    "call":        (cmd_call,        "call <node> <op> --data '{json}' [--instance N|--machine M] — prints reply (test/demo)"),
    "tap":         (cmd_tap,         "{record|replay|info} <dir> [--tipc IF,..] [--rds /W/s,..] [--instance N] — record/replay interfaces + streams"),
    "manifest":    (cmd_manifest,    "rig.py → dist/manifest/*.json (sole rig entry for deploy)"),
    "dist":        (cmd_dist,        "<target> [--arch A] — build debs from manifest (runtime deb-set or per-machine app bundle)"),
    "build-debs":  (cmd_build_debs,  "[--arch A] [--distro D] [--rpm] — build the local dev .deb set (framework/runtime/services/rf → dist/debian/)"),
    "release":     (cmd_release,     "<target> [--s3 URL] — push the runtime plane to S3 (target REQUIRED; local debs → `build-debs`)"),
    "release-swp": (cmd_release_swp, "build + publish a user-ws Software Package (day-2 Mender OTA; --deb → host-local release deb)"),
    "release-app": (cmd_release_swp, "alias for release-swp (deprecated)"),
    "release-role": (cmd_release_role, "build + publish a per-board role .mender (L4-C vehicle campaign)"),
    "release-list": (cmd_release_list, "list host-local releases under /opt/theia/releases + mark current (dev A/B)"),
    "release-flip": (cmd_release_flip, "flip current → a host-local release + restart supervisor (dev regression A/B)"),
    "enroll":      (cmd_enroll,      "{pending|connect|preauth|identity|probe} — onboard a board into the fleet (GS Connect); stable identity + --watch"),
    "fleet":       (cmd_fleet,       "[list|types|groups|group|ungroup] — the enrolled-device table + group actions (GS Fleet view)"),
    "deploy":      (cmd_deploy,      "<distribution> <device> [--publish --watch] | status [device] | --list — GS two-plane deploy (runtime+SWP)"),
    "rollout":     (cmd_rollout,     "{create|advance|status|abort|list|delete} — phased app-SWP rollout across a fleet (GS Rollouts)"),
    "models":      (cmd_models,      "{push|list} — versioned ML model plane (onnx/engines/LUTs) on S3, out-of-band from code"),
    "releases":    (cmd_releases,    "[base|app|roles] | {pin|unpin|delete} <kind> <ref> — published S3 builds (GS Releases tab)"),
    "distributions": (cmd_distributions, "{list|create|delete} — Distribution bundles (base+app per role) (GS Distributions tab)"),
    "target":      (cmd_target,      "{list|pin|unpin|delete|clear} — manage/decommission a deploy target (GS Target actions)"),
    "cert":        (cmd_cert,        "{generate|copy} the SWP signing keypair; copy ships the PUBLIC verify key to colony via S3"),
    "compdb":      (cmd_compdb,      "regen compile_commands.json from bazel (clangd)"),
    "observer":    (cmd_observer,    "launch the supervisor-GUI against the local cluster (always mTLS)"),
}


def _usage() -> None:
    print("usage: theia <command> [args...]\n\ncommands:", file=sys.stderr)
    for name, (_fn, desc) in COMMANDS.items():
        print(f"  {name:<12} {desc}", file=sys.stderr)
    print("\n(.art / codegen lives on `artheia` — run `artheia --help`.)",
          file=sys.stderr)


def main(argv: list[str]) -> int:
    if not argv or argv[0] in ("-h", "--help"):
        _usage()
        return 0 if argv else 2
    # Hidden hook: emit the verb list (one per line) for shell completion, so
    # env.sh's completion stays in lockstep with COMMANDS instead of hardcoding
    # a list that drifts. No chdir / workspace needed.
    if argv[0] == "__complete":
        print("\n".join(COMMANDS))
        return 0
    name, rest = argv[0], argv[1:]
    entry = COMMANDS.get(name)
    if entry is None:
        print(f"theia: unknown command {name!r}\n", file=sys.stderr)
        _usage()
        return 2
    fn, _desc = entry
    # Preserve the caller's CWD before chdir — `init` scaffolds THERE, not in
    # the Theia checkout. Every other verb wants workspace-relative paths.
    os.environ.setdefault("THEIA_INVOCATION_CWD", str(Path.cwd()))
    os.chdir(WORKSPACE)  # bazel / compose / ansible paths are workspace-relative
    return fn(rest)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
