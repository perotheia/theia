// Erlang-style supervisor spec (data shapes).
//
// Mirrors armanifest/supervisor.py — the YAML format is the
// contract between the Python tooling and this binary.
//
// References:
//   https://erlang.org/documentation/doc-4.9.1/doc/design_principles/sup_princ.html
//   docs/supervision.md

#pragma once

#include <chrono>
#include <csignal>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace supervisor {

enum class RestartStrategy {
    OneForOne,
    OneForAll,
    RestForOne,
    // (OTP's simple_one_for_one is rejected at parse — Theia's static tree has no
    //  dynamic-child set for it; see parse_strategy in spec.cpp.)
};

enum class RestartType {
    Permanent,
    Transient,
    Temporary,
};

// What a group does when its children have used up max_restarts in max_seconds.
enum class OnLimit {
    Escalate,    // the supervisor ends, non-zero; the init system starts it all again
    StopGroup,   // the children of this group are left stopped, everything else runs on
};

// Shutdown is either:
//   - milliseconds (>= 0) — SIGTERM then SIGKILL after timeout
//   - kBrutalKill           — immediate SIGKILL, no SIGTERM
//   - kInfinity             — wait forever after SIGTERM
struct Shutdown {
    enum Kind { kTimeout, kBrutalKill, kInfinity };
    Kind kind{kTimeout};
    int  timeout_ms{5000};

    static Shutdown timeout(int ms)   { return {kTimeout, ms}; }
    static Shutdown brutal_kill()     { return {kBrutalKill, 0}; }
    static Shutdown infinity()        { return {kInfinity, 0}; }
};

// Forward decl so SupervisorNode can hold children of mixed kind.
struct Node;

// Per-art-node metadata for a worker process (#366, #364).
//
// Each `node atomic <Name>` in the FC's .art becomes a runtime thread
// inside the worker process. The executor.yaml `nodes:` block lists
// them; the supervisor uses the list two ways:
//
//   (1) Watchdog: HeartbeatReport.node_name is matched against this
//       list so a missing heartbeat from a specific thread can be
//       attributed to a specific .art node.
//   (2) Snapshot synthesis: a worker with ≥1 reporting=true node
//       gets a synthetic `<worker>_sup [one_for_all]` row inserted
//       into TreeSnapshot between the worker and its parent
//       (#364). The GUI right-clicks node rows under this _sup row
//       to drive ConfigureTrace (#365).
struct NodeInfo {
    std::string name;
    bool        reporting{true};
    std::string tipc_type;      // hex string like "0x80010001"
    std::string tipc_instance;  // decimal string like "0"

    // Per-node CPU affinity + scheduler (from the rig's NodeToCPUMapping,
    // executor.json nodes[]). The supervisor serializes these into the child's
    // THEIA_NODE_CFG env; the hosting process's main.cc applies them to the
    // node's thread (apply_node_affinity). Empty/default = leave node unpinned.
    std::vector<int> cpus;          // affinity set; empty = inherit process
    std::string      sched;         // "other"|"batch"|"idle"|"fifo"|"rr"|"deadline"|""
    int              sched_prio{0}; // rtprio for fifo/rr
};

struct WorkerNode {
    std::string                          name;
    std::vector<std::string>             start_cmd;
    RestartType                          restart{RestartType::Permanent};
    Shutdown                             shutdown{Shutdown::timeout(5000)};

    // The signal the kernel sends the child when the supervisor itself dies and can stop nobody ("supervisor_death").
    // "kill" (default): SIGKILL. "term": SIGTERM, for a child that must let go of a device in order; nothing
    // follows it, so a child that ignores SIGTERM or hangs in its end is LEFT BEHIND, with its addresses, and the
    // next supervisor starts a second copy beside it. Under systemd the unit decides how long the child has:
    // KillMode=mixed sends SIGKILL to all at once when the supervisor is gone, KillMode=control-group waits
    // TimeoutStopSec.
    int                                  death_signal{SIGKILL};

    std::vector<std::string>             modules;
    std::map<std::string, std::string>   env;
    std::string                          working_dir;
    std::vector<NodeInfo>                nodes;  // per-art-node metadata

    // run_on_start (executor.json, default true). When false, the worker is
    // DEFINED in the tree (so the supervisor knows it + a probe/operator can
    // start it later via ctl_start_child) but is NOT started at boot. For
    // HW-dependent FCs that must not auto-touch the environment in a given deploy
    // — e.g. nm on a container/CI rig, where it would reconfigure the host's
    // SSH-bearing interface. Distinct from `held` (a runtime SuspendChild) and
    // from RestartType (post-exit behavior): this gates the BOOT start only.
    bool                                 run_on_start{true};

    // CPU affinity, AUTOSAR-flavoured (ProcessToMachineMapping in §9.4).
    // Mutually exclusive: either shall_run_on or shall_not_run_on, not
    // both. Empty lists mean "no affinity constraint".
    //   shall_run_on:     positive list of core IDs the process may use.
    //   shall_not_run_on: cores the process must avoid; the supervisor
    //                     resolves to a positive mask against the host's
    //                     online CPUs.
    std::vector<int>                     shall_run_on;
    std::vector<int>                     shall_not_run_on;

    // Per-child PROCESS memory cap (bytes). Applied as RLIMIT_AS in the fork
    // before execvp — the whole child process (all its node threads) shares it,
    // since RLIMIT is per-process not per-thread. 0 = no cap. From the rig's
    // Process.mem_limit (manifest), carried in executor.json as mem_limit_bytes.
    uint64_t                             mem_limit_bytes{0};

    // The child's limit of REAL memory (bytes), held by a control group: over it, the kernel ends the
    // child (SIGKILL), the log says so, and its restart type and its group's on_limit apply. 0 = none.
    // Where the supervisor has no group to divide, the child runs without it and the log says why
    // (memory_group.h).
    uint64_t                             memory_max_bytes{0};

    // The user the child runs as, with that user's groups (/etc/group), its HOME, USER and LOGNAME, CAP_SYS_NICE
    // and no_new_privs. Empty: the supervisor's own user. Root is refused, and a file of the tree may name only a
    // user of the base tree's `child_users`. Needs cap_setuid and cap_setgid on the supervisor.
    std::string                          user;

    // RLIMIT_RTPRIO of the child (0..99), so that its own threads may take that real-time priority, as a
    // library such as PipeWire's module-rt asks it. -1: the supervisor's. Over the supervisor's hard limit the
    // child does not start (exit 126, the reason on its stderr).
    int                                  rtprio_limit{-1};

    // CAP_SYS_NICE for the child (real-time policy and affinity of its threads beyond rtprio_limit). Default: true,
    // false for a child with a `user`, which asks for it with "sys_nice": true.
    bool                                 sys_nice{true};

    // Files of NAME=VALUE lines read at each start, after `env` (a later file wins). Root's, and no group or others
    // may write them. "-/path": a file that is not there is left out; else the child does not start without it.
    // In an argument of start_cmd (not the program), $NAME and ${NAME} of a NAME that `env` or these files set is
    // replaced by its value; an argument that is $NAME alone becomes its words (none when it is empty). Any other $
    // stays as written: a shell script in an argument keeps its own variables.
    std::vector<std::string>             env_files;

    // The child's umask (octal in the file, "0077"); -1: the supervisor's.
    int                                  umask{-1};
    // false: RLIMIT_CORE 0, no core file (a tombstone is still written).
    bool                                 core{true};

    // The address families the child may open sockets of ("unix", "inet", "inet6", "netlink", "packet",
    // "bluetooth", "can", "tipc"); any other socket() or socketpair() fails with EAFNOSUPPORT (seccomp, with
    // no_new_privs). Empty: all. What parses what a phone or the internet sends leaves out "tipc" (PLT-COM-01).
    std::vector<std::string>             address_families;

    // Started only when these paths exist, looked for each second; until then it is waiting: not started, no restart
    // spent, not missing at boot. What needs the device certificate or a device says so here. A string or a list.
    std::vector<std::string>             needs_path;

    // Runtime state.
    bool                                 waiting{false};   // for needs_path
    int                                  pid{-1};      // -1 when not running
    std::chrono::steady_clock::time_point last_start{};

    // #429 — per-node status carried on NodeState.flags / ChildState.flags.
    // Bitmask: bit0 CORE_DUMPED (last exit dumped core), bit1 DEGRADED
    // (restart budget nearing exhaustion). Cleared on a clean (re)start.
    // bit2 GIVEN_UP: stopped because its group reached the limit (OnLimit::StopGroup).
    // bit3 OVER_MEMORY: its last end was over memory_max_bytes; kept over the restart, as last_exit_code.
    uint32_t                             flags{0};
    // Cumulative restart count + last observed exit code, for NodeState.
    uint32_t                             restart_count{0};
    int                                  last_exit_code{0};
    // True while stop_worker() is actively terminating this worker. When
    // set, reap() skips on_child_exit() for this PID — the synchronous
    // stop path owns the wait. Mirrors OTP's {restarting, OldPid} sentinel
    // (supervisor.erl line ~525, ~1537), which prevents an in-flight
    // shutdown's SIGCHLD from triggering a spurious restart.
    bool                                 terminating{false};

    // Test-harness HOLD (SuspendChild). When set, the worker is stopped and
    // kept DOWN: reap() skips on_child_exit() (no restart strategy) and the
    // watchdog skips this worker (no missed-heartbeat SIGTERM/escalation), so
    // a probe can take over its TIPC address to mock the node. ResumeChild
    // clears it and restarts. Distinct from `terminating` (a transient
    // in-flight stop); `held` persists until an explicit resume.
    bool                                 held{false};
};

struct SupervisorNode {
    std::string                          name;
    RestartStrategy                      strategy{RestartStrategy::OneForOne};
    int                                  max_restarts{3};
    int                                  max_seconds{5};
    OnLimit                              on_limit{OnLimit::Escalate};
    std::vector<std::unique_ptr<Node>>   children;

    // on_limit StopGroup, and the limit was reached: until one of its children is started.
    bool                                 given_up{false};

    // Sliding-window of restart timestamps (steady_clock) — the OTP restart-
    // INTENSITY check (max_restarts in max_seconds). Decays as entries age out;
    // an INTERNAL supervision signal, NOT the user-facing stat.
    std::vector<std::chrono::steady_clock::time_point> restart_history;

    // Cumulative, monotonic count of child restarts under this supervisor —
    // the user-facing "restarts" stat (matches WorkerNode::restart_count's
    // lifetime semantics, so the GUI/tdb column means the same thing on a
    // supervisor row as on a process row). Bumped alongside a child's
    // restart_count; never decays. (Distinct from restart_history, which is
    // the windowed intensity check.)
    uint32_t                             restart_count{0};

    // Back-pointer; not owning. nullptr at root.
    SupervisorNode* parent{nullptr};

    // Root only: the users that a file of the tree may give a child (WorkerNode::user), beside the group's own: the
    // user called like the group, or GROUP.SOMETHING (a group's name has no '.'). The image decides it. When it names
    // any, every child of a file must have a user: none runs as the supervisor's own. A file of the installed folder
    // has only its group's own users, and always one.
    std::vector<std::string> child_users;

    // on_limit StopGroup: start the group again this many seconds after it gave up, with a full budget, and so on
    // without an end (what systemd's Restart=always with RestartSec did). 0: it stays given up until somebody starts it.
    int retry_after_s{0};
    std::chrono::steady_clock::time_point given_up_at{};

    // Project extension (root-only): where to look for tombstones when
    // a child dies from a fatal signal. Leaf supervisors inherit by
    // walking up to the root. Empty == no tombstone surfacing.
    std::string tombstone_dir;
};

// Tagged-union: a tree node is either a worker (leaf) or a supervisor
// (internal). Using unique_ptr<Node> + variant-like tag because we need
// stable addresses when handing pointers around the runtime.
struct Node {
    enum Kind { kWorker, kSupervisor };
    Kind                                 kind;
    WorkerNode                           worker;
    SupervisorNode                       sup;

    static std::unique_ptr<Node> make_worker(WorkerNode w) {
        auto n = std::unique_ptr<Node>(new Node);
        n->kind = kWorker;
        n->worker = std::move(w);
        return n;
    }
    static std::unique_ptr<Node> make_supervisor(SupervisorNode s) {
        auto n = std::unique_ptr<Node>(new Node);
        n->kind = kSupervisor;
        n->sup = std::move(s);
        return n;
    }

    bool is_worker()      const { return kind == kWorker; }
    bool is_supervisor()  const { return kind == kSupervisor; }
};

// JSON loader. Throws std::runtime_error on malformed input. *machine_out (when
// non-null) receives the root's optional "machine" name (the board this manifest
// is for); "" if absent.
std::unique_ptr<Node> load_manifest(const std::string& path,
                                    std::string* machine_out = nullptr);

// One group on its own: a file of the tree's folder (fragments.h). on_limit is 'stop_group'
// when it is not written; `version` is required. Throws as load_manifest does.
// AF_* of a name that `address_families` knows; 0: none.
int address_family(const std::string& name);

std::unique_ptr<Node> load_group(const std::string& text, std::string* version_out);

// String <-> enum helpers (used by both loader and logging).
RestartStrategy parse_strategy(const std::string& s);
RestartType     parse_restart_type(const std::string& s);
const char*     to_string(RestartStrategy s);

}  // namespace supervisor
