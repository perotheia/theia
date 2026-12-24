---
name: theia
description: Refresher for agents working in the theia framework — the AUTOSAR-Adaptive-style platform (Functional Clusters on the Theia C++ actor runtime, modeled in the artheia .art DSL). Orients you to the layout, the build, the consuming-workspace flow AND the reusable-package flow (theia init --kind ws|package), and where to dig deeper. Args: (none) — read top-to-bottom, then load a reference under references/ for the task at hand.
---

Theia is a AUTOSAR-Adaptive-Platform-style
**Functional Clusters (FCs)** running as supervised processes on a custom
C++ **actor runtime** ("the Theia runtime"), with the whole system modeled
in the **artheia** `.art` DSL and built with Bazel.

It's a **standalone git repo** (`theia`) with `artheia/`, `rf-theia/` and
`third_party/etcd-cpp-apiv3/` as **git submodules** — NOT a Google-`repo`
monorepo any more (that split happened; some on-disk `gateway/` / `vendor/`
dirs are gitignored legacy repo-sync leftovers, not part of the framework).
A user builds their own apps in a SEPARATE **consuming workspace** scaffolded
by `theia init` (see "Consuming workspaces" below). CI scaffolds, builds and
runs such workspaces on every push (`ci/run.sh`, see `ci/README.md`).

Read this page to orient. For a specific task, load the matching reference:

| You're doing… | Read |
| --- | --- |
| **Removing / simplifying / rewriting code** (read first) | [references/requirements.md](references/requirements.md) — functional vs non-functional |
| Writing or editing `.art` files | [references/art-lang-grammar.md](references/art-lang-grammar.md) |
| Writing or editing a deploy rig (`manifest/<rig>/rig.py`): the DeploymentLayer / Append-Remove monoid algebra | [references/manifest-py-syntax.md](references/manifest-py-syntax.md) |
| Generating / regenerating an application C++ (lib/main/impl) | [references/artheia-gen-fc.md](references/artheia-gen-fc.md) |
| Writing a process in **Go** (`artheia gen-go`, `theia init --with-go`): the runtime, its rules, what is not supported | [references/go.md](references/go.md) |
| Regenerating the system: .art → manifests (stages 1–2) | [the wiki's manifest page](https://github.com/perotheia/theia/wiki/Deployment-Manifest-Generation-and-Serialization) |
| Bazel build: rig extension, FC daemons, bundles | [references/build-system.md](references/build-system.md) |
| Provisioning & orchestration: the `theia manifest → dist → release → provision` flow (per-machine `.deb`, the runtime plane on S3, provisioning through the Ground Station), **and the fleet path — the colony web API** (S3-exclusive, GS-driven provision/orchestrate/cleanup; role-keyed master/zonal) | [references/provision-orchestrate.md](references/provision-orchestrate.md) |
| Deployment: the installable `.deb` framework (dev/runtime/services/workspace split, `theia build-debs`, `/opt/theia`) | [references/deployment.md](references/deployment.md) |
| Fleet ops from the CLI: `theia enroll` / `fleet` / `releases` / `deploy` / `rollout` / `target` — the command-line analog of the WHOLE GS web UI (onboard, inventory, releases, two-plane deploy, phased rollout, decommission) | [references/fleet-deploy-cli.md](references/fleet-deploy-cli.md) |
| AUTOSAR PSP import: DBC/FIBEX → `.art` + netgraph | [references/autosar.md](references/autosar.md) |
| Config schema migration: per-node `config <Msg>` evolution, transform.json, gen-transform plugin, the dev workflow + RF wrapper | [references/migration.md](references/migration.md) |

Always run artheia with the workspace venv on PATH:
`PATH="$PWD/.venv/bin:$PATH" artheia …`. It is editable-installed
(`pip install -e artheia/`), so edits to `artheia/artheia/**.py` take
effect immediately.

## The abstraction ladder

Everything in `.art` rests on three primitives. Internalize them:

| Primitive | Is a | Owns |
| --- | --- | --- |
| **node** | thread | one TIPC `type/instance`, ports, a `GenServer`/`GenStateM`/`GenRunnable` |
| **composition** | process (one executable) | prototypes (node instances) + in-process wiring (`connect`) |
| **cluster** | distribution bundle | compositions + inter-process wiring; the deploy/packaging unit |


## Repository map

Standalone `theia` git repo (+ `artheia`/`rf-theia`/`etcd` submodules). Major dirs:

- **`system/`** — the **virtual root** of the `system` package and the
  aggregation point everything resolves against. `system/system.art`
  (`cluster Platform`); real directories that mirror the package FQN 1:1:
  `system/services/` (`cluster.art` + one `<fc>/{package,component}.art`
  per FC), `system/supervisor/`, `system/platform/runtime/`. The framework
  root has **no app cluster** — `system.apps` belongs to a consuming workspace.
- **`services/`** — the FCs' C++: `services/<fc>/{lib,main,impl}/`
  (generated + hand-owned), 16 with a daemon. Their spec is
  `system/services/<fc>/{package,component}.art`; the services manifest
  (python) is `manifest/services/`.
- **`platform/`** — the C++ **runtime** (`platform/runtime/`), the
  **supervisor** (`platform/supervisor/`), and `platform/proto/` (committed
  `.proto` + `.options`; the `.pb.*` are gitignored, genrule-derived).
  Framework-only now — holds `system/services` + `system/supervisor` proto,
  **no `system/apps`** (a workspace carries its own proto under `proto/`).
  (The **gateway** moved OUT to a consuming workspace.)
- **`ci/`** — the user-flow harness: `ci/run.sh` scaffolds consuming
  workspaces with `theia init` under `ci/.work/` (gitignored), grafts the
  seeds (`ci/seeds/`, `ci/demo/`), builds and runs them (`ci/README.md`).
- **`artheia/`** — **submodule** (`perotheia/artheia`). The `.art` grammar,
  parser/resolver, code generators, manifest model, LSP.
  Commit/push it independently of theia, then bump the submodule pin.
- **`tools/`** — `tdb`/`rtdb` (Python debug CLIs over the .art-driven probe),
  `supervisor-gui` (wx observer GUI).
- **`rf-theia/`** — **submodule**: the Robot Framework harness (a library).
- **`testing/`** — the `.robot` scenarios that test this repo
  (`testing/scenarios/`); self-tests under `testing/scenarios/_selftest/`.
- **`rules/`** — Bazel rules (`rig.bzl` module extension, `config/`
  platforms, `deb.bzl` / `rpm.bzl` (the `.deb` and `.rpm` packagers), `psp.bzl`).
- **`packaging/theia/`** — the ROS2-style `.deb` package set (framework/
  runtime/-dev/services/-dev); see deployment.md.
- **`contrib/`** — the agent skills (`contrib/skills/`, incl. this one), the
  editor clients for `.art` (`contrib/editors/`), `contrib/tipc-tegra/`.

## Consuming workspaces (`theia init`) — end to end

A user does **not** edit Theia's own tree to build an app. They scaffold a
SEPARATE **consuming workspace** (the catkin / `colcon` analogue) bound to a
sibling Theia checkout (later, an installed `/opt/theia` prefix). The flow:

```sh
# 0. put a Theia checkout on PATH — exports THEIA_ROOT, prepends its venv +
#    the `theia` launcher, adds artheia to PYTHONPATH.
cd ~/my_ws                             # your (empty) workspace repo
source ../theia/env.sh                 # source-checkout activation (the ROS
                                       # `setup.bash` analogue); the deb ships
                                       # /opt/theia/setup.sh instead

# 1. scaffold this dir as a workspace bound to $THEIA_ROOT. --name is the app,
#    its source package and the manifest target (default: the directory's name).
theia init --name apps                 # bare: supervisor + your own apps
#   or:  theia init --name apps --with-services   # + the platform services (cluster Services)

# 2. (optional) author an app: add a composition to
#    system/apps/component.art (the scaffold ships one placeholder), then
#    generate its C++ + proto:
artheia gen-fc system/apps/component.art --out apps --proto-out proto

# 3. emit + serialize the manifests, install the runtime layout, run it.
#    `theia init` scaffolds manifest/<name>/rig.py — the one-machine smoke-test
#    target addressed as `<name>`. Real per-target rigs (manifest/single/rig.py, …)
#    come later, sit beside it and are run as `theia manifest <target>`.
artheia gen-manifest system/apps/component.art manifest/apps/manifest.py
theia manifest apps && theia install apps && theia start
```

What `theia init --name <name>` creates in the CWD (never overwriting):
`system/system.art` (the workspace aggregator),
`system/<name>/{package,component}.art` (the workspace's **own** app package,
`system.<name>`, with one placeholder node and composition — the REAL,
canonical app source, mapped 1:1 from the FQN: **no `apps/system/apps`
indirection, no symlink**), `manifest/<name>/rig.py` (the one-machine rig;
gen-manifest writes `manifest/<name>/manifest.py`), `apps/` (home for the
generated C++ via `gen-fc --out apps`), `proto/` (home for the generated proto
via `gen-fc --proto-out proto`), a Bazel module (`MODULE.bazel`, `.bazelrc`,
`.bazelversion`, the proto `BUILD`s), and `setup_local.sh`, `.mcp.json`,
`.gitignore`, `deploy/{registry,config}/`, `README.md`. It's idempotent —
re-run it any time (e.g. to add `--with-services`). Theia itself is **not
vendored**. A bare workspace plants **no** framework symlinks (the supervisor
is staged from `$THEIA_ROOT` at manifest/install time); only `--with-services`
links `system/platform/runtime`, `system/supervisor`, `system/services` and
`system/platform/msgs` into `$THEIA_ROOT`, so a Theia bump is a re-source, not
a re-copy. `.theia` records the bound `THEIA_ROOT` and the name.

How `theia` resolves work in a consuming workspace (`theia.py`):
- **WORKSPACE** = `$THEIA_WORKSPACE` when it is set, else where you ran `theia`
  (`$THEIA_INVOCATION_CWD`); **THEIA_ROOT** = the framework. `env.sh` sets
  `THEIA_WORKSPACE` to the directory it was sourced from, and `theia` uses that
  over the current directory: **source `env.sh` again in every workspace you
  `cd` into** (or source that workspace's `setup_local.sh`, which pins its own
  directory from anywhere).
- `_is_framework_target` partitions Bazel labels: `//platform/…` and
  `//services/…` build in **THEIA_ROOT**; your `//apps/…` build in **WORKSPACE**
  against `@pero_theia` (via `local_path_override`).
- `theia start` exports `LD_LIBRARY_PATH`
  (`$THEIA_ROOT/third_party/etcd-cpp-apiv3/install/lib`, `/opt/theia/lib`) so
  `per` finds `libetcd-cpp-api.so`; shutdown is one **batch SIGTERM** of all
  workers reaped against a single deadline (≈0.5 s, not N×timeout).

CI runs this same path against the real framework: `ci/run.sh` scaffolds a
workspace per scenario (s1..s7) with `theia init`, builds it and runs it.

**The platform services on your own machine.** The framework root's manifest
target (`services`) is the fleet's deployment, not a development stack. To run
the supervisor and the services locally, scaffold a workspace with
`--with-services` (CI: `ci/run.sh` s3):

```sh
cd ~/my_ws && source ../theia/env.sh
theia init --name pilot --with-services
artheia gen-fc system/pilot/component.art --out apps --proto-out proto
artheia gen-manifest system/pilot/component.art manifest/pilot/manifest.py
theia manifest pilot && theia install pilot   # from a source build, install runs `sudo setcap` on the staged supervisor
theia start -d                                # -d detaches; without it the supervisor keeps this terminal
tdb ps                                        # the services and the placeholder app
theia call PilotNode Ping --data '{}'         # the scaffold's placeholder node
theia call RdsCtl GetStatus --data '{}'
theia cast PhmGate FcHealthReport --data '{"entity":"x","level":"HealthLevel_WARNING"}'
theia call PhmGate GetHealthStatus --data '{}'
theia stop
```

- **What the machine needs:** the TIPC kernel module, an etcd at `127.0.0.1:2379`
  for `per`, and for `rds` the iceoryx broker and a pool file (wiki: Tutorial 1,
  section 1.7; `AUTOSAR-rds`). To keep a service defined but not started, set
  `run_on_start: false` for it in `deploy/config/<machine>/executor.json`
  (wiki: Tutorial 9, section 9.13).
- **Logs:** with `-d` the supervisor's output, and what its children print, is in
  `install/<machine>/supervisor.log` (the scaffold's machine is `central`). Each
  process's own log is `/tmp/theia/<process>.log`; RouDi's output is in
  `/tmp/theia/rds.log`.
- **Enum fields in `--data`** take the label of the generated proto,
  `<Enum>_<LABEL>` (`HealthLevel_WARNING`), or the number, not the bare `.art`
  label (`WARNING`).
- **`theia start` refuses** while this workspace's pid file names a live
  supervisor ("already running": `theia stop` first), and while another
  workspace's supervisor holds the same TIPC address (next section).
- **Per-machine values** go in `deploy/config/<machine>/<process>.json`; `theia
  manifest` and `theia install` merge them over the generated
  `config/<process>.json`. `${THEIA_WORKSPACE}` and `${THEIA_ROOT}` in their
  strings become this host's paths at `theia install` only.

## Several stacks on one host (`theia start --instance N`)

A host has one TIPC name table (per network namespace): a second `theia start`
would bind the supervisor's address `0x80020001:0` again, and `theia start`
refuses (it reads `tipc nametable show`). `--instance N` starts a second stack
beside the first, from another workspace:

```sh
cd ~/other_ws && source ../theia/env.sh
theia start -d --instance 2
tdb -i 2 ps
theia call PilotNode Ping --data '{}' --instance 2
theia tap record ~/rec/run1 --tipc PilotStateFeed --instance 2
```

With `--instance N` (N not 0) on a rig whose manifest gives the machine index 0
or none, the stack is isolated. What moves to N and what does not:

| Plane | Stack N |
| --- | --- |
| supervisor | its control address is `0x80020001:N`; every node's TIPC instance is shifted by N |
| process groups, heartbeats | go to the stack's own supervisor: `theia start` exports `THEIA_PG_SUPERVISOR_INSTANCE=N` to every child |
| `theia call` / `cast` | `--instance N` |
| `tdb` | `tdb -i N <verb>`; `tracecat` and `logcat` follow stack N's groups |
| `theia tap` | `--instance N` records and replays stack N's interfaces and streams |
| config | the defaults are seeded into the stack's own `per`, which keeps its own etcd keyspace, `/theia/i<N>/config/<node>` (the default stack: `/theia/config/<node>`). One etcd serves every stack |
| RDS | the process registers with RouDi as `<process>@N`, and a stream's iceoryx service is `<Writer>@N`. RouDi itself is one per host |
| logs | a `file:` log goes one directory down: `/tmp/theia/i<N>/<process>.log` |

Names in `.art`, in manifests and in code do not change. Machine N of a real
multi-machine rig is not an isolated stack: its groups are supervisor 0's and
its names stay bare.

The probe that `theia init --kind package` scaffolds (`test/<X>.robot`) calls the
node at the instance its `.art` declares, so it reaches the default stack only.
On stack N use `theia call <Node> <Op> --instance N`.

## Packages (`theia init --kind package`) — the reusable-unit flow

A **package** is the layer between the runtime and a workspace (the ROS
`runtime / libraries / workspace` split): a self-contained, independently-repo'd
**node + protocol + impl** unit — no executable of its own — that any workspace
imports and links. `theia init` has four kinds (`--kind ws|package|lib|plugin`):

- `theia init` **(`--kind ws`, default)** — a consuming **workspace** (above).
- `theia init --kind lib --name <X>` — a **vendored lib** repo: a node package
  that carries its own copy of the runtime and builds without `@pero_theia`
  (`artheia gen-fc-lib --vendored system/<X>/package.art --out .`, then
  `bazel build //:<X>_impl`).
- `theia init --kind plugin --name <X> --id <N>` — a **plugin**: a process and a node in a
  shared library that another, running process loads (references/artheia-gen-fc.md,
  `--library`). One command writes and generates all of it; the same command again after a
  change of the model. `--shared FILE.art`, more than once: packages of the
  system that a plugin imports (what plugins tell and ask the processes they serve, and those
  processes' nodes). The plugin's process gets a port for each interface and the address of each
  node that serves one; `.theia` remembers the files and every run reads them anew.
  `--template DIR`: what else every plugin of the system has (a manifest, a packaging file, a
  test); each file is written once to the same place, with `@NAME@`, `@PACKAGE@`, `@CLS@`, `@ID@`
  and your own `--set KEY=VALUE` filled in, before the scaffold's own file of that name. A file
  may end in `.tmpl`, so that a `BUILD.bazel` or `.gitignore` does nothing where it waits.
- `theia init --kind package --name <X>` — a **package** repo.

A package repo holds **TWO `.art` packages in TWO dirs**, modelling the
import/link relationship in one repo exactly as an external consumer would:

```
system/<X>/package.art          package system.<X>          — the node(s) + protocol + algo
system/<X>_tester/component.art  package system.<X>_tester   — imports system.<X>, LINKS its lib
system/system.art                package system              — aggregate parse entry
src/{lib,impl}                   ← gen-fc-lib  (lib generated+gitignored; impl WRITE-ONCE+tracked)
proto/system/<X>/                ← the package's own self-contained proto
```

The whole toolchain runs **UNMODIFIED** on a fresh scaffold (CI: `ci/run.sh` s4):

```sh
source local_setup.sh
# 1. the PACKAGE (node/lib) — system/<X> source → src/{lib,impl}, //src/lib:<X>_lib:
artheia gen-fc-lib system/<X>/package.art --out src --proto-out proto --ns ara::<X>
# 2. the TESTER app — imports system.<X>, links //src/lib:<X>_lib (apps/ gitignored):
artheia gen-fc      system/<X>_tester/component.art --out apps --proto-out proto
# 3. manifest + install + run:
artheia gen-manifest system/<X>_tester/component.art manifest/<X>/manifest.py
theia manifest rig && theia install rig && theia start
# 4. probe the node in isolation (a client-identity port connector over TIPC):
robot test/<X>.robot
```

Key conventions (each fixes a concrete resolver/label bug — don't "simplify"):

- **Source (`system/`) vs codegen (`src/`) are separate.** `gen-fc-lib
  --out src` writes `src/lib/` (regenerated every run, gitignored) +
  `src/impl/` (the write-once handler bodies + state + your BUILD — **tracked**,
  yours to own after first emit). Never `--out system/<X>` — codegen stays out of
  the hand-edited source tree.
- **The two packages MUST be separate dirs.** The loader auto-merges a
  `package.art` + `component.art` PAIR in ONE dir as ONE package (their `package`
  lines must match) — so `system.<X>` and `system.<X>_tester` can't share a dir.
- **Namespace `ara::<X>`** (`--ns`) — co-composed packages otherwise collide on
  `Log.hh` / `ContextLogger`. The tester's `main.cc` hardcodes `ara::<X>::<Node>`.
- **No framework symlinks.** A package `.art` never imports `system.supervisor` /
  `system.platform` — the supervisor is a deploy-time fabric resolved from
  `$THEIA_ROOT` by `theia manifest`, not referenced from ART. (The old
  `packages/<X>` prefix + `system/{platform,supervisor}` symlinks are gone.)
- **The tester deploys from `apps/`.** `system.<X>_tester` generates with
  `--out apps`, so its manifest label is `//apps/<Cls>Tester/main:<X>_tester` —
  the tester package name never appears in the bazel path.
- **Bazel labels:** in-repo the package is `//src/lib:<X>_lib` +
  `//src/impl:<X>_impl` + `//proto/system/<X>:<X>_proto`; a downstream workspace
  that takes the package in as a bazel module sees `@<X>//src/lib:<X>_lib`
  (see "Consuming a package" below).
- **The probe asserts REACHABILITY** — that `Ping` round-trips over TIPC (proving
  the cross-package link + wire), not the node's own `ready` semantic (the
  write-once stub returns `ready=false` until you implement it), so a fresh
  scaffold is green out of the box. It binds a UNIQUE pid-derived source instance
  so it does not impersonate the node's own TIPC address (self-impersonation →
  TIPC anycast routes the probe's connect onto its own socket → timeout).

**Consuming a package from a workspace** (CI: `ci/run.sh` s5): a
package is a **separate bazel module** — a consumer references it module-
qualified (`@<X>//src/lib:<X>_lib`), exactly like `@pero_theia`, so the package's
own `//src/…` labels resolve within ITS module (nothing to rewrite). Steps:

```sh
# 1. add the package repo as a git submodule under packages/<X>
git submodule add <package-repo-url> packages/<X>

# 2. wire it as a bazel module in the workspace MODULE.bazel:
#      bazel_dep(name = "<X>", version = "0.1.0")
#      local_path_override(module_name = "<X>", path = "packages/<X>")

# 3. map the FQN to the submodule so the artheia resolver finds it:
ln -s ../packages/<X>/system/<X> system/<X>       # → import system.<X>

# 4. import + prototype it in your app composition (system/apps/component.art):
#      import system.<X>.*
#      composition MyApp   { prototype <Node> n }
#      cluster Applications { composition MyApp app }

# 5. generate the PACKAGE's own lib+proto inside the submodule (gitignored
#    codegen — not in a fresh clone), then build your app:
( cd packages/<X> && artheia gen-fc-lib system/<X>/package.art \
    --out src --proto-out proto --ns ara::<X> )
artheia gen-fc system/apps/component.art --out apps --proto-out proto
bazel build //apps/MyApp/main:apps       # links @<X>//src/{lib,impl} — NOT regenerated

# 6. run it and call the imported node (the package scaffold's node is <Cls>Ctrl):
artheia gen-manifest system/apps/component.art manifest/apps/manifest.py
theia manifest apps && theia install apps && theia start -d
theia call <Cls>Ctrl Ping --data '{}'    # answers; `ready` is false until you write the handler
theia stop
```

`gen-fc` emits `@<X>//src/lib:<X>_lib` + `@<X>//src/impl:<X>_impl` +
`@<X>//proto/system/<X>:<X>_proto` (module-qualified, from the package's
`MODULE.bazel` module name) and a module-local include `src/lib/<Node>.hh`; the
imported node is linked, never regenerated. The **in-repo tester** is the same
pattern in the same module — there the labels are plain `//src/lib` (no `@<X>`).

See `references/artheia-gen-fc.md` for the generator internals.

## The Functional Cluster catalog

The FCs that ship a daemon are the members of `cluster Services` in
`system/services/cluster.art`: 16 today, one process (composition) each, with
the spec at `system/services/<fc>/` and the C++ at `services/<fc>/`. Two more
have no process:

| short | what | daemon? |
| --- | --- | --- |
| `com` | Communication Mgmt — the gRPC bridge (supervisor ↔ external tools) | ✅ |
| `crypto` | Crypto Service Manager — one broker in front of the crypto providers; callers name key slots | ✅ |
| `diag` | Diagnostics — a DoIP server and a UDS router to the FCs | ✅ |
| `fw` | Firewall — generates and applies an nftables ruleset for the IP boundary | ✅ |
| `idsm` | Intrusion Detection System Manager — takes a detector's events into the trace stream | ✅ |
| `log` | Log & Trace — logs go **direct to the sink**; `TraceStreamPump` multicasts trace records to a process group that observers join (no ring buffer, no `Subscribe`) | ✅ |
| `nm` | Network Management — a network-readiness state machine, reported to `sm` | ✅ |
| `osi` | OS Interface — cgroup v2 limits and accounting per FC | ✅ |
| `per` | Persistency — config and state; the one process that talks to etcd | ✅ |
| `phm` | Platform Health Management — a fault state machine per entity, escalates to `sm` | ✅ |
| `rds` | Raw Data Stream — the iceoryx broker (RouDi) and a status node | ✅ |
| `sm` | State Management — a `GenStateM` FSM | ✅ |
| `tsync` | Time Synchronization — picks a registered time source, disciplines the clock | ✅ |
| `ucm` | Update & Config Mgmt — the on-device update agent | ✅ |
| `shwa` | Safe Hardware Accelerator — hardware telemetry and power mode | ✅ |
| `vucm` | Vehicle Update & Config Mgmt — drives `ucm` one campaign at a time | ✅ |
| `exec` | Execution Mgmt — **realized BY the supervisor**, not a separate process | ⛔ (`services/nop/exec`) |
| `core` | `ara::core` — a note only, no process | ⛔ (`services/nop/core`) |


## The Theia C++ runtime

`platform/runtime/include/` — an OTP-faithful actor runtime. One **thread per node**. Three node base classes (picked by the `.art` node shape):

- **`GenServer`** — sync-first mailbox actor: `handle_call` (request→reply),
  `handle_cast` (fire-and-forget), `handle_info` (unrouted TIPC frame /
  internal signal; default is CRITICAL+abort — drift is a bug).
  Four things about time and peers:
  - The heartbeat has a thread of its own; it also reports how long the current
    handler (or `init`) has been running. The supervisor warns once when that passes
    3 s. With `"handler_limit_ms": N` in the node's section of `config/<process>.json`
    it restarts the process when a handler runs longer than N (SIGTERM, then SIGKILL
    after the child's shutdown time). Set it above the longest honest handler; a
    blocking `call()` inside a handler counts. GenRunnables are not covered.
  - A process whose TIPC address another process of the machine already serves does not
    share it: it logs "address {type, instance} is taken" and ends with exit code 78. The
    supervisor leaves any child that ends with 78 stopped, whatever its restart type, also
    a program that is not Theia's: use 78 for "restarting will not help", nothing else.
  - `ref.monitor(*this)` on a `RemoteRef` tells the node when the peer's process goes
    away: `handle_info("down:<peer>", s)`, once per connection, at once if it is not
    connected. `ref.connect()` again to reconnect. Calls in flight then return `Error`
    at once, not `Timeout`. A peer that hangs is still a `Timeout`.
  - `cast(*this, msg, netgraph::<peer>)` opens a connection per message, so there is
    nothing to monitor: it returns false when the peer is absent. To follow a peer's
    presence without a ref use `TipcTopology`.
- **`GenStateM`** — finite state machine (Erlang `gen_statem` shape);
  per-state event handlers + timeouts.
- **`GenRunnable`** — a free worker thread: `do_start` / `do_loop` /
  `do_stop`.

Transport is **TIPC** (`TipcMux`, per-process listener) carrying **nanopb**
wire bytes; `RemoteRef`/`NodeRef` do correlated request/reply;
`RemoteCodec` hashes a stable 16-bit `service_id` per message type.
`Tracer` emits `[header][proto-wire]` records when a node is selectively
enabled. The host-side **trace decoder is pluggable**: the framework ships
`//platform/runtime/trace:libtrace_decoder_system.so` (system_services_sm_*
types, in the deb) and each app workspace ships its own (the CI demo seed's
`//trace:libtrace_decoder_apps.so`, system_apps_* types; `ci/demo/trace/`). Consumers
(supervisor-gui, rtdb, rf-theia) dlopen **every** `libtrace_decoder_*.so` from
the plugin dir (`THEIA_TRACE_DECODER_PATH`, exported by `env.sh` in source /
the deb's `setup.sh`) and try
each.

## The supervisor

`platform/supervisor/` — a fork/exec orchestrator (one Process
per FC binary + per vendor app). It exposes a
**control surface** (`RestartChild`/`TerminateChild`/`StartChild`/
`Reload`, `ConfigureTrace`, `ConfigureLogLevel`) as a `gen_server`
node on the standard Theia transport (nanopb `ControlRequest`), runs a
**heartbeat watchdog**.

The supervisor starts what the board's files declare, and nothing else. `StartChild` reads a
name alone: it starts a declared child that does not run (one with `run_on_start: false`, one
that was held, one that was given up); a command, environment or parent in the message is not
used. Status 7 = the name is not declared, 5 = it runs already, 4 = the name is a group. A
process that is in no file cannot be added to a running tree. A plugin's package brings its own
file, one group in `/usr/lib/theia/tree.d/`, and `theia-tree reload` takes it
([the files of the tree](references/manifest-py-syntax.md)).

The `com` FC bridges theia↔gRPC to external tools (`rtdb`, `supervisor-gui`, `rf-theia`).

## The pipeline, end to end

```
 .art system tree           gen-fc      C++ FC daemons
 (system/)             ──►   per node:        ──►  //services/<fc>/main:<fc>
        │                    lib/ main/ impl/
        │
        │ artheia gen-manifest
        ▼
 manifest python layer       serialize-manifest     serialized JSON manifests
 (manifest/services,    ──►  (`theia manifest   ──► dist/manifest/<machine>/*.json
  manifest/<name>/rig.py)     <target>`)
        │
        │ `theia install <target>`  /  rig_ext (//rules:rig.bzl)
        ▼
 install/<machine>/ runtime layout  /  bazel build @rig_apps//… bundles
```

A rig repo such as `@rig_apps` exists only where a **workspace's**
`MODULE.bazel` declares it (via `@pero_theia//rules:rig.bzl`); the framework
root declares none, and the `theia init` scaffold does not add one (`ci/run.sh`
s2 appends the declaration).
In a **consuming workspace** the same pipeline runs against the user's own
rig (`manifest/<name>/rig.py`)
and `theia` resolves framework targets against `$THEIA_ROOT` — see "Consuming
workspaces" above.

Details and exact commands are in
[the wiki's manifest page](https://github.com/perotheia/theia/wiki/Deployment-Manifest-Generation-and-Serialization).

## Build & verify (cheat sheet)

```sh
artheia parse system/system.art                 # full-tree resolve (validation)
bazel build --config=linux //services/com/main:com //services/sm/main:sm …
bazel build @rig_apps//:all                     # the manifest pipeline under Bazel (in a workspace that declares the rig)
bazel build //system:art_sources                # the .art filegroup

# Regen-stability guard — committed lib/main/impl/BUILD must equal gen-fc output:
robot testing/scenarios/_selftest/fc_regen_stability/fc_regen_stability.robot
```
Do **not** commit `MODULE.bazel.lock`.

## MCP tools (dev-loop as an API)

The repo's `.mcp.json` wires four MCP servers (each `run_mcp.sh` sources the
workspace venv). Prefer these over shelling out when a tool fits — they run the
same code in-process:

- **`artheia`** — the generators + validators as tools: `parse`,
  `check_addresses`, `gen_fc`, `gen_fc_lib`, `gen_manifest`, `gen_proto`, `gen_schema`,
  `gen_netgraph`, `list_generators`, `describe`. Paths resolve against the
  workspace root.
- **`theia`** — the dev loop + live inspect: `theia_init`, `theia_manifest`,
  `theia_install`, `theia_start`/`theia_stop`, `theia_call`/`theia_cast`;
  `tdb_apps`/`tdb_ps`/`tdb_trace` (local supervisor over the probe),
  `rtdb_machines`/`rtdb_ps` (remote board over com), `colony_*` (fleet deploy).
  Release/publish verbs are intentionally NOT exposed (human-gated).
- **`rf-theia`** — the Robot Framework harness: `list_scenarios`,
  `run_scenario`, `list_keywords`, `get_test_results`, `analyze_trace`,
  `tail_supervisor_log`.
- **`work-with-me`** — the review/checkpoint helpers (`check_me`, `compare_me`,
  …).

**Workspace binding gotcha.** The `theia`/`artheia`/`rf-theia` servers fix their
workspace at startup to `THEIA_INVOCATION_CWD` (the dir Claude Code launched
from, = the `.mcp.json` dir) — there's NO per-call workspace argument. So the
tools operate on THAT workspace only. `theia init` writes a
workspace-local `.mcp.json`, so a session started in a *consuming* workspace
gets servers bound to it. When the session root isn't the
workspace you mean to act on, fall back to the shell CLI (`theia …` / `artheia
…`) with the right cwd. The `tdb_*` inspect tools additionally need a LIVE
supervisor — they return a clean `ConnectionError` / `(empty tree)` when none
is running.

## Conventions worth knowing

- **Generated files are not hand-edited.** `lib/`, `main/`, and `BUILD`
  carry an `AUTO-GENERATED … DO NOT EDIT` banner. The **app-owned,
  write-once** files are BOTH `impl/<Node>_handlers.cc` (handler bodies)
  **and** `impl/<Node>_state.hh` (the node's state struct) — gen-fc
  scaffolds them once and never overwrites them (only `--force` clobbers,
  and it clobbers both). To change generated output, change the `.art` (or
  the template in `artheia/.../templates/fc_app/`) and re-run gen-fc. The
  regen-stability test enforces this.
- **nanopb `.options`** are emitted by gen-fc alongside the proto (pinning
  string/bytes fields to fixed `char[]`); a `.art` field can size its buffer
  with `[max_size:N]`. Committed under `platform/proto/system/<pkg>/`.
- **Branch convention**: the manifest pins `main` everywhere; do work on a
  feature branch, FF-merge into `main`, then push + open a PR.
- **artheia is a separate (sub)repo** — commit and push it on its own, then
  bump the submodule pin in theia. Never commit `MODULE.bazel.lock`.
