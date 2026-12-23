# Go processes: `artheia gen-go` and the Go runtime

A composition can be a Go process instead of a C++ one. The wire, the supervisor, the
manifest, `theia install` and the config files are the same, so Go and C++ nodes mix
freely in one `.art`. Runtime: `go/` (module `github.com/perotheia/theia/go`). Generator:
`artheia/artheia/generators/go_app.py`, templates `go_*.j2` beside those of `gen-fc`.

## Commands

```sh
theia init --name car --with-go          # adds go.mod, go.sum, the Bazel module lines
artheia gen-go system/car/component.art  # apps/<Comp>/{lib,impl,main}, apps/msgs
artheia gen-manifest system/car/component.art manifest/car/manifest.py
theia manifest car && theia install car && theia start
```

`--with-go` also works on an existing workspace. gen-go needs `go` and `protoc` on PATH
(or artheia's `[probe]` extra). One `.art` with both languages: generate each composition
on its own, `gen-go --composition A …` and `gen-fc --composition B …`.

| path | what |
| --- | --- |
| `apps/<Comp>/lib/<node>.go` | regenerated: the handler interface, `Call<Op>`, `Broadcast<Msg>`, `Join<Msg>`, `To<Peer>` |
| `apps/<Comp>/impl/<node>.go` | yours, written once (`--force` overwrites): state and handlers |
| `apps/<Comp>/main/` | regenerated; `//apps/<Comp>/main:<package>`, the label a C++ process has |
| `apps/msgs/…` | regenerated: the messages, with the fixed sizes of the C++ structs |

After a change of the `.art` the compiler names the handlers that impl still lacks.
A new import in impl needs a line in `impl/BUILD.bazel`.

## Rules in impl

- `On<Msg>`, `Handle<Op>` and `Init` run in the node, one at a time: no locks for its state.
- From another goroutine use `s.n.Post(func(){…})`. Timers: `s.n.After`, `s.n.Every`.
- Do not block in a handler. The beat stops after a second in one handler, and the
  supervisor ends the process after 3 s without a beat. Long work goes in a goroutine.
- `Call…` waits for the reply, 3 s unless ctx says otherwise. Two nodes that call each
  other from their handlers wait for each other until that deadline.
- A string, bytes or repeated field longer than its size in the `.art` is an error at the
  sender (`limits.Err`): a C++ receiver could not decode it.
- Order: messages through one `theia.Ref` (`n.ToPeer.Cast(ctx, m)`) arrive in order, also
  across types. Between broadcasts of two types there is no order.
- A broadcast reaches the members of that moment, and nobody else; there is no replay.
- `theia.CallInto(ctx, ref, req, rep)` is a call with messages the program was not built
  with (`dynamicpb`, from descriptors). `n.WatchAddrs(type, lo, hi, fn)` tells the node when
  an address appears and goes.
- An address that another process of this machine serves is not taken: the process ends
  with exit code 78, and the supervisor does not restart it. As in C++.
- `s.n.Params(&v)` reads the node's section of `config/<process>.json`. `enabled` and
  `start_delay_ms` work as in C++.
- `s.n.Log()` is a `log/slog` logger that follows `THEIA_LOGGER` and the live level.

## gen-go refuses

State machines (`statem`), `node prebuilt`, `requires_rds`, nodes imported from a package,
one message type on two receiver ports, and two operations with one request type: a frame
carries its type only, so the receiver could not tell them apart. Trace control is accepted
and ignored. CPU affinity per node (`THEIA_NODE_CFG`) is C++ only: goroutines are not threads.

## Tests

```sh
cd go && THEIA_REQUIRE_TIPC=1 go test -race .            # live tests in a private namespace
bazel test //go/interop:interop_test --test_env=THEIA_REQUIRE_TIPC=1   # against C++ and the supervisor
go/gen.sh                                                # after a change under platform/proto
```

Without `THEIA_REQUIRE_TIPC` the live tests skip where the kernel has no TIPC.
arm64: `--platforms=@pero_theia//rules/config:rpi4`; no sysroot is needed, the binary is static.
