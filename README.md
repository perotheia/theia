# Theia

[![build & release .deb](https://github.com/perotheia/theia/actions/workflows/release-deb.yml/badge.svg)](https://github.com/perotheia/theia/actions/workflows/release-deb.yml)
[![rf-theia selftests](https://github.com/perotheia/theia/actions/workflows/selftest.yml/badge.svg)](https://github.com/perotheia/theia/actions/workflows/selftest.yml)
[![PyPI artheia](https://img.shields.io/pypi/v/artheia?label=artheia)](https://pypi.org/project/artheia/)
[![PyPI rf-theia](https://img.shields.io/pypi/v/rf-theia?label=rf-theia)](https://pypi.org/project/rf-theia/)

An AUTOSAR-Adaptive-Platform-style framework: **Functional Clusters (FCs)**
running as supervised processes on a custom C++ **actor runtime** ("the Theia
runtime"), with the whole system modeled in the **artheia** `.art` DSL and built
with Bazel.

It's a **standalone git repo** with a small set of git submodules. You author
your apps in a SEPARATE **consuming workspace** scaffolded by `theia init`; CI
scaffolds, builds and runs such workspaces (`ci/run.sh`).

## Repositories

| Repo | Role |
| --- | --- |
| **[theia](https://github.com/perotheia/theia)** | this repo — runtime, supervisor, services, build/packaging |
| **[artheia](https://github.com/perotheia/artheia)** | submodule — the `.art` DSL, generators, LSP |
| **[rf-theia](https://github.com/perotheia/rf-theia)** | submodule — the Robot Framework testing harness (library only) |
| **[wiki](https://github.com/perotheia/theia/wiki)** | the manuals + tutorials (`git clone https://github.com/perotheia/theia.wiki.git`) |

Submodules also include `third_party/etcd-cpp-apiv3`.

## Layout

```
artheia/            submodule — the artheia DSL + code generators (pip install -e)
platform/
  runtime/          the C++ actor runtime (GenServer/GenStateM/GenRunnable, TipcMux…)
  supervisor/       the OTP-style fork/exec supervisor (Execution Management)
  proto/            committed .proto + .options; .pb.* are genrule-derived
services/           the ARA Functional Clusters (com, per, sm, ucm, log, shwa, …)
system/             the virtual root the .art tree resolves against
ci/                 the CI scenarios: workspaces scaffolded by `theia init`, built and run (ci/run.sh)
rf-theia/           submodule — the RF testing harness (TheiaTestLibrary + MCP)
testing/scenarios/  the .robot test scenarios (project tests; import rf_theia)
contrib/
  editors/          VS Code + Emacs LSP clients for .art
  skills/           Claude Code agent skills
packaging/theia/    the ROS2-style .deb package set (framework/runtime/services)
rules/, toolchains/ Bazel rules (rig.bzl, deb.bzl, config/) + cross-compile cfg
```

The three primitives everything in `.art` rests on:

| Primitive | Is a | Owns |
| --- | --- | --- |
| **node** | thread | one TIPC `type/instance`, ports, a `GenServer`/`GenStateM`/`GenRunnable` |
| **composition** | process (one executable) | node instances + in-process wiring |
| **cluster** | distribution bundle | compositions + inter-process wiring; the deploy/packaging unit |

## Quick start (developing in this repo)

```sh
git clone --recurse-submodules https://github.com/perotheia/theia
cd theia
python3 -m venv .venv && . .venv/bin/activate
pip install -e artheia/ -e 'rf-theia/[mcp]'        # artheia + the test harness

source env.sh                                      # THEIA_ROOT, PATH, .venv, completion
artheia parse system/system.art                    # validate the full .art tree
PATH="$PWD/.venv/bin:$PATH" bazel build //services/...:all
```

This repo's own manifest target, `services`, is the fleet's master/zonal deployment and not a
development stack. To run the supervisor and the services on your machine, scaffold a workspace
(next section) with `--with-services`.

## Consuming workspaces (`theia init`)

A user does NOT edit this repo to build an app. They scaffold their **own**
workspace against a Theia checkout (or an installed `/opt/theia`):

```sh
cd ~/my_ws
python3 -m venv .venv && . .venv/bin/activate
# --no-index pins to the deb's wheels — WITHOUT it pip may prefer a stale
# cached/PyPI artheia, whose gen-fc emits framework-internal proto labels
# (//platform/proto) that don't resolve in a consuming workspace.
pip install --no-index --find-links /opt/theia/wheels artheia rf-theia
source /opt/theia/setup.sh
theia init --name pilot [--with-services]          # scaffold against $THEIA_ROOT; the name is the app and the manifest target
# edit system/pilot/{package,component}.art, then generate the C++ + proto + manifest:
artheia gen-fc system/pilot/component.art
artheia gen-manifest system/pilot/component.art manifest/pilot/manifest.py
theia manifest pilot && theia install pilot && theia start     # start runs in the foreground; -d to detach
```

See the Theia skill in [perotheia-skills](https://github.com/perotheia/perotheia-skills)
(`skills/theia/`) for the full orientation, one guide per task. The
[wiki](https://github.com/perotheia/theia/wiki) keeps the security pages; its former
manuals point to those guides.

## Editor support

`.art` gets syntax highlighting + an LSP (diagnostics, goto-definition,
completion) in **VS Code** and **Emacs** — see
[`contrib/editors/`](contrib/editors/README.md). Both drive the same
`artheia-lsp` server that ships with the artheia package.

## Testing

The Robot Framework harness is the `rf-theia` submodule (a reusable library);
the `.robot` scenarios that test *this* Theia live in `testing/scenarios/` and
import the harness as `rf_theia.TheiaTestLibrary`. Run via `robot` or the
`rf-theia` MCP server (`rf-theia/run_mcp.sh`, wired in `.mcp.json`).

## Packaging

`theia build-debs` builds the installable `.deb` set (framework / runtime / -dev /
services / -dev) under `dist/debian/`. (`theia release <target>` is the separate
S3 runtime-plane push, not the local build.) The framework deb ships artheia + rf-theia
as **wheels** under `/opt/theia/wheels` (the user installs them into their own
venv) and makes `/opt/theia` a consumable Bazel module (`@pero_theia`). See
the wiki's [Tutorial 1 — Install](https://github.com/perotheia/theia/wiki/Tutorial-1-Install) for the full split.
