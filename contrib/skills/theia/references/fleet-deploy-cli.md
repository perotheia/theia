# Fleet operations from the CLI — the GS web UI as `theia` verbs

The command-line analog of the whole Ground Station (GS) web UI: **enroll a
board, list the fleet, list releases, deploy, roll out, and manage/decommission
a target** — all from the same APIs the browser drives, no browser needed. For a
headless operator on a build box or over SSH.

| GS UI | `theia` verb | Plane |
|-------|--------------|-------|
| Connect / Create-Target | `theia enroll` | onboarding |
| Fleet device table | `theia fleet` | inventory (read) |
| Releases tab | `theia releases` | S3 build catalog (read) |
| Deployment tab | `theia deploy` (+ `deploy status`) | colony + Mender |
| Rollouts tab | `theia rollout` | Mender app, phased |
| Target actions (pin/delete) + Action History clear | `theia target` | inventory + history |

The **usual order**: `enroll` a board → confirm with `fleet` → check builds with
`releases` → `deploy` (or `rollout`) → watch with `deploy status` → `target
delete` to decommission.

`theia provision <rig>` installs the runtime plane alone through the same API;
it is described in [provision-orchestrate.md](provision-orchestrate.md).

Both verbs are thin clients over the GS web API. They mutate the fleet
(orchestrate runtime debs, create Mender deployments), so they are **operator
verbs**, not dev-loop verbs — they live in `tools/theia.py`, NOT in the theia
MCP server (which is dev-loop + inspect only, release/deploy human-gated).

## Environment

```
$THEIA_GS_URL        GS base URL (default http://localhost:8088); its scheme names the door
$THEIA_GS_CA         the fleet CA             } at the page's port (https): an operator's certificate of
$THEIA_GS_CERT       the operator certificate } the fleet. Default: ca.crt, operator.crt, operator.key in
$THEIA_GS_CERT_KEY   its key                  } ~/.config/theia-fleet (or $THEIA_FLEET_DIR)
$THEIA_GS_KEY_FILE   the file with the GS API key, at the host's door (http://127.0.0.1) only
$THEIA_GS_KEY        the key itself, if no file is named
```

The ground station has two doors, and `$THEIA_GS_URL` says which one the CLI takes.

**The page's port** (`https://<gs>:8088`, the ground station's `gs-web`) is the door for people, from anywhere
in the fleet zone. It passes nothing without a verified certificate of the fleet with the role `operator`
(`web/nginx.conf.template` in the `ground-station` repository); a board's certificate is refused, and a key that
a caller sends changes nothing. The ground station's `tools/operator-cert.sh <name>` makes the three files (the
first time at the ground station's host, a renewal from anywhere with the certificate in hand) and prints the
three variables. The CLI sends no key there.

**The host's door** (`http://127.0.0.1:8090`, `gs-api`) is on the ground station's own host only. It wants
`X-GS-Key` on every `/api` route except `/api/health`, reads included (`api/gs_api/app.py` and `auth.py`). The key
must match the gs-api `GS_API_KEY` env; each ground station has its own, its value is never written in a
document, and it never leaves that host: name its file in `$THEIA_GS_KEY_FILE`.

A ground station from before this (a page on plain `http://<gs>:8088` that adds the key for whoever reaches it)
still answers the CLI as it did; it is to be moved to the two doors.

## The two-plane model (why deploy touches two systems)

A Theia rig runs in **two planes**, deployed by **two different systems** —
the GS aggregates both, and `theia deploy` dispatches to both in one call:

| Plane | What | Deployed by | GS authority |
|-------|------|-------------|--------------|
| **runtime / base** | the framework debs (`theia-runtime`, `theia-services`) | **colony** orchestrate — SSH, apt install, sets the device `base_version` tag | `base` |
| **app** | the application SWP (`.mender` artifact) | **Mender** — `create_deployment`, on-device `theia-swp` update module | `app` |

A **Distribution** is the named unit that binds them: `{name, version,
roles:[{role, abi, runtime_build, swp_build}]}`. Deploying a Distribution to a
device = colony(runtime_build) + Mender(swp_build), gated on the device's
inferred ABI matching the role's `abi`.

ABI is LSB-codenamed: `bookworm-arm64` (rpi4), `focal-arm64` (jetson AGX),
`jammy-arm64` (orin nano), `noble-amd64` (x86_64, Ubuntu 24.04). The device's
`_rig_abi` tag must equal the role's `abi` or GS rejects the deploy.

## `theia enroll` — onboard a board (GS Connect / Create-Target)

A board must be enrolled before it can be a deploy target: GS accepts its Mender
auth-set (so Mender will deploy) and confirms it in the Observability cluster.
The board's **NAME** (the Mender `name` tag) is what every other verb resolves —
it survives re-enrol because Mender ties it to the immutable MAC.

```
theia enroll pending                        # boards checking in, not yet accepted
theia enroll connect <mac> [--name N] [--fleet F] [--group G] [--watch]
theia enroll preauth [--id UUID] --pubkey <pem|@file> [--name N] [--fleet F]
theia enroll identity <host> <uuid>         # stable identity via colony SSH
theia enroll probe <host>                   # SSH-probe MAC+hostname (prefill)
```

Two onboarding paths, matching the GS Connect modal:

- **connect (reactive)** — the board is already checking in as `pending`
  (`enroll pending` lists them by MAC). `enroll connect <mac> --name <name>` accepts
  it. `--watch` polls until it shows present in the cluster.
- **preauth (proactive)** — pre-authorize BEFORE the board checks in:
  `enroll preauth --id <uuid> --pubkey @<name>.pem --name <name>`. Mender auto-accepts
  when the board first connects reporting that UUID identity + key. `--id`
  defaults to a fresh UUID (printed).

**Stable identity.** For a board that gets reflashed/re-imaged, pin its Mender
identity to a UUID so Mender matches it by `device_id` (not a rotating MAC):
`enroll identity <host> <uuid>` (colony SSHes in, writes the identity script,
restarts mender-auth). Pair it with `enroll preauth --id <same-uuid>` for a
stable-identity onboard that survives reflash.

## `theia fleet` — the device table + group actions (GS Fleet view)

```
theia fleet [list] [--fleet F | --group G]   # every enrolled device (with header)
theia fleet types                            # the Type dropdown options
theia fleet groups                           # named groups + counts
theia fleet group   <device> <group>         # move a device into a group
theia fleet ungroup <device> [group]         # remove from its group (auto-resolved)
```

Rows show `name  fleet  base_version  reachable_ip  group [📌 if pinned]`.
`base_version` is the **live-reported** runtime (falls back to the recorded tag).
`fleet` is the hardware-capability class (Mender `device_type`); `--fleet` /
`--group` filter the list. `group`/`ungroup` write the Mender inventory group —
`ungroup` with no group name resolves it from the device.

## `theia releases` — published builds (GS Releases tab)

A **release** is a single published build. Two kinds (+ roles):
- **base** — the runtime plane: platform builds per ABI (key = `<ver>-<abi>`).
- **app** — the SWP plane: the user's **Applications** (fleet/app/version).
- **roles** — per-board role `.mender` bundles (L4-C campaign; list-only).

> A `release` is ONE build. A **Distribution** COMBINES a base + app per role —
> that's a separate verb, `theia distributions` (below). (The GS UI briefly
> mislabeled the app catalog "Distributions"; it's **Applications**.)

```
theia releases                 # base + app (the two deployable kinds)
theia releases base            # runtime builds, per ABI
theia releases app             # Application SWPs (+ requires base version)
theia releases roles           # role bundles
```
(`runtime`/`apps` are accepted aliases for `base`/`app`.)

The `[L P]` marks: **L**ocked (deployed → immutable, re-iterate = a new version,
never a clobber) and **P**inned (operator delete-guard). The `app` kind prints
each SWP's required base version (the deploy/rollout runtime-compat gate).

**Pin / unpin** (the S3 delete-guard) and **delete** (GUARDED — a pinned build
409s, unpin first):

```
theia releases pin    base <key>                 # e.g. 0.3.0-noble-amd64
theia releases unpin  base <key>
theia releases pin    app  <fleet> <app> <ver>
theia releases unpin  app  <fleet> <app> <ver>
theia releases delete base <key>
theia releases delete app  <fleet> <app> <ver>
```

`roles` has no pin/delete (role bundles prune with their fleet/version). A
`locked` (deployed) build should not be deleted — re-iterate to a new version
rather than clobbering the deployed one.

## `theia distributions` — combined bundles (GS Distributions tab)

A **Distribution** binds per-role builds — `{name, version, roles:[{role, abi,
base build, app build}]}` — into the one unit `theia deploy` consumes.

```
theia distributions [list]
theia distributions create <name> <version> --role <role>:<abi>:<base_key>[:<app_swp>] ...
theia distributions delete <name> <version>
```

`create` takes one `--role` per role (arity = role count); each is
`role:abi:base_build[:app_swp]`, e.g.
`--role central:noble-amd64:0.3.0-noble-amd64:base-0.1.0-noble-amd64`. GS
enforces `role.abi == base_build abi == app_build abi`.

## `theia deploy` — one Distribution → one device

```
theia deploy <distribution> <device> [--version V] [--ip IP]
             [--publish] [--watch]
theia deploy --list
```

- `<distribution>` — a GS Distribution name (`theia deploy --list` to see them).
- `<device>` — a device **NAME** or its GS UUID. The verb
  resolves NAME → UUID via `GET /api/devices`.
- `--version V` — the Distribution version; default is the **newest** for that name.
- `--ip IP` — the IP colony SSHes to; default is the device's reachable_ip.
- `--publish` — bridge the role's app SWP `.mender` into the Mender store first
  (`POST /api/planes/apps/publish`). Needed the **first** time an app version is
  deployed; harmless to repeat. The `swp_build` string `base-0.1.0-noble-amd64`
  splits into `app=base`, `version=0.1.0-noble-amd64`.
- `--watch` — poll BOTH planes to a terminal state and print it.

The verb is **arity-1**: one role → one device (the common single-board case).
A multi-role Distribution errors out and points you at the GS UI. Extend the
verb if a multi-board CLI deploy is ever needed.

**What it prints:**
```
$ theia deploy <distribution> <device> --publish --watch
theia deploy: publish base-0.1.0-jammy-arm64 → mender: ok
theia deploy: <distribution>:0.1.0 → <device>
  role master: runtime 0.3.0-jammy-arm64 (colony <id>) + swp base-... (mender <id>)
  colony <id>: finished (ok)
  mender <id>: already-installed
```

`--watch` reads both planes from `GET /api/deployments` (colony `base` rows,
`status` finished/failed + `statistics.status`) and
`GET /api/deployments/{id}/devices` (Mender per-board terminal status:
success / failure / already-installed / noartifact / aborted). Returns non-zero
if either plane fails.

### `theia deploy status [device]` — the Action History

```
theia deploy status            # every deployment, both planes
theia deploy status <device>   # only rows naming this device
```

Prints the aggregated `[base]`/`[app]` rows (colony + Mender), each with its
`status` and non-zero `statistics.status` counts (`success=1`,
`already-installed=1`, `failure=1`, …). The aggregate rows carry no device-id
list, so the optional `[device]` filter matches the device **name** as a
substring of the deployment name (`orchestrate-<device>`, `<device>-base-…`) — the same
linkage the GS Action History surfaces.

## `theia rollout` — phased app-SWP upgrade across a fleet

A rollout is a **named, stateful** entity (persisted to
`s3://theia-rollouts/<name>/index.json`): it splits the target fleet/group into
N phases, launches phase 1 now, and the operator **gates** each next phase.
**APP PLANE ONLY** — the runtime/base is (re)provisioned separately, never rolled.

```
theia rollout create <name> --app <app> --to <ver> [--fleet F | --group G]
                     [--from <ver>] [--phases N] [--scheduled]
theia rollout advance <name>     launch the next phase
theia rollout status  <name>     phases + per-board SW compare
theia rollout abort   <name>     halt (already-deployed phases stay)
theia rollout list               every named rollout
theia rollout delete  <name>     remove the entity
```

- `--app` / `--to` — the published app + target version (required for create).
- `--fleet` / `--group` — the target set; default fleet `theia-rig` (the lab fleet).
- `--from` — optional current-version filter (only devices on `from` are rolled).
- `--phases N` — split into N phases (default 2).
- `--scheduled` — create WITHOUT launching phase 1 (gate it manually with `advance`).

`create` hits the GS **runtime-compat gate**: every targeted device's
`base_version` must satisfy the app SWP's `requires_runtime`. The gate compares
the base_version **semver prefix** (`0.3.0-jammy-arm64` → `0.3.0`) against the
bare requirement — a device on the wrong runtime blocks the rollout with a 409
`runtime-incompatible`.  (This is APP-plane; provision the runtime plane first
with `theia deploy` if the gate rejects.)

`status`/`list` read `phases` as a **list of phase dicts** and `current_phase`
as the index — not counts. `status` also prints `sw_compare`: per-board
current→target with a ✓ when a board is already at target.

**The full lifecycle (2 phases):**
`create` → phase 1 launched (Mender deploying) → `status` (phase 1/2, sw_compare) →
`advance` → `abort` → `delete`.

## `theia target` — manage / decommission a device (GS Target actions)

```
theia target list                # every target + manageable state (pin/runtime)
theia target pin    <device>     # guard from deletion
theia target unpin  <device>
theia target delete <device>     # decommission (Mender delete) — GUARDED
theia target clear  [device]     # clear FINISHED deploy history (Action History)
```

`target list` is the management view (id + runtime + pin + auth state). Unlike
`fleet`, it flags **GHOST** rows — an accepted auth-set with no inventory/runtime
(a stale re-enrol orphan). Those are hidden from `fleet` but ARE deletable
targets; `target delete` purges the orphan auth-set (see the decommission note).

`delete` is the **inverse of enroll** — the board leaves the fleet. It is
GUARDED: a pinned device must be `unpin`'d first (the destructive op is
deliberately two-step). `clear` prunes finished colony actions from the shared
Action History — no device = a GLOBAL prune; a device scopes the colony prune to
that rig. `<device>` is a NAME or GS id.

> Note: pin/unpin write a Mender `pinned` tag via the inventory `PUT .../tags`
> endpoint, which is a TRUE REPLACE (Mender removes attributes not provided;
> `PATCH` is the merge/upsert). Inventory can lag a few seconds reflecting the
> write, so `fleet` may briefly show the old pin state after an unpin.

## GS route map (what each verb calls)

| Verb | Method + route |
|------|----------------|
| `enroll pending` | `GET /api/devices/pending` |
| `enroll connect` | `POST /api/devices/connect` |
| `enroll preauth` | `POST /api/devices/preauthorize` |
| `enroll identity` | `POST /api/devices/set-identity` |
| `enroll probe` | `GET /api/devices/probe?host=` |
| `fleet` / `fleet types` / `fleet groups` | `GET /api/devices`, `/api/devices/types`, `/api/devices/groups/list` |
| `fleet group` / `fleet ungroup` | `POST` / `DELETE /api/devices/{id}/group` |
| `releases base\|app\|roles` | `GET /api/planes/runtime\|apps\|roles` |
| `releases pin\|unpin base\|app` | `POST /api/planes/runtime\|apps/pin` |
| `releases delete base\|app` | `DELETE /api/planes/runtime\|apps` |
| `distributions list` | `GET /api/planes/distributions` |
| `distributions create` | `POST /api/planes/distributions` |
| `distributions delete` | `DELETE /api/planes/distributions` |
| `deploy --list` | `GET /api/planes/distributions` |
| `deploy` (resolve device) | `GET /api/devices` |
| `deploy --publish` | `POST /api/planes/apps/publish` |
| `deploy` | `POST /api/deployments/distribution` |
| `deploy status` / `--watch` | `GET /api/deployments`, `GET /api/deployments/{id}/devices` |
| `target list` | `GET /api/devices` |
| `target pin\|unpin` | `POST /api/devices/{id}/pin` |
| `target delete` | `DELETE /api/devices/{id}` |
| `target clear` | `POST /api/deployments/clear` |
| `rollout create` | `POST /api/deployments/rollouts` |
| `rollout advance` | `POST /api/deployments/rollouts/advance` |
| `rollout status` | `GET /api/deployments/rollouts/{name}` |
| `rollout abort` | `POST /api/deployments/rollouts/{name}/abort` |
| `rollout list` | `GET /api/deployments/rollouts` |
| `rollout delete` | `DELETE /api/deployments/rollouts/{name}` |
| `provision` | `POST /api/deployments/base` |
| `provision --list` / `provision status` | `GET /api/planes/runtime`, `GET /api/deployments` |

## Mental model

- `theia enroll` = **admit a board** to the fleet (Mender accept + cluster confirm).
- `theia fleet` / `theia releases` = **read** the inventory and the build catalog.
- `theia deploy` = **install a specific version** on a specific board (both planes, once).
- `theia rollout` = **migrate a fleet's app** version-to-version, phased and gated.
- `theia deploy status` = **read** the Action History (what happened, both planes).
- `theia target` = **guard / decommission** a board, or **clear** the history.
- Both defer all policy to the GS: ABI gate, runtime-compat gate, colony/Mender
  orchestration. The verbs just marshal the request and report the terminal state —
  they never bypass the GS. If a deploy is rejected, the GS said no; fix the
  device tags / runtime plane, don't work around it.
