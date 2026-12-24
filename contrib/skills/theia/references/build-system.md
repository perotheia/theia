# Bazel build of manifests, FCs, and rig bundles

Stage 3 of the [pipeline](https://github.com/perotheia/theia/wiki/Deployment-Manifest-Generation-and-Serialization). Once the Python rig is
loadable, Bazel takes over: a **module extension** materializes a synthetic
repo per rig at module-resolution time, and from there `bazel build` emits
per-machine `.ipk` bundles, the supervisor manifests, and the FC daemons
themselves.

All commands assume `PATH="$PWD/.venv/bin:$PATH"` — `.bazelrc` sets
`--action_env=PATH` so artheia is on PATH inside Bazel actions too.
Do **not** commit `MODULE.bazel.lock`.

## The rig module extension

A consuming workspace's `MODULE.bazel` declares the extension, one
`declare(...)` per rig (the framework root declares none, and `theia init`
does not write this block):

```python
rig_ext = use_extension("@pero_theia//rules:rig.bzl", "rig_ext")
rig_ext.declare(name = "rig_apps", rig_module = "manifest.apps.rig", rig_attr = "RIG")
use_repo(rig_ext, "rig_apps")
```

`rules/rig.bzl` runs `artheia serialize-manifest manifest.apps.rig --attr RIG
--out <dir>` at module-load time, reads the per-machine JSON, and generates
BUILD content for the synthetic `@rig_apps` repo. The per-machine subtree is
named after the machine in the rig (e.g. `central`):

| target | what it is |
| --- | --- |
| `@rig_apps//<machine>:image` | the `pkg_opkg` bundle for that machine: each process at `/opt/theia/bin/<name>` + `/opt/theia/executor.json` |
| `@rig_apps//<machine>:executor` | per-machine `executor.json` (supervisor input) |
| `@rig_apps//<machine>:components` | filegroup of every binary on that machine |
| `@rig_apps//:machines_json` | `machines.json`, the list of machine names |
| `@rig_apps//:all` | builds every machine's `:image` + `machines_json` |

The synthetic repo references your own `cc_binary` targets
by the `executable` string of each process in the machine's `execution.json`
(e.g. `//services/com/main:com`, `//apps/Demo3WayP1/main:apps`) — those
targets must exist in your `BUILD.bazel` files (`//services/...` resolve in
`@pero_theia`).

## FC daemons and firmware

These build directly, independent of any rig:

```sh
# Host (Linux) — FC daemons (one target each, //services/<fc>/main:<fc>) + the supervisor
bazel build --config=linux //services/com/main:com //services/sm/main:sm \
  //services/log/main:log //services/per/main:per //services/ucm/main:ucm \
  //services/shwa/main:shwa //platform/supervisor/main:supervisor

# RPi4 (aarch64) cross-compile
bazel build --config=rpi4 //services/...
```

The `.art` filegroup itself is a target too:

```sh
bazel build //system:art_sources    # the artheia parser's source-of-truth
```

## Install layout

The framework root has no `//:install` target any more (its `BUILD.bazel`
says so). On the local host `theia install <target>` builds the binaries the
serialized manifest names and stages them, with `executor.json`, into
`install/<machine>/` of the workspace. To see what a machine would ship
without producing a bundle:

```sh
bazel build @rig_apps//<machine>:components
```

## Regen-stability guard

Committed `lib/main/impl/BUILD` files for every FC must equal what
`artheia gen-fc <fc>` produces today. The selftest enforces
this — run it after any template or `.art` change:

```sh
robot testing/scenarios/_selftest/fc_regen_stability/fc_regen_stability.robot
```

If it fails, the fix is to **re-run gen-fc and commit the regen**, not
to edit the generated files.

## Where to look when it breaks

| symptom | look at |
| --- | --- |
| `serialize-manifest` fails at module-load time | `artheia serialize-manifest manifest.apps.rig --attr RIG --out <dir>` in isolation; it's a normal Python import error or a `validate()` refusal |
| Stale FC scaffold won't compile | re-run `artheia gen-fc <fc>`; `impl/<Node>_handlers.cc` is yours, everything else is regen |
| `.proto` change not picked up | the `.pb.*` are genrule-derived; `bazel clean --expunge` if the genrule cache lies |
