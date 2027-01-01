# Updates of a board

Mender brings an update to the board; **`theia-update`** (`update/`, C++, in `theia-runtime`) does everything that
happens there. Mender's modules (`modules/theia-swp`, `modules/theia-release`) are a few lines of sh that call it with
their own name; `theia release --s3` ships them and the launcher `theia-run.sh`, and colony puts them on every rig.

There are no A/B partitions: a release is a folder `/opt/theia/releases/<version>/`, and the link `current` names the
one that runs. `theia-update` is the only writer of `current` and `previous`.

| type of artifact | what it is |
|---|---|
| `theia-swp` | a software package (`theia release-swp`): its own programs, its tree, `app.json`; laid over the runtime's services |
| `theia-release` | a whole release: `bin/ lib/ config/` (`mender/artifact/build-artifact.sh` of `ground-station`) |

## What happens

| Mender's step | `theia-update` |
|---|---|
| `ArtifactInstall` | judge the payload, lay the release beside the running one, switch, restart the supervisor, **check** |
| `ArtifactCommit` | writes down that it stays. It checks nothing: whoever holds an update back before its commit holds one that runs |
| `ArtifactRollback` | back to the former release, and the same check on that one |
| `Cleanup` | old releases go: not `current`, not `previous`, no `runtime-*`, not the 3 newest of the others (`THEIA_SWP_RETAIN`) |

The board's own runtime becomes its first release by `theia-update first runtime-<version>` (colony calls it). The same
runtime once more changes nothing; a new one becomes current, and the packages for it come after it.

**The record**, `/var/lib/theia/update/record.json`, is written before each step: `artifact`, `type`, `from`, `step`
(`judging`, `laying`, `switching`, `checking`, `checked`, `done`), `result` and `reason`. It decides after a power cut
what the way back has to do. The results:

**The same record in the vehicle's shared store**: etcd, key `update/<machine>-<number>` (`update/master-0`), written through `per` when the laying begins,
when the install step ends, and after a commit or a way back. The update never waits for it and never fails by it: is the
store away, the record stays on the board and goes out at the next call. `theia-update report` sends it by itself
(colony's Mender inventory script calls that), `theia-update record [BOARD]` prints what the store has. Who wants to follow
an update subscribes to the key (`WatchConfig`).

**One of several boards.** A package made with `theia release-swp … --together` says `"together": true` in its signed
`app.json`. A board lays it only when UCM has an update open (key `update/campaign`: name, try, state, the release of each
board) in which this board stands with this release; else, and also when the store does not answer, it is refused. After the
check the board holds: the package's own script before the commit calls `theia-update hold`, which answers 21 ("ask me
again", every 5 s) until UCM's word is there: `go`, or `back` with the reason. No word: Mender goes back after 30 minutes,
after a power cut at once. The commit itself also refuses without the `go`. The word of another try does not count. `done` of
the own name and try is a `go` too: the others kept the release by the same word.

- **UCM's part.** `go` stands until every board has written `good` or `back` itself; only then `done`, or `broken` with the
  board's name. A campaign that gets no `go` within 20 minutes of its opening goes `back`: also when a board never reports.
  The minutes are counted on a clock that nobody sets, and begin anew when UCM itself is started anew; each board's own 30
  minutes end it in any case.
- **Which boards there are** the boards say themselves: `theia-update report` writes a first record before any update, and a
  campaign with a name nobody has written is refused. One update, one name: `theia-update board` says it, the same until the
  end though the new release may call the machine otherwise.
- **A board that holds is there.** Each time Mender asks it, every 5 s, it writes `asked` anew; UCM sees by the change, on its
  own clock, that it lives. Silent for 15 s: no `go`, not by UCM and not by a person, who is told the board's name. Once the go is wanted, each board must show itself once more before it is said.
- **Made whole.** A board says in its record what `runs`. One that runs its release when the update is opened is `good` at once and
  gets no package; one board that changes is enough. So after `broken` the same release, or the former one, for all boards is an
  update like any other. The former one does not take back settings that the kept release had migrated.
- **The one window left.** Power that goes between a board's `go` and its commit, or in the few seconds before the `go`: Mender takes that board back, the others have
  kept the release. The campaign ends as `broken`, naming the board; nothing is undone, a person decides.
- **Who may write the key.** Whatever reaches `per` inside the vehicle's TIPC cluster: the vehicle is one trust. From outside only
  `com` leads there, and asks for the role `gs`.
- **Who says go.** UCM itself; with `require_user_confirm` = 1 for `ucm_daemon` in board 0's `config/ucm.json` a person.
- **Settings.** They are the vehicle's: of the boards that get one release, the lowest number migrates them, and restores them.

| `result` | |
|---|---|
| `good` | committed |
| `refused` | nothing was changed on the board, no service noticed |
| `back` | it failed, the former release runs and was checked |
| `back failed` | the former release is not well either: a person is needed |

## What is refused, before anything is switched

- **Names.** `version.txt` and the names of `app.json` match `^[A-Za-z0-9][A-Za-z0-9._+-]{0,63}$`: one path component.
- **The running release**, and a package that is called `runtime-*`.
- **Archives** (`.tar`, `.tar.gz`, `.tar.zst`) that hold anything but plain files and folders, an absolute path, a `..`, or that
  are damaged. Owner and rights in the archive are not taken, only "may be run".
- **Not refused, but said:** a program that runs now and that the new tree does not start (`WARNING: runs with … and is not
  started by …`). The check looks at the new tree's programs only. A plugin's belong into its own file, outside the release
  (`/usr/lib/theia/tree.d`).
- **A runtime that does not fit** `requires_runtime.txt` (major.minor): refused at once, so that Mender is not held up: the
  runtime comes first (the ground station does it in that order). `THEIA_SWP_RUNTIME_WAIT_S` lets a lab wait for it.
- **A tree that cannot be read**, one that starts a program which is not in the release, one for another machine.
  So also a package whose tree was made for a runtime before 0.3.4 and starts `vucm`, which is gone: make it again.

## The check

Within `wait_s` the board's one supervisor answers, and every permanent process that the release starts, with those of
`app.json`, keeps its pid for `stable_s`. A process that did not run before the update either is not demanded, with a warning,
unless `app.json` names it. Then the release's own `health`. What fails is named, in Mender's log and in the record.

```json
{"name": "wc", "artifact": "wc-0.1.0-<abi>", "abi": "<abi>", "requires_runtime": "0.3.1", "health": "health",
 "gate": {"wait_s": 180, "stable_s": 20, "hook_timeout_s": 15},
 "processes": [{"name": "ingest", "exe": "ingest"}, {"name": "link", "exe": "link"}]}
```

**Times:** 60 / 10 / 10 s; a package's `gate` (`release-swp --gate`) up to 300 / 60 / 60; in a lab
`THEIA_OTA_HEALTH_WAIT_S`, `THEIA_OTA_APP_STABLE_S`, `THEIA_OTA_HOOK_TIMEOUT_S`, not capped. `THEIA_OTA_HEALTH_WAIT_S=0` switches the
check off, with a warning: never on a fleet's rig.

**`health`** (`release-swp --health P`, or `apps/<app>/health`): run as the user `theia` in the release's folder, stdin empty, with
`THEIA_ROOT`, `THEIA_RELEASE`, `THEIA_ARTIFACT` and `LD_LIBRARY_PATH=<release>/lib`. 0 is healthy. The last line it prints goes into the log.
It holds the supervisor's `CAP_SYS_NICE` and nothing else, as the release's processes do: without it Linux shows it neither `/proc/PID/exe`
nor `/proc/PID/fd` of a child, and a check that looks there calls a running release dead. A child with a `user` of its own stays hidden from it.

**Settings:** a package with `migration/` has them migrated before the switch (`theia-migrate`), and restored on the way back.

## No key material in packages (hardening H)

No software package theia builds carries a private key or the dev CA. One
scanner, `tools/no_keys_gate.py`, gates every packaging path and FAILS the build
on a `*.key` / `*.p12` / `*.pfx`, a `*.pem` with `PRIVATE KEY`, any PEM private
key (RSA/EC/DSA/ENCRYPTED/OPENSSH/PGP) in any file, a certificate with
`O=Theia Dev`, a `tskey-` Tailscale key, an AWS key id or an S3/MinIO secret
assignment, in a directory or any archive (tar/tgz/zip/whl/.deb/.rpm/.mender,
nested, zstd included). The message names the file inside the artifact.

| path | gated |
|---|---|
| `theia release` | runtime debs + manifest upload copy + `manifest.tar.gz`, before any upload |
| `theia release-swp` | payload tarball, `.mender`, `--deb`; failing artifacts are removed |
| `theia release-role` | release tarball + `.mender` |
| `theia dist` | every staged `.deb` (app per-machine and runtime) |
| `theia build-debs` | every `.deb` / `.rpm` / wheel written |
| `theia models push` | the `metadata/` files |
| bazel `pkg_deb` (`rules/deb.bzl`) | the staged tree, inside the build action |
| CI `release-deb.yml` | every `.deb` before upload |

`--allow-dev-certs` tolerates the dev cert set (dev-CA certs + keys inside a
`certs/` dir) for a LOCAL dev bundle; every verb refuses it with `--s3`.
`release-swp` no longer copies `dist/manifest/<machine>/certs` into the SWP unless
`--allow-dev-certs` is given.

On the rig: `theia-update` does not lay `config/certs` (it warns if a
payload still carries `certs/`), and `theia-run.sh` reads certificates ONLY from
the fleet PKI (`/etc/theia/pki/{device.crt,device.key,ca.crt}`); the legacy
`current/config/certs` branch is gone. A rig without a fleet certificate now
refuses to start com (`THEIA_COM_TLS_REQUIRED=1`) instead of falling back to the
dev certs: run the provision / `pki-enroll` first (debug only: `THEIA_COM_INSECURE=1`).

**Migration for rigs that have the old certs.** Rigs installed from an SWP built
before this change hold the dev cert set, PRIVATE keys included, in
`/opt/theia/releases/<ver>/config/certs/` (and `current/config/certs` through the
symlink); `theia-run.sh` logs `ignoring legacy …/config/certs` while one exists.
1. Enroll the rig in the fleet PKI (colony `tasks/pki-enroll.yml`) BEFORE the
   next restart, so com finds `/etc/theia/pki`.
2. Remove the dev material: `rm -rf /opt/theia/releases/*/config/certs`.
3. Treat the dev CA as compromised: it was published (2026-11-19, runtime bucket);
   nothing may trust `O=Theia Dev` outside a developer's own box.

Follow-up (colony, NOT done here): add a cleanup task to the orchestrate play that
removes `<manifest>/certs/*.key` (and `/opt/theia/releases/*/config/certs`) from
every rig and from the controller's S3 manifest cache.

## Test

Live, with real supervisors in temporary folders (needs AF_TIPC, no root); `ci/run.sh s6` runs it:

```sh
bazel build //platform/supervisor/main:supervisor //platform/runtime/ota/update:theia-update \
    //platform/runtime/ota/update:stand-in
python3 platform/runtime/ota/test/test_theia_update.py bazel-bin/platform/supervisor/main/supervisor \
    bazel-bin/platform/runtime/ota/update/theia-update      # before it PER=…/services/per/main/per: with the shared store;
                                                                # UCM=…/services/ucm/main/ucm UCM_TRY=…/services/com/impl/ucm-try: with UCM
```

By hand on a rig: `mender-update install X.mender`, then `mender-update commit` or `mender-update rollback`.

## Plugins

A plugin whose group is a file in `/usr/lib/theia/tree.d` (the image's) or `/var/lib/theia/tree.d` (installed on the
board) lies outside the release: the supervisor that starts with a new
release, or with the former one on the way back, reads the folder again and starts it. Two things to know:

- The check looks at the release's own programs. A plugin that does not run with the new release does not send the update
  back: look with `theia-tree list`.
- A name or a TIPC address that the new release has itself is taken: the plugin's file is then refused, with the reason in
  the supervisor's log and in `theia-tree list`.

What was in the former release's own `executor.json` and is not in the new one is gone; the update names it (`WARNING: runs with …`).

## Not here yet

An update that brings plugins: `theia-update` lays no file in that folder.

Asking whether the vehicle is parked: neither `theia-update` nor UCM does. `theia-state --is PARKED` answers it for a script on
the board (0: yes; 1: another state; 3: State Management does not answer).
