# `gen-fc`: the lib/main/impl split

How an FC's C++ is generated from its `.art` spec. Generator:
`artheia/artheia/generators/fc_app.py`; templates in
`artheia/artheia/generators/templates/fc_app/`.

## The command

```sh
PATH="$PWD/.venv/bin:$PATH" artheia gen-fc \
    system/services/<fc>/package.art \
    --out        services/<fc>/ \
    --proto-out  platform/proto/ \
    --ns         ara::<fc> \
    --force
```

| flag | meaning |
| --- | --- |
| `gen-fc` | per-composition / per-FC codegen: lib + impl + main (`gen-fc-lib` is the no-main variant). |
| `<art_file>` | the spec — `system/services/<fc>/package.art` (loader merges the sibling `component.art`). |
| `--out` | the impl tree root, `services/<fc>/`. |
| `--proto-out` | where the `.proto` lands — `platform/proto/`. The committed `.proto` is the source; `.pb.*` are gitignored, genrule-derived. |
| `--ns` | C++ namespace, e.g. `ara::log`. Defaults to the package FQN flattened with underscores. |
| `--force` | overwrite the **first-time-only** files (impl handlers + `impl/BUILD.bazel`). Without it they're written once and then skipped. |

## What lands where

```
services/<fc>/
  lib/                       ── AUTO-GENERATED, DO NOT EDIT (rewritten every run)
    <Node>.hh                  the GenServer/GenStateM/GenRunnable subclass
    <Node>_netgraph.hh         signal→destination projection for this node
    <fc>_codecs.hh             FC-wide inbound RemoteCodec specializations (deduped)
    Log.hh                     per-FC logging context
    BUILD.bazel
  main/                      ── AUTO-GENERATED, DO NOT EDIT (rewritten every run)
    main.cc                    entrypoint: constructs nodes, joins the TipcMux
    BUILD.bazel
  impl/                      ── HAND-OWNED (first-time-only; --force to overwrite)
    <Node>_handlers.cc         your handler bodies (the only file you edit)
    BUILD.bazel                first-time-only, but IS checked by regen-stability
```

The split: `lib/` + `main/` are a pure projection of the `.art` — rewritten
verbatim every run. `impl/<Node>_handlers.cc` carries your business logic;
gen-fc refuses to overwrite it unless `--force`. It's the *only* file you
hand-edit. To change anything in `lib/`/`main/`, change the `.art` (or the
Jinja template) and regenerate — never edit the generated file.

## One node = one skeleton; multi-node FCs decompose

A single FC package may declare more than one node. gen-fc emits per-node
`<Node>.hh`, `<Node>_netgraph.hh`, plus the **write-once** pair
`impl/<Node>_handlers.cc` (handler bodies) and `impl/<Node>_state.hh` (the
node's state struct), with shared `<fc>_codecs.hh` + `Log.hh`. So
`services/log` (three nodes: `LogDaemon`, `LogStreamPump`, `TraceStreamPump`)
holds:

```
lib/LogDaemon.hh        lib/LogDaemon_netgraph.hh
lib/LogStreamPump.hh    lib/LogStreamPump_netgraph.hh
lib/TraceStreamPump.hh  lib/TraceStreamPump_netgraph.hh
lib/log_codecs.hh       lib/Log.hh
impl/LogDaemon_handlers.cc   impl/LogStreamPump_handlers.cc   impl/TraceStreamPump_handlers.cc
impl/LogDaemon_state.hh
```

Regenerating one node never disturbs a sibling's hand-written handlers or
state. Both `impl/<Node>_handlers.cc` and `impl/<Node>_state.hh` are
APP-OWNED and never overwritten unless you pass `--force` (which clobbers
both).

## Which base class gen-fc picks

Per node, by shape of the `.art` `node` declaration:

| `.art` node | base class | handler contract |
| --- | --- | --- |
| `node atomic` (no statem) | `GenServer` | `handle_cast(Msg, State)`, `handle_call(Req, State) → Reply` |
| `node atomic` + `statem { … }` | `GenStateM` | per-state `handle_event(State, Event, …)` |
| `node runnable` | `GenRunnable` | `do_start()`, `do_loop()`, `do_stop()` |

Selection logic (`fc_app.py`): `runnable` wins, else `statem`, else plain
GenServer — choosing the `Daemon[.statem|.runnable].hh.j2` +
`handlers[.statem|.runnable].cc.j2` template pair.

## The regen-stability guard

`testing/scenarios/_selftest/fc_regen_stability/` enforces the
contract: **committed `lib/`, `main/`, and `impl/BUILD.bazel` must equal
gen-fc's output byte-for-byte.** The files under `impl/` other than
`BUILD.bazel` are not compared; a file in `lib/` or `main/` that carries a
`HAND-OWNED` banner is skipped, and so is the `impl/BUILD.bazel` of an FC
whose entry says `hand_owned_impl_build=True`. The
`FC_SPECS` table in `fc_regen_lib.py` maps each short → spec path → namespace → `--out`:

```python
FC_SPECS = [
    FcSpec("sm",  "system/services/sm/package.art",  "ara::sm",  "services/sm",
           hand_owned_impl_build=True),
    FcSpec("com", "system/services/com/package.art", "ara::com", "services/com"),
    FcSpec("rds", "system/services/rds/package.art", "ara::rds", "services/rds"),
    # ... one entry per FC that is checked
]
```

Run it (from the repo root):

```sh
PATH="$PWD/.venv/bin:$PATH" \
  python -m robot testing/scenarios/_selftest/fc_regen_stability/fc_regen_stability.robot
```

If a test fails, the fix is **not** to commit a hand-edit to a generated
file. Either change the `.art` and re-run gen-fc, or — if the template is
wrong — fix the template under `templates/fc_app/` and regenerate every FC.
When you add a field/node to a spec, regenerate, then build to confirm:

```sh
bazel build --config=linux //services/<fc>/main:<fc>
```

## Imported packages

`gen-fc` and `gen-fc-lib` also write the `.proto`, `.options` and `BUILD.bazel` of every package
that the model imports from the same workspace, and of those that they import, under
`<proto-out>/<package path>/`. A `BUILD.bazel` that does not begin with `# AUTO-GENERATED by
`artheia gen-fc`` is somebody's own and stays. A package of another repository generates its own;
a note names it when it has not. A message may embed messages of an imported package if its own
`BUILD.bazel` is a generated one (`gen-fc-lib`, a plugin, or a file with that first line).

A node of an imported package belongs to the program only when the generated composition has it
as a prototype. In another composition, to `connect` to it, it is a peer: its address is in
`lib/*_netgraph.hh` and nothing of its package is linked.

## `--composition X --library`: a node that a running process loads

`artheia gen-fc <component.art> --composition X --library` emits `library/` in place of
`main/`: the one node of X (a `node atomic` without a statem) as `libX.so`, target
`//apps/X/library:X`. A process loads it with `theia::runtime::NodeLibrary::open()` and
unloads it by destroying the object. `impl/<Node>_library.hh` (write-once) has the two hooks
and `THEIA_CONSUMER_ID`. The library holds no runtime; it uses the one of the process, which
therefore links `//platform/runtime:node_library`, and it is refused unless both were built
from the same runtime headers and compiler. `theia init --kind plugin` writes a whole pair.

The process needs a heartbeat of its own (any generated main with a reporting node has one):
the supervisor watches a process that joined a group by its pid, and an unloaded node beats no
more. A host that is not built by Bazel: `tools/check_node_host.sh` has the link line and
checks the result.

## `gen-fc-lib`: the reusable-unit (no-main) mode

`gen-fc` builds a runnable daemon (lib + **main** + impl). `gen-fc-lib`
builds a **linkable unit with NO main** — the ROS-package shape a workspace
imports and links. It is how `theia init --kind package` scaffolds are built (see
the SKILL's "Packages" section for the two-package repo layout).

```sh
# from a package repo, source .art under system/<X>/, codegen to src/:
artheia gen-fc-lib system/<X>/package.art \
  --out src --proto-out proto --ns ara::<X>
```

| flag | effect (vs `gen-fc`) |
| --- | --- |
| `gen-fc-lib` | emit `lib/` + `impl/` + a **self-contained proto** (nanopb genrule + `<X>_proto` cc_library), **NO `main/`**. |
| `--vendored` | copy the runtime headers and sources into the output too. Theia is found at `$THEIA_ROOT`, around Artheia (the submodule), or beside it (`../theia`); otherwise it is an error. |
| `--out src` | codegen tree. Lib → `src/lib` (regen, gitignored); impl → `src/impl` (**write-once**, tracked). Keep it OUT of the hand-edited `system/` source. |
| `--ns ara::<X>` | the package's C++ namespace — required, else co-composed packages collide on `Log.hh`. |
| `--proto-out proto` | the package's proto lands at `proto/system/<X>/` (keyed off the `.art` **FQN**, not `--out`); label `//proto/system/<X>:<X>_proto`. |

What lands where — the labels a consuming composition derives from
`import system.<X>.*` (all resolved in `fc_app.py`
`_imported_node_lib` / `_imported_package_impl_deps` /
`_imported_package_proto_deps`):

- `//src/lib:<X>_lib` — the node class + wiring (regenerated every run; the proto
  dep is auto-correct).
- `//src/impl:<X>_impl` + `//src/impl:<X>_state` — handler bodies + state structs.
  **Write-once**: the gen-fc family refuses to overwrite `src/impl/*` and its
  `BUILD.bazel` without `--force` — so a custom algo target or a `select()`
  survives regen. **`--force` CLOBBERS the write-once
  impl** — back it up first if you must refresh lib+proto that way; plain regen
  (no `--force`) skips impl.
- `//proto/system/<X>:<X>_proto` — the package's own messages (a consuming SWP
  links just these, not the framework `//platform/proto` aggregate).

A `gen-fc` run on a `component.art` that `import`s the package then
LINKS these prebuilt targets and does **not** regenerate the imported node
(filtered in the per-node loop + `BUILD.lib/impl.j2`). Externally (the package taken
into another workspace as a bazel module of its own) the same node resolves
module-qualified, as `@<X>//src/lib:<X>_lib`.

Verify a fresh package end to end:

```sh
bazel build //apps/<Cls>Tester/main:<X>_tester   # the in-repo tester links the package
```
