# services/com — the gRPC bridge

com is the rig's gRPC edge: `ComGrpcProxy` (:7700, SupervisorView, PerView, NmView, Provisioning,
DiagView, UcmView), `TraceForwarder` (:7710, TraceStream) and `LogForwarder` (:7711,
LogStream). The RPCs are defined in `proto/supervisor_bridge.proto`; the handlers live in `impl/`.

## Transport security

All three servers take their credentials from one helper, `impl/com_tls.hpp` (`make_server_creds`).
On a deployed rig the launcher (`theia-run.sh`) exports `THEIA_COM_TLS_REQUIRED=1`: com serves mutual
TLS against the fleet CA or does not start. A developer's `theia start` (no REQUIRED) keeps the opt-in
behaviour.

They also start through one helper, `start_server` in the same file. In file mode the certificate, key
and CA are read once per process and checked as gRPC will load them (the key parses and is the
certificate's); a check that fails, such as a key file still empty or half written at the start, is
tried again every 500 ms up to 10 times, and the result is shared by all three servers. The bind has
the same bounded retry for every server (a port the previous com has not yet released). Tests:
`test:com_tls_material_test`, `test:com_server_start_test`.

## Per-RPC roles

With `THEIA_COM_TLS_REQUIRED=1` every call is authorized before any handler runs
(`impl/com_authz.hpp`: one table `kRpcTable`, one function `authorize()`, applied by a grpc
`AuthMetadataProcessor` that `make_server_creds` attaches to the TLS credentials of all three servers).

- **The caller's role** comes from the verified client certificate: the URI SAN `theia:<role>:<id>`
  (preferred), else the subject OU. The fleet's signer (the ground station's gs-vault) writes both. Roles are
  ordered `operator` < `gs`; a higher role may do everything a lower one may. A certificate
  with neither (or an unknown role) is denied every RPC.
- **A board certificate is no caller.** The role `rig` proves a board to the ground station and opens
  nothing on another board (security model, rules I2 and N3): com denies it every RPC, the reading ones
  and the log and trace streams (:7710, :7711) included, also with `THEIA_COM_DEBUG_RPCS=1`. The lowest
  role com hears is `operator`.
- **debug** RPCs (raw injection) are denied for every role unless com runs with
  `THEIA_COM_DEBUG_RPCS=1`; then `operator` and `gs` may call them.
- **No RPC writes a rig's identity.** The former `Provisioning/Provision` carried a private key, its
  certificate and a VPN auth key over the wire; it is gone from the proto, the table and the handlers
  (security model, rule Z2: a private key is made on the board). `GetProvisionStatus`, a read, stays.
- An RPC that is not in the table is **denied** (also RPCs of services com does not serve).
- A refused call ends `PERMISSION_DENIED` with the reason, e.g.
  `com: /services.com.UcmView/Start needs role gs; caller 'alice' (role operator from uri)`,
  and com logs one `authz:` line.
- Without `THEIA_COM_TLS_REQUIRED` nothing is checked (developer run, as before).

| RPC | minimal role |
|---|---|
| SupervisorView/Subscribe | operator |
| SupervisorView/ListMachines | operator |
| SupervisorView/GetSystemInfo | operator |
| SupervisorView/GetTraceConfig | operator |
| SupervisorView/GetLogLevelConfig | operator |
| TraceStream/Subscribe | operator |
| LogStream/Subscribe | operator |
| PerView/ListSchemas | operator |
| NmView/GetStatus | operator |
| NmView/WifiScan | operator |
| SupervisorView/RestartChild | operator |
| SupervisorView/TerminateChild | operator |
| SupervisorView/Reload | operator |
| SupervisorView/ListFragments | operator |
| SupervisorView/ConfigureLogLevel | operator |
| SupervisorView/ConfigureTrace | operator |
| SupervisorView/GetTombstone | operator (crash memory, not for peers) |
| PerView/Snapshot | operator (writes a backup file) |
| PerView/GetSnapshot | operator (the whole config store) |
| UcmView/GetBoard | operator |
| UcmView/GetImage | operator |
| UcmView/Check | operator |
| UcmView/Install | operator |
| UcmView/GetCampaign | operator |
| Provisioning/GetProvisionStatus | operator |
| UcmView/Start | gs |
| UcmView/Go | gs |
| UcmView/Back | gs |
| NmView/AddWifi, RemoveWifi, SetVpn, SetAutoConnect, ConfirmConfig, AbortConfig | gs |
| SupervisorView/StartChild | debug |
| SupervisorView/InjectSignal | debug |
| SupervisorView/CallService | debug |
| DiagView/SendUds | debug |

All names are `/services.com.<Service>/<Method>` on the wire. Who uses what: the ground station
(gs-api, role `gs`, CN `fleet-gs`) calls ListMachines, PerView/GetSnapshot, the UcmView
RPCs; operators (supervisor-gui, rtdb, with a certificate from `tools/operator-cert.sh` of the `ground-station` repo, role `operator`) observe,
manage the tree and configure trace and log levels.

Adding an RPC to the proto means adding it to `kRpcTable`: `//services/com/test:com_roles_test` fails
on any RPC of the proto that the table does not name (and on table rows the proto does not have).

## Tests

- `//services/com/test:com_roles_test` — the role table against the proto, and an in-process server
  built with com's real credentials (`THEIA_COM_TLS_REQUIRED=1`) answering rig / operator / gs
  certificates generated in the test (a board certificate denied every RPC, debug RPCs, no call and no
  message that carries a key, unknown RPCs, OU fallback, URI-over-OU, a developer run staying open).
- `//services/com/test:test_systeminfo_roundtrip` — nanopb ↔ libprotobuf SystemInfo.
- `//services/com/test:test_cert_agreement` — com/crypto certificate agreement (skips without crypto).
