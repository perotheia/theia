# Deployment — the installable framework (ROS2-style package split)

Theia ships as a set of **independent Debian packages** under `/opt/theia`,
the way ROS2 ships under `/opt/ros/<distro>`. The point is **name- and
location-independence**: a user installs Theia on a fresh machine from
`.deb`, sources `setup.sh`, and works in their OWN workspace — authoring
`.art`, running the generators + Bazel build, and deploying — without
vendoring any of Theia into their repo.

This is distinct from the in-repo monorepo build (`pip install -e artheia`
→ `bazel build` → `theia install`) and from the per-host deploy bundles in
[provision-orchestrate.md](provision-orchestrate.md). This page is about the
**framework packages** and the **dev / runtime / services / workspace**
boundary.

## The split: machine vs -dev, by audience

The cut follows a single rule — **a machine that only RUNS Theia gets
binaries and nothing else** (no sources, headers, or protos); everything
build-time lives in a matching `-dev` package that `Depends:` the machine
one. Four audiences:

| Audience | Installs | Gets |
| --- | --- | --- |
| **Run-only target** (deploy machine, docker, Pi) | `theia-runtime` [`+ theia-services`] | `supervisor` (+ `theia-migrate`) + service binaries. **Zero build files.** |
| **App developer** (builds apps on Theia) | + `theia-framework` + `theia-runtime-dev` [`+ theia-services-dev` `+ theia-system-dev`] | the above + the `artheia` **wheel**, runtime sources/headers, protos, `.art` tree, Python manifest, the full `system/` contract tree |
| **Test author** | + `theia-rf` | the `rf_theia` harness library (the `.robot` scenarios are not in it) |
| **Operator** (GUI / live debug) | + `theia-tools` (Ubuntu 24.04) | supervisor-GUI + rtdb (speak com's gRPC) |

The packages and their `Depends:` DAG (clean, acyclic):

```
theia-framework  (artheia + rf wheels + bazel rules + setup.sh; Architecture: all)
      │
      ├─► theia-runtime         supervisor + theia-migrate binaries ← run
      │        └─► theia-runtime-dev    runtime src/hdrs + proto + .art   ← build
      │
      ├─► theia-services        the 16 service binaries            ← run
      │        └─► theia-services-dev   service protos + .art tree + py manifest ← build
      │                └─► theia-system-dev  full system/ .art tree + .proto (probe clients: tdb/rtdb/rf) ← build
      │
      ├─► theia-tools           GUI + rtdb (need com gRPC; 24.04)  ← operate
      └─► theia-rf              rf_theia harness (Architecture: all) ← test
```

### What each package carries (authoritative: `packaging/theia/BUILD.bazel`)

- **theia-runtime** — `/opt/theia/bin/supervisor` and
  `/opt/theia/bin/theia-migrate`, nothing else. `section misc`, no
  build deps. (tdb and rtdb, Python CLIs, are not here: `theia build-debs` puts
  them into theia-framework, under `/opt/theia/tools/`.)
- **theia-runtime-dev** — runtime sources a workspace compiles against:
  `GenServer`/`GenStateM`/`GenRunnable` headers + `.cc`, tombstone, the
  runtime control proto (`.proto` + the **built `.pb.{c,h}`** — git-untracked,
  shipped so the workspace links them without re-running nanopb), and the
  runtime `.art` (defines `ChildControlIf` etc.). Lands at
  `/opt/theia/platform/...`, the same paths as in the repo, so that
  `@pero_theia//platform/runtime:runtime` resolves.
  `Depends: theia-runtime, theia-framework, theia-system-dev, libnanopb-dev, build-essential`.
- **theia-services** — the 16 service binaries,
  `/opt/theia/bin/{com,per,sm,ucm,vucm,log,shwa,nm,osi,phm,rds,tsync,crypto,diag,fw,idsm}`
  (per's etcd client is linked statically; no `.so` is shipped).
  `Depends: theia-runtime, libgrpc++1, libprotobuf23` on an Ubuntu 22.04 x86
  build; the names follow the build distro, and an arm64 build depends on
  `theia-runtime` alone.
- **theia-services-dev** — service protos (`/opt/theia/proto/...`), the
  services `.art` tree at its FQN-mirrored path **`/opt/theia/system/services`**
  (the workspace's `system/services` symlink target — the SOLE services `.art`
  location; theia-system-dev no longer duplicates it), and the Python services
  manifest as **plain data** at `/opt/theia/manifest/services/{manifest,
  executor}.py` (loaded BY PATH by the generated rig — NOT installed into
  site-packages, NOT on PYTHONPATH). Folds in the former
  `theia-services-manifest`. `Depends: theia-services, theia-framework`.
- **theia-framework** — **wheels-as-data, NO postinst, no system Python.**
  Ships the `artheia` + `rf-theia` wheels (+ all their deps as wheels) under
  `/opt/theia/wheels`, the bazel `rules/`, `toolchains/`, `MODULE.bazel`, the
  `theia`/`artheia*` bin shims, and the POSIX `setup.sh`. The user drops the
  wheels into THEIR OWN venv (`pip install --find-links /opt/theia/wheels
  artheia rf-theia`) — Theia never writes system site-packages. `Architecture:
  all`. Assembled by `theia build-debs` (`_build_framework_deb` in `theia.py`),
  not a bazel target.
- **theia-system-dev** — the `system/` `.art` contract tree **minus the services
  subtree** (`system.art` + supervisor + `tools/tdb` + platform msgs; the
  `//system:art_sources_no_services` filegroup) + the `.proto` sources, for
  probe-backed clients (`tdb`/`rtdb`/`rf-theia`). Its `system.art` imports
  `system.services.*`; the services `.art` those imports resolve against comes
  from **theia-services-dev** (a hard `Depends`), so it's never duplicated here.
  `Depends: theia-services-dev, theia-framework`.
- **theia-rf** — the `rf_theia` harness wheel, built from the `rf-theia/`
  submodule (its `pyproject.toml` packages `rf_theia*` only; the `.robot`
  scenarios are not part of it). `Architecture: all`.

> **Single services `.art` location**: the services tree lives ONLY at
> `/opt/theia/system/services` (owned by theia-services-dev). Earlier builds
> also shipped a flat `/opt/theia/services` copy from services-dev AND the same
> tree inside system-dev's whole-`system/` unit — three copies that could
> diverge. Now services-dev owns the one FQN-mirrored copy and system-dev's
> `art_sources_no_services` excludes it.

## Building the packages — `theia build-debs`

The **4-step build** (framework → runtime → services → package) is driven by
one verb: **`theia build-debs`**. `.deb` is the default and primary output
(Theia is always deployed on Debian-derived platforms — no QNX); `--ipk` is an
opt-in hatch that ALSO emits the embedded/opkg `.ipk`.

> Naming: `theia build-debs` builds the LOCAL dev .deb set (no S3). `theia
> release <target>` is a DIFFERENT verb — it pushes the runtime plane to S3 and
> REQUIRES a target. The build was split off the old no-target `theia release`
> so each verb means exactly one thing.

```sh
PATH="$PWD/.venv/bin:$PATH" theia build-debs         # → dist/debian/*.deb
theia build-debs --ipk                               # + dist/ipkg/*.ipk (embedded hatch)
theia build-debs --arch host,rpi4                    # cross-arch (amd64 + arm64)
theia build-debs --distro ubuntu24                   # 24.04 grpc/protobuf soname deps
theia build-debs --runtime                           # only theia-runtime + theia-services
theia build-debs --python-only                       # just framework + rf wheels
```

What it does (`cmd_build_debs` / `_RELEASE_BAZEL_PKGS` in `theia.py`):

1. **framework** — `_build_framework_deb`: `pip wheel`s artheia + rf-theia and
   `pip download`s their deps into `/opt/theia/wheels` (no install), ships
   `rules/` + `toolchains/` + `setup.sh`. `Architecture: all`.
2. **rf** — `pip wheel rf-theia/` (the harness library).
3. **runtime + services + system** — `bazel build //packaging/theia:theia-runtime_deb
   theia-runtime-dev_deb theia-services_deb theia-services-dev_deb
   theia-system-dev_deb` per `--platforms` (`_RELEASE_BAZEL_PKGS`). With `--ipk`,
   also builds the `*_ipk` machine targets (the `-dev`/`system-dev` packages have
   **no** `.ipk` — `.ipk` is machine-only, the embedded hatch).
4. **collect** — copies `bazel-bin/packaging/theia/*.deb` into
   `dist/debian/<pkg>/` (+ `*.ipk` → `dist/ipkg/`).

Bazel filegroups in `packaging/theia/BUILD.bazel`: `:debs` (all five bazel-built
packages), `:machine_debs` (run-only: runtime + services), `:ipks`.

> If a prior run sudo-staged files into `dist/`, `sudo rm -rf dist/debian
> dist/ipkg` before a fresh release (root-owned leftovers break the copy).

## Installing on a target

`dpkg --install` handles both `.deb` and `.ipk` (same `ar` format). Order
follows the DAG.

```sh
# Run-only machine (no build files land):
sudo apt install ./theia-runtime_*.deb ./theia-services_*.deb

# App-developer workspace (adds the -dev + framework + system-dev packages):
sudo apt install ./theia-framework_*.deb \
                 ./theia-runtime_*.deb  ./theia-runtime-dev_*.deb \
                 ./theia-services_*.deb ./theia-services-dev_*.deb \
                 ./theia-system-dev_*.deb
```

See [provision-orchestrate.md](provision-orchestrate.md) for the remote-install
flow.

After install, `source /opt/theia/setup.sh` — a single POSIX file (works from
bash/zsh/sh), mirroring `/opt/ros/<distro>/setup.bash`. It exports **only**
`THEIA_ROOT` and prepends `/opt/theia/bin` to PATH — it deliberately does NOT
touch PYTHONPATH. `artheia` isn't installed by the deb (it's a wheel; the user
does `python3 -m venv .venv && pip install --find-links /opt/theia/wheels artheia
rf-theia` into their own venv), and the framework's services manifest ships as
plain data at `/opt/theia/manifest/services/` — the generated rig loads it BY
PATH (`_load_services_manifest` in theia.py), so no generic top-level `manifest`
package ever lands on the user's global import namespace. A consuming workspace
then runs `theia init` against it (see the theia skill's "Consuming workspaces"
section).

## The downstream workspace

`theia init [--name <name>] [--with-services]` scaffolds a NEW consuming workspace
beside the framework. It builds the user's app C++ against
the framework as a **sibling Bazel module** — no vendored runtime, no alias
shims:

```sh
theia init --name apps                                    # scaffold the current dir; the name is the app and the manifest target
artheia gen-fc system/apps/component.art \
        --out apps --proto-out proto                      # emits @pero_theia//… labels
bazel build //apps/...                                    # compiles against @pero_theia
theia manifest apps && theia install apps && theia start  # the ws's own rig drives the tree
```

- `MODULE.bazel` is small: `platforms`, `rules_cc`, `rules_pkg`,
  `rules_python`, and the framework via
  `bazel_dep(pero_theia)` + `local_path_override` (relative ws→theia). It
  declares no rig repo; the `rig_ext` block of build-system.md is yours to add.
- **No platform shims.** gen-fc detects the consuming-workspace layout and
  emits the framework labels already qualified —
  `@pero_theia//platform/runtime:runtime`,
  `@pero_theia//platform/supervisor/tombstone:tombstone` — so they resolve
  straight against the sibling module. (Earlier `theia init` wrote per-label
  `alias()` shims under `platform/`; gen-fc emitting `@pero_theia//…` directly
  removed them.)
- The app's OWN proto stays local: gen-fc writes `proto/system/<name>/*` and the
  `//proto:platform_protos` aggregator the lib links is in-workspace (a
  consumer whose `.art` differs from the framework's gets its own wire types).

## Mental model

- **`/opt/theia` is the install prefix** — like `/opt/ros/<distro>`. Source
  `setup.sh` to use it; nothing is location-bound.
- **machine package = binaries; `-dev` package = build files.** A deploy
  target never carries sources/protos.
- **`.deb` is primary, `.ipk` is the embedded hatch** (`--ipk`). Same `ar`
  archive; `dpkg` installs either.
- **The workspace consumes Theia, never vendors it** — gen-fc emits
  `@pero_theia//…` labels directly (no alias shims), resolving against the
  sibling framework module via `local_path_override`.
- **artheia changes ⇒ rebuild + reinstall `theia-framework`** on the target;
  a stale framework deb breaks `gen-manifest` (e.g. the `_cluster_members`
  tuple-arity drift).
```

