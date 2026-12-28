# rtdb — Remote Theia Debug Bridge (tdb over gRPC)

`rtdb` is `tdb`'s twin for **remote** operation. Same verbs, same output —
but driven over **gRPC** to `services/com`'s `SupervisorView` instead of local
TIPC, so an operator outside the DMZ can observe + control the system over an
IP connection. `com` is the gRPC↔Theia proxy; `rtdb` is its client.

The command + render layer is **shared** with `tdb` (`tools/tdb/tdb_commands`).
`rtdb ps` and `tdb ps` print byte-for-byte identically — only the transport
client differs (`rtdb_client.SupervisorClient` mirrors `tdb_client`'s method
surface over gRPC).

## Quick start

```bash
# 1. Generate the gRPC stubs (one-time; re-run if a .proto changes).
./tools/rtdb/gen_protos.sh

# 2. Use it (env.sh puts `rtdb` on PATH alongside `tdb`).
rtdb ps                          # live process list (against 127.0.0.1:7700)
rtdb --target 192.0.2.10:7700 ps # a remote machine's com
rtdb ps --follow                 # the same, polled (Subscribe)
rtdb supervisor                  # host facts
rtdb loglevel sm debug           # set a node's log level live
rtdb trace sm CAST_OUT           # enable a trace kind (control path)
rtdb restart p3                  # child lifecycle
rtdb                             # interactive REPL
```

## Verbs

The verbs it shares with `tdb`, **minus `get-snapshot`** (tdb's own, over TIPC;
rtdb has `snapshot` through com), plus the verbs that go through com's `PerView`
and `NmView`. `--target host:port` selects the `com` endpoint
(default `127.0.0.1:7700`).

| verb | purpose |
|---|---|
| `machines` | the cluster's machines (com's ListMachines) |
| `apps [--follow [s]]` | the supervisor tree |
| `ps [--follow [s]]` | flat process list: PID/TID/name |
| `supervisor` / `info` | host facts (GetSystemInfo) |
| `trace [off] <node> [KIND]` | ConfigureTrace — rtdb → com → supervisor → node |
| `trace-config` | stored trace config (GetTraceConfig) |
| `loglevel [<node> [lvl]]` | read / set a node's log level (live) |
| `tracecat [--json]` | follow the TRACE stream (com's TraceForwarder, gRPC `:7710`) |
| `logcat [<tag-glob>:<lvl> ...] [--json]` | follow the LOG stream (com's LogForwarder, gRPC `:7711`) |
| `restart <name>` / `terminate <name>` | child lifecycle |
| `schemas [<config_type>]` | per's schema registry (PerView) |
| `snapshot [<label>]` | trigger a per config backup (PerView) |
| `wifi scan\|status`, `vpn on\|off` | nm's wifi view and VPN policy (NmView) |
| `sw` | each machine's software state, read from per |
| `image [check \| install <release>]` | this board's own update on a person's word (com's UcmView → UCM's UcmImageIf): what it runs and is offered; ask the server; install the release on offer, only while parked |

## How the wire path looks

```
+--------+  gRPC :7700     +---------------+   AF_TIPC      +------------+
|  rtdb  | ──────────────▶ │  services/com │ ─────────────▶ │ supervisor │
| python │                 │  (C++ proxy)  │   localhost    │  (C++)     │
+--------+                 +---------------+                +------------+
```

The live tree is a **poll**, not a push: the supervisor's event firehose is
in-process only (no remote egress), so `com`'s `Subscribe` polls `GetTree` and
streams each `TreeSnapshot` — exactly what `tdb ps --follow` does locally.

`tracecat` and `logcat` are two verbs on two more gRPC servers of `com`, on the
`--target` host: `tracecat` follows TRACES from the `TraceForwarder` (`:7710`),
`logcat` follows the nodes' LOG lines from the `LogForwarder` (`:7711`).

## Regenerating stubs

`./tools/rtdb/gen_protos.sh` runs `grpc_tools.protoc` against
`services/com/proto/supervisor_bridge.proto` +
`platform/proto/system/supervisor/supervisor.proto` +
`platform/runtime/proto/platform_runtime/runtime.proto` +
`platform/proto/system/services/ucm/ucm.proto`, dropping
`*_pb2.py` / `*_pb2_grpc.py` under `tools/rtdb/_gen/` (gitignored). Re-run
after any `.art` edit that changes a supervisor message type.

## Library usage (drive from tests)

```python
import sys; sys.path.insert(0, "tools/rtdb"); sys.path.insert(0, "tools/tdb")
from rtdb_client import SupervisorClient

c = SupervisorClient("127.0.0.1:7700")
snap = c.get_tree(timeout=3)
assert any(ch.name == "p1" for ch in snap.children)
c.restart_child("p1")
c.stop()
```
