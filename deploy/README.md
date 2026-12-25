# deploy/ — local Theia rigs in Docker

Brings up three **bare-rig** containers (`central`, `compute`, `frontal`) that
[colony](https://github.com/perotheia/colony) provisions over SSH, driven from
the Ground Station UI — the **local mirror of a real fleet** (rpi4 + jetson),
but all-amd64 so no cross-build or physical board is needed.

The containers do **not** self-provision. They boot empty, run an `sshd` with
colony-api's pubkey in `root`'s `authorized_keys`, and wait. The full lifecycle
— enrol → provision (runtime from S3) → deploy (app via Mender / a Distribution)
— runs through the Ground Station exactly as it would against a physical rig.

## Topology

```
   host (shared network_mode: host → one network + one TIPC namespace)
  ┌─────────────────────────────────────────────────────────────┐
  │   ┌──────────────────┐         ┌──────────────────┐         │
  │   │  theia-central   │         │  theia-compute   │         │
  │   │  hostname=central│         │  hostname=compute│         │
  │   │  sshd  :2201     │         │  sshd  :2202     │         │
  │   │  (TIPC inst 0)   │ ◄─TIPC─► │  (TIPC inst 1)  │         │
  │   │  coordinator:    │         │  app compute     │         │
  │   │  supervisor+     │         │  processes       │         │
  │   │  singletons,com  │         │                  │         │
  │   └──────────────────┘         └──────────────────┘         │
  └───────┬───────────────────────────────┬─────────────────────┘
       host:2201                       host:2202
       (colony SSH → central)          (colony SSH → compute)
```

The rigs share the host network, so their sshd ports **must** differ
(2201/2202, and 2203 for `frontal`, which the drawing leaves out) — a real rig
owns `:22`, but several rigs on one host net can't.

## Lifecycle (colony-driven, over SSH)

1. `docker compose up` starts each rig: `sshd -D` on its port. Empty
   `/opt/theia/{bin,config}` until provisioned.
2. From the Ground Station UI → **Connect a new device**: SSH-probe the rig
   (`<host-ip>:2201` / `:2202`). colony-api's key is already authorized, so the
   probe + identity-set succeed and the rig appears as a target. GS matches the
   device by `identity_data.device_id` (`central`/`compute`), not MAC.
3. **Provision** (colony `orchestrate`): ansible installs the runtime/base from
   the S3 runtime plane, lays down the supervisor + executor.json, setcaps the
   binaries, configures the TIPC bearer, and starts the supervisor (systemd
   inside the container, or a foreground supervisor — colony's choice).
4. **Deploy a Distribution**: the runtime build → colony (base), the app build
   → Mender (overlay), each fanned out to the role's assigned rig.

## The update of a vehicle

**Mender updates a board.** Its update module, `theia-update`, lays the package, switches, checks and commits or goes back, and
writes a record (`platform/runtime/ota/README.md`). No service of ours takes part.

**UCM lets several boards keep an update, or none.** One per vehicle, on the board that has the shared store; it starts nothing on
a board. The ground station opens a campaign with it (`UcmView.Start`: each board and its release), then makes one Mender deployment
per board. The packages are made with `release-swp --together`: a board lays such a package only when a campaign is open for it.

```
ground station ── Start ──► com ──► UCM ── update/campaign = open ──► shared store
       └── a deployment per board ──► Mender ──► theia-update: lay, switch, check, then hold
                                                  each writes update/<board> into the store
UCM reads them:  all held ─► go   ─► every board commits ─► done
                 one failed, 20 minutes over, Back ─► back ─► every board takes it back
                 one lost its power between go and commit ─► broken, that board named: a person decides
```

UCM says `go` by itself; with `require_user_confirm: 1` a person does (`UcmView.Go`). Its settings, also when a campaign may be
started: the `params` of `system/services/ucm/package.art`, for one machine `deploy/config/<machine>/ucm.json`.

## Quick-start

```bash
export PATH="$PWD/.venv/bin:$PATH"

# Build the rig image + bring up the rigs and the cluster etcd.
docker compose -f deploy/docker-compose.yml build
docker compose -f deploy/docker-compose.yml up -d

# The etcd service always comes up with the stack (127.0.0.1:2379). On a host
# that already runs an etcd on :2379, stop that one first: the ports collide.

# Verify colony (on the GS host) can reach them:
#   ssh -p 2201 root@<host-ip> hostname   # → central
#   ssh -p 2202 root@<host-ip> hostname   # → compute
#   ssh -p 2203 root@<host-ip> hostname   # → frontal

# Then drive enrol → provision → deploy from the Ground Station UI.
```

Drive TIPC directly from the host: `tdb ps` (shares the host TIPC namespace).
Tear-down: `docker compose -f deploy/docker-compose.yml down`.

## Files

| File | Role |
|---|---|
| `rig/Dockerfile`              | The bare-rig image: Ubuntu + sshd + ansible-target prereqs (python3, sudo, awscli, dpkg, libcap2-bin, tipc) + the FC runtime libs. No Theia baked in. |
| `rig/colony_authorized_keys`  | colony-api's pubkey (the provisioning key), baked into the rig's `root` authorized_keys. Matches `GET /pubkey` on colony-api. |
| `docker-compose.yml`          | The three rigs (central :2201, compute :2202, frontal :2203) + the cluster etcd. |
| `logs/` (gitignored)          | Per-rig log captures (bind-mounted to `/var/log/theia`). |

## Notes

- **All-amd64 (host abi).** The rigs probe as `amd64`, so a Distribution role
  must carry the `amd64`/host build. To exercise the heterogeneous
  bookworm-arm64 + focal-arm64 path you need real boards (rpi4 + jetson).
- **Enrol by identity, not MAC.** The composer containers report
  `identity_data.device_id` (`central`/`compute`), `mac=null` — GS accepts them
  by `device_id`, matching the UUID-identity design (MAC was the old model).
- **Supervisor addressing is machine-shifted.** The master's supervisor binds
  `supervisor_ctl` at `0x80020001:0`, each zonal at `:machine` (compute → `:1`),
  so PG members (which target instance 0) deterministically reach the master and
  `com`'s `for_instance(N)` reaches board N — no anycast collision in the shared
  TIPC namespace.
- **The runtime plane must not lag the manifest.** `theia release services
  --arch jammy` bakes the current `executor.json` (incl. ucm)
  into the S3 plane; a stale plane deploys a supervisor tree missing FCs. If a
  master boots without ucm, re-release from HEAD then re-orchestrate.
- **Legacy headscale compose deleted** (VPN killed).
