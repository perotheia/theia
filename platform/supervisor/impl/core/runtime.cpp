// Supervisor ENGINE — fork/exec children, observe exits, apply OTP-style
// restart strategy. Transport-free: it owns the supervision state + the
// select() loop; the gen-fc FC shell (SupervisorWorker + SupervisorCtl)
// wraps it. Mirrors supervisor/runtime.py.
//
// No protobuf in this translation unit, and NO transport. Outbound
// events/health/topo-pairs AND the per-node trace/log config push all leave via
// the EmitSink callbacks (on_event/on_health/on_edge/on_node_state/
// on_config_push), wired by the FC shell to SupervisorCtl's `events` broadcast
// senders and (for config push) to the SupervisorWorker runnable's runtime
// TheiaMsgHeader cast. The nanopb<->engine translation for inbound control ops
// lives in SupervisorCtl_handlers.cc. The engine resolves a child's TIPC
// (type,instance) + hand-encodes the proto3 payload, but never opens a socket
// itself (the old hand-rolled GwHdrWire send_gw_cast_to_tipc_name is gone).

#include "runtime.h"

#include "ExitCode.hh" // platform/runtime — kExitAddressTaken
#include "Logger.hh"   // platform/runtime — process_logger()
#include "MachineInstance.hh"   // machine_instance_offset()

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/utsname.h>
#include <dirent.h>
#include <fstream>
#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <sched.h>
#include <grp.h>            // setgroups, getgrouplist: a child's own user
#include <pwd.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <cctype>
#include <cstddef>
#include <map>
#include <set>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>      // PR_CAP_AMBIENT_RAISE — pass CAP_SYS_NICE to children
#include <sys/syscall.h>    // SYS_capget / SYS_capset (raw, no libcap dep)
#include <linux/capability.h>  // CAP_SYS_NICE + cap header/data structs
// TIPC per-socket queue depths come from `ss --tipc -e` (popen) — the kernel's
// TIPC sock_diag returns TIPC-specific netlink attrs that ss already parses
// (incl. the fs inode that matches /proc/<pid>/fd).
#include <sys/resource.h>   // setrlimit(RLIMIT_AS) — per-process memory cap
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>

namespace supervisor {

namespace {
// Whether the supervisor holds `cap` in its effective set (raw capget, as below: no libcap).
bool holds_cap(int cap) {
    struct __user_cap_header_struct hdr{_LINUX_CAPABILITY_VERSION_3, 0};
    struct __user_cap_data_struct data[_LINUX_CAPABILITY_U32S_3] = {};
    if (syscall(SYS_capget, &hdr, data) != 0) return false;
    return (data[CAP_TO_INDEX(cap)].effective & CAP_TO_MASK(cap)) != 0;
}
}  // namespace

namespace {

// The first of these paths that is not there; empty: all are.
std::string absent(const std::vector<std::string>& paths) {
    for (const auto& p : paths) if (::access(p.c_str(), F_OK) != 0) return p;
    return {};
}

// The NAME=VALUE lines of a child's env_files, over `env`. False with the reason: the child does not start.
bool read_env_files(const WorkerNode& w, const std::set<uid_t>& owners, std::map<std::string, std::string>& env,
                    std::string& why) {
    for (std::string path : w.env_files) {
        const bool optional = !path.empty() && path[0] == '-';
        if (optional) path.erase(0, 1);
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            if (optional && errno == ENOENT) continue;
            why = "env file " + path + ": " + std::strerror(errno);
            return false;
        }
        struct stat st;
        const bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && owners.count(st.st_uid) && !(st.st_mode & 022);
        std::string text;
        char buf[4096];
        for (ssize_t n; ok && (n = ::read(fd, buf, sizeof buf)) > 0 && text.size() < 65536;) text.append(buf, static_cast<size_t>(n));
        ::close(fd);
        if (!ok) {
            why = "env file " + path + " is not root's alone";
            return false;
        }
        std::istringstream lines(text);
        for (std::string line; std::getline(lines, line);) {
            const size_t a = line.find_first_not_of(" \t");
            if (a == std::string::npos || line[a] == '#' || line[a] == ';') continue;
            const size_t eq = line.find('=', a);
            std::string key = line.substr(a, eq == std::string::npos ? std::string::npos : eq - a);
            while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
            const bool name = !key.empty() && !std::isdigit(static_cast<unsigned char>(key[0])) &&
                std::all_of(key.begin(), key.end(), [](unsigned char c) { return std::isalnum(c) || c == '_'; });
            if (eq == std::string::npos || !name) {
                why = "env file " + path + ": not NAME=VALUE: " + line.substr(0, 60);
                return false;
            }
            std::string value = line.substr(eq + 1);
            const size_t v = value.find_first_not_of(" \t");
            value = v == std::string::npos ? "" : value.substr(v);
            while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r')) value.pop_back();
            if (value.size() >= 2 && (value[0] == '"' || value[0] == '\'') && value.back() == value[0])
                value = value.substr(1, value.size() - 2);
            env[key] = value;
        }
    }
    return true;
}

// One argument of start_cmd: $NAME and ${NAME} of a NAME the child's env or env_files set. An argument that is
// $NAME alone is split at white space (no word when it is empty); ${NAME} is text. Any other $ stays as written,
// so a shell script in an argument keeps its own variables.
std::vector<std::string> expand(const std::string& arg, const std::map<std::string, std::string>& env) {
    const auto is_name = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    if (arg.size() > 1 && arg[0] == '$' && std::all_of(arg.begin() + 1, arg.end(), is_name)) {
        const auto it = env.find(arg.substr(1));
        if (it == env.end()) return {arg};
        std::vector<std::string> words;
        std::istringstream in(it->second);
        for (std::string word; in >> word;) words.push_back(word);
        return words;
    }
    std::string out;
    for (size_t i = 0; i < arg.size(); ++i) {
        if (arg[i] == '$' && i + 1 < arg.size()) {
            const bool braced = arg[i + 1] == '{';
            size_t from = i + (braced ? 2 : 1), end = from;
            while (end < arg.size() && is_name(arg[end])) ++end;
            const bool closed = !braced || (end < arg.size() && arg[end] == '}');
            const auto it = end > from && closed ? env.find(arg.substr(from, end - from)) : env.end();
            if (it != env.end()) {
                out += it->second;
                i = braced ? end : end - 1;
                continue;
            }
        }
        out += arg[i];
    }
    return {out};
}

#if defined(__x86_64__)
constexpr uint32_t AUDIT_ARCH_NATIVE = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
constexpr uint32_t AUDIT_ARCH_NATIVE = AUDIT_ARCH_AARCH64;
#elif defined(__arm__)
constexpr uint32_t AUDIT_ARCH_NATIVE = AUDIT_ARCH_ARM;
#endif

// socket() and socketpair() of the families allowed, others EAFNOSUPPORT. Needs no_new_privs.
bool restrict_families(const std::vector<std::string>& names) {
    std::vector<sock_filter> f;
    f.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)));
    f.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_NATIVE, 1, 0));
    f.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS));
    f.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)));
    f.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_socket, 1, 0));
    f.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_socketpair, 0, static_cast<uint8_t>(names.size() + 2)));
    f.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0])));
    for (size_t i = 0; i < names.size(); ++i)
        f.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(address_family(names[i])),
                             static_cast<uint8_t>(names.size() - i), 0));
    f.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EAFNOSUPPORT & SECCOMP_RET_DATA)));
    f.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
    sock_fprog prog{static_cast<unsigned short>(f.size()), f.data()};
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0, 0) == 0;
}

}  // namespace

namespace {

// The engine routes ALL its lines through the node logger SupervisorWorker
// injects via set_logger() (a ContextLogger tagged [#supervisor_worker]) — set
// before run(), so it's live for every log_* call. Until set (or in a unit
// harness), it falls back to the process logger. File-local so the free helpers
// below keep their bare-name call sites; Supervisor::set_logger points it here.
::theia::runtime::Logger* g_engine_logger = nullptr;

::theia::runtime::Logger& engine_log() {
    return g_engine_logger ? *g_engine_logger
                           : ::theia::runtime::process_logger();
}

void log_debug(const std::string& m) { engine_log().debug(m); }
void log_info(const std::string& m)  { engine_log().info(m); }
void log_warn(const std::string& m)  { engine_log().warn(m); }
void log_err (const std::string& m)  { engine_log().error(m); }

std::string slurp(const std::string& path) {
    std::ifstream f(path);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

std::string join(const std::vector<std::string>& xs, char sep = ' ') {
    std::string out;
    for (size_t i = 0; i < xs.size(); ++i) {
        if (i) out += sep;
        out += xs[i];
    }
    return out;
}

bool path_is_absolute(const std::string& p) {
    return !p.empty() && p[0] == '/';
}

// Walk up from `sup` to find the nearest non-empty tombstone_dir.
std::string find_tombstone_dir(const supervisor::SupervisorNode* sup) {
    for (auto* n = sup; n != nullptr; n = n->parent) {
        if (!n->tombstone_dir.empty()) return n->tombstone_dir;
    }
    return {};
}

uint64_t epoch_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(
        system_clock::now().time_since_epoch()).count();
}

// Locate the most recent tombstone matching <dir>/tombstone-<name>-<prefix>*.
// `prefix` is "<name>-<pid>-" for an exact-pid match (the crash-time surfacing)
// or "<name>-" to find the newest tombstone for a child across ANY pid (the
// GUI fetch, where the child has since restarted with a new pid). Newest mtime
// wins. Returns "" if no match.
std::string locate_tombstone_prefixed(const std::string& dir,
                                      const std::string& prefix_body) {
    DIR* d = opendir(dir.c_str());
    if (!d) return {};
    std::string prefix = "tombstone-" + prefix_body;
    std::string best;
    time_t best_mt = 0;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        std::string fn = e->d_name;
        if (fn.compare(0, prefix.size(), prefix) != 0) continue;
        std::string full = dir + "/" + fn;
        struct stat st;
        if (stat(full.c_str(), &st) == 0 && st.st_mtime >= best_mt) {
            best = std::move(full);
            best_mt = st.st_mtime;
        }
    }
    closedir(d);
    return best;
}

// Crash-time surfacing: exact <name>-<pid> match.
std::string locate_tombstone(const std::string& dir,
                             const std::string& name,
                             pid_t pid) {
    return locate_tombstone_prefixed(dir, name + "-" + std::to_string(pid) + "-");
}

}  // namespace

namespace {
// Validate the root tree BEFORE the init list dereferences it for the Registry.
// Throws on a null / non-supervisor root (same contract as the old body check).
const Node& require_supervisor_root(const std::unique_ptr<Node>& root) {
    if (!root || !root->is_supervisor()) {
        throw std::runtime_error("root must be a supervisor");
    }
    return *root;
}
}  // namespace

// Point the file-local engine logger at the node logger the worker injected.
void Supervisor::set_logger(::theia::runtime::Logger* lg) noexcept {
    g_engine_logger = lg;
}

Supervisor::Supervisor(std::unique_ptr<Node> root,
                        std::string install_dirs,
                        std::string machine_name)
    // require_supervisor_root() runs first (its arg `root` is evaluated before
    // the move into root_node_), validating + yielding the tree the Registry is
    // built from. Member-init order is declaration order: root_node_, then
    // registry_ — both see the same valid tree.
    : root_node_((require_supervisor_root(root), std::move(root))),
      registry_(*root_node_) {
    // Split the colon-separated install_dirs into the search list.
    {
        std::string::size_type start = 0, end;
        while ((end = install_dirs.find(':', start)) != std::string::npos) {
            if (end > start) install_dirs_.push_back(install_dirs.substr(start, end - start));
            start = end + 1;
        }
        if (start < install_dirs.size()) install_dirs_.push_back(install_dirs.substr(start));
    }
    root_ = &root_node_->sup;

    start_time_      = std::chrono::steady_clock::now();
    last_heartbeat_  = start_time_;
    last_snapshot_   = start_time_;

    // machine_name identifies THIS board (from executor.json's root "machine").
    // Reported in GetSystemInfo so com labels per-machine telemetry by the real
    // name. Fall back to the hostname when the manifest doesn't carry one
    // (hand-written / legacy executor.json).
    if (machine_name.empty()) {
        const char* h = std::getenv("HOSTNAME");
        if (h && *h) {
            machine_name = h;
        } else {
            char buf[256] = {};
            machine_name = (gethostname(buf, sizeof(buf) - 1) == 0)
                               ? std::string(buf) : std::string("unknown");
        }
    }
    machine_name_ = std::move(machine_name);

    // Block SIGCHLD only and read it via signalfd — child reaping is the
    // engine's concern. SIGTERM/SIGINT are NOT ours: the generic gen-fc main.cc
    // owns process termination (std::signal → stop nodes → exit), the same as
    // every FC. (Previously this also blocked SIGTERM/SIGINT, stealing them from
    // main's handler → the process hung on SIGTERM.) pthread_sigmask, NOT
    // sigprocmask: this runs on the worker thread (GenRunnable::do_start) of a
    // multithreaded process, where sigprocmask is undefined behavior.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    if (int e = pthread_sigmask(SIG_BLOCK, &mask, nullptr); e != 0) {
        throw std::runtime_error(std::string("pthread_sigmask: ") + std::strerror(e));
    }
    signal_fd_ = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (signal_fd_ < 0) {
        throw std::runtime_error(std::string("signalfd: ") + std::strerror(errno));
    }

    // Command-queue wake. The control node (TipcMux thread) enqueue()/call()s a
    // typed ExecCommand + writes this fd; the select() loop adds it to its
    // fd_set and drains/dispatches the queued commands on the loop thread.
    // EFD_NONBLOCK so the loop's drain never blocks; the counter semantics
    // collapse N pending writes into one readable event (we drain the whole
    // queue regardless of the counter value).
    cmd_eventfd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (cmd_eventfd_ < 0) {
        throw std::runtime_error(std::string("eventfd: ") + std::strerror(errno));
    }
}

Supervisor::~Supervisor() {
    if (signal_fd_ >= 0) close(signal_fd_);
    if (cmd_eventfd_ >= 0) close(cmd_eventfd_);
}

// Safe from any thread / the FC shell's do_stop(). Set the flag AND wake the
// select() loop (via the command eventfd) so shutdown is observed promptly.
void Supervisor::request_shutdown() {
    shutdown_requested_.store(true);
    if (cmd_eventfd_ >= 0) {
        uint64_t one = 1;
        ssize_t n = ::write(cmd_eventfd_, &one, sizeof(one));
        (void)n;
    }
}

// ---------------------------------------------------------------------------
// Control-surface impls — LOOP-THREAD ONLY. Invoked exclusively by dispatch()
// (drain_commands) on the select-loop thread, which is the single writer of the
// tree + config tables. No lock: the actor queue (cmd_mutex_) already serialized
// ingress; once a command runs here it owns the state uncontended.
// ---------------------------------------------------------------------------

uint32_t Supervisor::ctl_start_child(const ExecCommand& c) {
    uint32_t status = 0;
    do_start_child(c, status);
    return status;
}

void Supervisor::set_tree(TreeFolder folder, std::string manifest_path) {
    tree_folder_   = std::move(folder);
    manifest_path_ = std::move(manifest_path);
    manifest_text_ = slurp(manifest_path_);
    base_children_ = root_->children.size();
}

void Supervisor::forget_group(SupervisorNode& group) {
    std::vector<pid_t> pids;
    for (const WorkerNode* w : all_workers(group)) if (w->pid > 0) pids.push_back(w->pid);
    shutdown_subtree(group);
    for (const pid_t p : pids) { pg_reap_pid(p); heartbeats_.erase(p); }
    for (const WorkerNode* w : all_workers(group)) memory_groups_.remove(w->name);
}

uint32_t Supervisor::ctl_reload(std::vector<FragmentRow>& rows, std::string& message) {
    if (tree_folder_.path.empty()) { message = "this supervisor reads no folder"; return 4; }
    if (const std::string now = slurp(manifest_path_); now != manifest_text_) {
        message = manifest_path_ + " has changed: the supervisor takes it at its restart";
        log_warn("reload refused: " + message);
        return 4;
    }
    // The files are judged against the base tree alone.
    auto& all = root_->children;
    std::vector<std::unique_ptr<Node>> had;
    for (size_t i = base_children_; i < all.size(); ++i) had.push_back(std::move(all[i]));
    all.resize(base_children_);
    std::vector<Fragment> files;
    try {
        files = read_fragments(tree_folder_, *root_node_);
    } catch (const std::exception& e) {
        for (auto& n : had) all.push_back(std::move(n));
        message = e.what();
        log_err("the tree's folder: " + message);
        return 4;
    }

    std::vector<Laid> laid;
    std::vector<std::unique_ptr<Node>> next;
    std::vector<SupervisorNode*> fresh;
    std::vector<FragmentRow> now;
    for (Fragment& f : files) {
        FragmentRow r{f.file, f.group, f.version, f.why, FragmentRow::kTaken};
        size_t old = 0;
        while (old < laid_.size() && laid_[old].file != f.file) ++old;
        const bool ran = old < laid_.size();
        if (!f.taken()) {
            r.result = FragmentRow::kRefused;
            log_err("the tree's file " + f.file + " is REFUSED: " + f.why +
                    (ran ? " — its group is stopped" : ""));
        } else if (ran && laid_[old].text == f.text) {
            next.push_back(std::move(had[old]));
        } else {
            r.result = ran ? FragmentRow::kChanged : FragmentRow::kStarted;
            f.tree->sup.parent = root_;
            next.push_back(std::move(f.tree));
            fresh.push_back(&next.back()->sup);
        }
        now.push_back(r);
        if (f.taken()) laid.push_back({f.file, std::move(f.text)});
    }
    // First everything that goes, so that a name or an address may pass from one file to another.
    for (size_t i = 0; i < had.size(); ++i) {
        if (!had[i]) continue;
        log_info("group " + had[i]->sup.name + " (" + laid_[i].file + ") is stopped");
        forget_group(had[i]->sup);
        const bool there = std::any_of(files.begin(), files.end(),
                                       [&](const Fragment& f) { return f.file == laid_[i].file; });
        if (!there) rows.push_back({laid_[i].file, had[i]->sup.name, "", "", FragmentRow::kRemoved});
    }
    for (auto& n : next) all.push_back(std::move(n));
    laid_ = std::move(laid);
    registry_.rebuild(*root_node_);
    for (SupervisorNode* g : fresh) {
        log_info("group " + g->name + " comes from the tree's folder");
        start_subtree(*g);
    }
    rows.insert(rows.end(), now.begin(), now.end());
    for (FragmentRow& r : now)
        if (r.result != FragmentRow::kRefused) r.result = FragmentRow::kTaken;
    fragment_rows_ = std::move(now);
    if (!had.empty() || !fresh.empty()) emit_snapshot();
    return 0;
}
uint32_t Supervisor::ctl_restart_child(const std::string& name) {
    return do_restart_child(name);
}
uint32_t Supervisor::ctl_terminate_child(const std::string& name) {
    return do_terminate_child(name);
}
uint32_t Supervisor::ctl_suspend_child(const std::string& name) {
    return do_suspend_child(name);
}
uint32_t Supervisor::ctl_resume_child(const std::string& name) {
    return do_resume_child(name);
}

bool Supervisor::ctl_configure_trace(const std::string& target_node,
                                     bool enabled, uint32_t kind) {
    // Validate the target resolves to a real reporting node BEFORE storing, so a
    // typo'd / non-reporting name fails the control reply instead of silently
    // "succeeding". The Registry gives the same answer on any thread. STORE ONLY — SupervisorCtl does the cast.
    if (!registry_.resolve(target_node).ok) {
        return false;
    }
    apply_trace_config(target_node, kind, enabled);
    return true;
}

bool Supervisor::ctl_configure_log_level(const std::string& target_node,
                                         uint32_t level) {
    if (!registry_.resolve(target_node).ok) {
        return false;
    }
    apply_log_level(target_node, level);
    return true;
}

std::vector<TraceConfigRow> Supervisor::ctl_get_trace_config() {
    std::vector<TraceConfigRow> out;
    for (const auto& outer : trace_configs_) {
        for (const auto& kv : outer.second) {
            if (!kv.second) continue;   // only enabled kinds
            TraceConfigRow r;
            r.target_node = outer.first;
            r.kind        = kv.first;   // inner key = TraceKind ordinal (#403)
            out.push_back(std::move(r));
        }
    }
    return out;
}

std::vector<LogLevelRow> Supervisor::ctl_get_log_level() {
    // Every reporting node, effective level = boot ⊕ override. Boot is the
    // worker's THEIA_LOG_LEVEL spawn env (the name the FC's main.cc parsed);
    // override is log_levels_[name] (set by a ConfigureLogLevel push, which
    // keys by the node OR worker name). One row per reporting node.
    std::vector<LogLevelRow> out;
    for (WorkerNode* w : all_workers(*root_)) {
        // Boot ordinal: parse the worker's env (default Info when unset).
        auto it = w->env.find("THEIA_LOG_LEVEL");
        const uint32_t boot = static_cast<uint32_t>(
            ::theia::runtime::parse_log_level(
                it != w->env.end() ? it->second : "info"));
        for (const NodeInfo& ni : w->nodes) {
            if (!ni.reporting) continue;
            LogLevelRow r;
            r.target_node = ni.name;
            r.boot_level  = boot;
            // Override keyed by the node name OR the worker name.
            uint32_t eff = boot;
            bool overridden = false;
            for (const std::string& key : {ni.name, w->name}) {
                auto o = log_levels_.find(key);
                if (o != log_levels_.end() && o->second != kNoLevel) {
                    eff = o->second; overridden = true; break;
                }
            }
            r.level       = eff;
            r.is_override = overridden;
            out.push_back(std::move(r));
        }
    }
    return out;
}

std::vector<LoggerEntryRow> Supervisor::ctl_get_logger_policy(
        std::string& machine_sink) {
    // The machine-level policy: the un-expanded THEIA_LOGGER_POLICY this
    // supervisor inherited (run-supervisor.sh exports it from execution.json).
    // build_supervisor_tree's fallback matches the default here.
    if (const char* p = std::getenv("THEIA_LOGGER_POLICY"); p && *p) {
        machine_sink = p;
    } else {
        machine_sink = "file:/tmp/theia";
    }

    // One EXACT sink per supervised worker, parsed from its THEIA_LOGGER spawn
    // env (the value build_supervisor_tree authored — already node-expanded, so
    // "file:<dir>/<node>.log"). MakeLogger($THEIA_LOGGER, kNodeName) at the
    // child's boot parses the same string; we mirror its scheme split here so
    // the hose gets path/tag without re-deriving from the machine policy.
    std::vector<LoggerEntryRow> out;
    for (WorkerNode* w : all_workers(*root_)) {
        LoggerEntryRow r;
        r.node = w->name;
        auto it = w->env.find("THEIA_LOGGER");
        // No per-worker THEIA_LOGGER → it inherits the machine policy. Expand
        // file:<dir> to <dir>/<node>.log so the entry is still exact.
        std::string spec = (it != w->env.end() && !it->second.empty())
                               ? it->second
                               : machine_sink;
        // Scheme split: "file:<path>" | "syslog" | "stdio" | "null".
        if (spec.rfind("file:", 0) == 0) {
            r.sink = "file";
            // PATH alone names the file; its limit (";max=16M;keep=4") goes with it as it was said: the EXACT sink.
            const auto limit = std::min(spec.find(';'), spec.size());
            std::string path = spec.substr(5, limit - 5);
            // A bare directory (no ".log" leaf) expands per-node, matching
            // _logger_for_process in the manifest pipeline.
            if (path.size() < 4 || path.compare(path.size() - 4, 4, ".log") != 0) {
                if (!path.empty() && path.back() != '/') path += '/';
                path += w->name + ".log";
            }
            r.path = path + spec.substr(limit);
        } else if (spec == "syslog" || spec.rfind("syslog:", 0) == 0) {
            // SyslogLogger uses kNodeName (the per-NODE name) as the journald
            // ident, and a process hosts SEVERAL nodes — so emit ONE syslog
            // entry per node (tag = node name), not one per worker. journald
            // indexes on SYSLOG_IDENTIFIER, so the hose's `journalctl -t <tag>`
            // must use the node-level ident. (file: mode stays per-process: one
            // file per worker.) Fall back to a single worker-tagged entry if the
            // worker exposes no node metadata.
            if (!w->nodes.empty()) {
                for (const NodeInfo& ni : w->nodes) {
                    LoggerEntryRow nr;
                    nr.node = ni.name;
                    nr.sink = "syslog";
                    nr.tag  = ni.name;   // = kNodeName = journald ident
                    out.push_back(std::move(nr));
                }
                continue;   // r (the per-worker row) is superseded by per-node
            }
            r.sink = "syslog";
            r.tag  = w->name;
        } else if (spec == "stdio") {
            r.sink = "stdio";
        } else if (spec == "null") {
            r.sink = "null";
        } else {
            // Unknown scheme: surface it verbatim so the hose can log + skip.
            r.sink = spec;
        }
        out.push_back(std::move(r));
    }
    return out;
}

void Supervisor::ctl_get_tombstone(const std::string& child_name,
                                   ExecReply& rep) {
    rep.tomb_found = false;
    WorkerNode* w = find_worker_by_name(child_name);
    if (!w) return;
    SupervisorNode* sup = supervisor_of(*w);
    const std::string dir = find_tombstone_dir(sup);
    if (dir.empty()) return;
    // The child may have restarted since it cored, so its current pid won't
    // match the tombstone's. Find the newest tombstone for this NAME (any pid).
    const std::string path = locate_tombstone_prefixed(dir, child_name + "-");
    if (path.empty()) return;

    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return;
    const auto total = static_cast<uint64_t>(in.tellg());
    in.seekg(0);
    // Cap UNDER the ~48KB TIPC gen_server reply limit; the .art reply's
    // `content` is a 40KB nanopb char[]. A longer tombstone is truncated; the
    // path + truncated flag let the operator read the rest at the source.
    constexpr size_t kCap = 40 * 1024;
    const size_t take = std::min<size_t>(total, kCap);
    std::string buf(take, '\0');
    in.read(&buf[0], static_cast<std::streamsize>(take));

    rep.tomb_found     = true;
    rep.tomb_path      = path;
    rep.tomb_total     = total;
    rep.tomb_content   = std::move(buf);
    rep.tomb_truncated = (total > take);
}

std::vector<TreeRow> Supervisor::ctl_get_tree() {
    // Nobody may have watched for a while: the first answer is of now, too. A
    // tree of several pages, or several askers, are one sample.
    asked_ = std::chrono::steady_clock::now();
    if (asked_ - last_detail_ >= std::chrono::seconds(1)) sample_procs(true);
    // Same topological walk as emit_tree_stream, collected into a flat list.
    // Synthesize the <worker>_sup bracket row for reporting workers (#364) so
    // the rebuilt tree matches the firehose hierarchy.
    std::vector<TreeRow> out;
    std::function<void(const SupervisorNode&, const std::string&)> walk =
        [&](const SupervisorNode& sup, const std::string& parent) {
            TreeRow s;
            s.name          = sup.name;
            s.parent_name   = parent;
            s.kind          = 1;   // supervisor
            s.pid           = -1;
            s.state         = 2;   // running
            s.restart_count = sup.restart_count;  // cumulative, not the window
            s.strategy      = to_string(sup.strategy);
            if (sup.given_up) { s.state = 0; s.flags = 4u; }
            out.push_back(std::move(s));

            for (const auto& c : sup.children) {
                if (c->is_worker()) {
                    std::string worker_parent = sup.name;
                    bool has_reporting = false;
                    for (const auto& ni : c->worker.nodes) {
                        if (ni.reporting) { has_reporting = true; break; }
                    }
                    if (has_reporting) {
                        TreeRow synth;
                        synth.name        = c->worker.name + "_sup";
                        synth.parent_name = sup.name;
                        synth.kind        = 1;
                        synth.pid         = -1;
                        synth.state       = 2;
                        synth.strategy    = "one_for_all";
                        // The synthetic bracket wraps ONE worker — its
                        // "restarts" is that worker's cumulative count, so the
                        // wrapper row doesn't show a misleading 0.
                        synth.restart_count = c->worker.restart_count;
                        out.push_back(std::move(synth));
                        worker_parent = c->worker.name + "_sup";
                    }
                    const WorkerNode& w = c->worker;
                    TreeRow r;
                    r.name           = w.name;
                    r.parent_name    = worker_parent;
                    r.kind           = 0;  // worker
                    r.pid            = w.pid;
                    r.state          = (w.pid > 0) ? 2u : 0u;
                    if (w.terminating) r.state = 3u;
                    r.restart_count  = w.restart_count;
                    r.last_exit_code = w.last_exit_code;
                    r.flags          = w.flags;
                    for (size_t i = 0; i < w.start_cmd.size(); ++i) {
                        if (i) r.start_cmd += ' ';
                        r.start_cmd += w.start_cmd[i];
                    }
                    // Resource metrics — same source cast_node_state() uses, so
                    // GetTree (tdb ps / GUI poll) carries the live cpu/mem/uptime
                    // instead of zeros. uptime = now - last_start; cpu/mem/threads
                    // from the per-tick /proc sample (sample_[pid]).
                    if (w.pid > 0) {
                        r.uptime_ms = static_cast<uint64_t>(
                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now()
                                - w.last_start).count());
                        auto sit = sample_.find(w.pid);
                        if (sit != sample_.end()) {
                            const auto& ps = sit->second;
                            r.cpu_pct   = ps.cpu_pct;
                            r.rss_kb    = ps.rss_kb;
                            r.vsz_kb    = ps.vsz_kb;
                            r.shared_kb = ps.shared_kb;
                            r.data_kb   = ps.data_kb;
                            r.threads   = ps.threads;
                            for (const auto& te : ps.threads_detail) {
                                TreeThreadRow tt;
                                tt.tid               = te.second.tid;
                                tt.comm              = te.second.comm;
                                tt.cpu_pct           = te.second.cpu_pct;
                                tt.sched_policy      = te.second.sched_policy;
                                tt.sched_priority    = te.second.sched_priority;
                                tt.nice              = te.second.nice;
                                tt.cpu_affinity_mask = te.second.cpu_affinity_mask;
                                tt.last_cpu          = te.second.last_cpu;
                                r.threads_detail.push_back(std::move(tt));
                            }
                            r.sockets = ps.sockets;   // full detail (off wire)
                            // Per-node TIPC traffic summary (rides the wire).
                            for (const auto& sk : ps.sockets) {
                                r.tipc_rx += sk.rx_queue;
                                r.tipc_tx += sk.tx_queue;
                            }
                        }
                    }
                    out.push_back(std::move(r));

                    // One leaf row per artheia node hosted in this worker
                    // (SmDaemon/SmGate, CounterNode/DriverNode/TickerNode, ...).
                    // kind=2 = node; share the worker's pid (all nodes run as
                    // threads in the one process). Carry the node's TIPC addr in
                    // start_cmd (the generic detail field the renderer shows as a
                    // trailing tag) so `tdb ps` surfaces where each node binds —
                    // the same address the supervisor pushes trace config to.
                    for (const auto& ni : w.nodes) {
                        TreeRow n;
                        n.name        = ni.name;
                        n.parent_name = w.name;
                        n.kind        = 2;  // node
                        n.pid         = w.pid;
                        n.state       = (w.pid > 0) ? 2u : 0u;
                        if (w.terminating) n.state = 3u;
                        n.flags       = ni.reporting ? 0u : 0x100u;  // non-reporting bit
                        if (!ni.tipc_type.empty()) {
                            n.start_cmd = "tipc=" + ni.tipc_type;
                            if (!ni.tipc_instance.empty() &&
                                ni.tipc_instance != "0") {
                                n.start_cmd += ":" + ni.tipc_instance;
                            }
                        }
                        out.push_back(std::move(n));
                    }
                } else {
                    walk(c->sup, sup.name);
                }
            }
        };
    walk(*root_, "");
    return out;
}

SystemInfoData Supervisor::ctl_get_system_info() {
    SystemInfoData info;
    do_get_system_info(info);
    return info;
}

// HeartbeatReport ingress — ported from the old on_inbound_frame kTagHeartbeat
// path. Updates the watchdog table + fires the saved trace/log re-push on the
// first beat after a gap (#361).
void Supervisor::ctl_on_heartbeat(const std::string& node_name, pid_t pid,
                                  uint64_t seq, uint64_t pg_drops,
                                  uint32_t busy_ms, uint32_t busy_limit_ms) {
    auto now = std::chrono::steady_clock::now();
    auto& s = heartbeats_[pid];
    s.last_seen = now;
    s.last_seq  = seq;
    // A node's dropped pg messages (runtime PgDrops.hh): never silent. Each RISE is
    // one warning here (the node's own log names the type, once per type); the total
    // rides NodeState.pg_drops.
    auto& had = s.node_drops[node_name];     // a process's nodes may each count their own
    if (pg_drops > had)
        engine_log().warn("pg: node " + node_name + " (pid " +
                          std::to_string(static_cast<int>(pid)) + ") dropped " +
                          std::to_string(pg_drops - had) + " pg message(s), " +
                          std::to_string(pg_drops) + " in all: see its log");
    had = pg_drops;
    s.pg_drops = std::max(s.pg_drops, pg_drops);
    // The process beats, but one of its nodes has been in the same handler for long.
    constexpr uint32_t kBusyWarnMs = 3000;
    if (busy_limit_ms ? busy_ms > busy_limit_ms : busy_ms >= kBusyWarnMs) {
        const std::string what = "watchdog: node " + node_name + " (pid " +
            std::to_string(static_cast<int>(pid)) + ") has been in one handler for " +
            std::to_string(busy_ms) + " ms";
        if (busy_limit_ms == 0) {
            if (s.busy_warned.insert(node_name).second)
                engine_log().warn(what + "; it has no handler_limit_ms, so it is left running");
        } else if (watchdog_kill_.count(pid) == 0) {
            for (auto* w : all_workers(*root_)) {
                if (w->pid != pid || w->terminating) continue;
                const std::string msg =
                    what + ", its limit is " + std::to_string(busy_limit_ms) + "; SIGTERMing";
                log_warn(msg);
                emit_event(/*kind=*/8, w, supervisor_of(*w), 0, "", msg);
                watchdog_stop(*w);
                break;
            }
        }
    }
    engine_log().debug("heartbeat node=" + node_name + " pid=" +
                       std::to_string(static_cast<int>(pid)) + " seq=" +
                       std::to_string(seq));

    auto it = last_heartbeat_by_child_.find(node_name);
    bool fire_push = (it == last_heartbeat_by_child_.end()) ||
                     (now - it->second > std::chrono::seconds(5));
    last_heartbeat_by_child_[node_name] = now;
    if (node_name == kSmGateNode) sm_gate_beat_pid_ = pid;
    if (fire_push) {
        push_trace_config_to_child(node_name);
        push_log_level_to_child(node_name);
    }
}

// ---------------------------------------------------------------------------
// Process groups (pg) — TIPC name-sequence multicast, supervisor-allocated.
//
// The supervisor is the pg NAMESPACE AUTHORITY: it allocates a group's TIPC TYPE
// (0x8003 space, once per group NAME = the wire message-type name) + a UNIQUE
// INSTANCE per member, reusing freed instances. A member binds {group_type,
// instance}; a broadcaster sends to {group_type, 0..~0} (kernel multicast). NO
// PID identity — the instance is the group-domain id; pid is bookkeeping for the
// watchdog reap only. NO membership push / per-member loop: the kernel fans out.
// ---------------------------------------------------------------------------

// PgJoin/Resolve: allocate (or look up) the group's type; for join, allocate a
// unique instance + record the holding pid (so the watchdog can free it). For
// resolve-only (join=false) just return the type with instance 0.
void Supervisor::ctl_pg_join(const std::string& node, pid_t pid,
                             const std::string& group_name, bool join,
                             uint32_t member_type, uint32_t member_instance,
                             uint32_t& out_status, uint32_t& out_type,
                             uint32_t& out_instance) {
    PgGroup& g = pg_groups_[group_name];
    if (g.group_type == 0) {                     // first use of this group name
        g.group_type = pg_next_type_++;          // allocate a fresh 0x8003 type
    }
    out_type = g.group_type;
    out_instance = 0;
    out_status = 0;
    if (!join) return;                           // resolve-only (a pure sender)

    // A node that is a member already keeps its place: a join asked twice (its answer came late, or the client took
    // one supervisor for another) is one member, not two. Its delivery address is the new one.
    for (auto& [at, m] : g.members)
        if (m.pid == pid && m.node == node) {
            m.tipc_type     = member_type     ? member_type     : g.group_type;
            m.tipc_instance = member_instance ? member_instance : at;
            out_instance = at;
            heartbeats_[pid].last_seen = std::chrono::steady_clock::now();
            engine_log().debug("pg join node=" + node + " group=" + group_name + ": a member already, at " +
                               std::to_string(at));
            pg_push_to_watchers_(group_name);
            return;
        }
    // Allocate an instance: reuse a freed one, else bump next_instance.
    uint32_t inst;
    if (!g.free_instances.empty()) {
        inst = g.free_instances.back();
        g.free_instances.pop_back();
    } else {
        inst = g.next_instance++;
    }
    // Record the member's DELIVERY address (where producers cast). A member that
    // binds its allocated {group_type, instance} passes that here; if it passes 0
    // (didn't bind a distinct recv addr), fall back to {group_type, instance}.
    PgMemberRec rec;
    rec.pid           = pid;
    rec.node          = node;
    rec.tipc_type     = member_type     ? member_type     : g.group_type;
    rec.tipc_instance = member_instance ? member_instance : inst;
    g.members[inst]   = rec;
    out_instance = inst;
    // Arm the watchdog for this member (tree-independent: a sidecar like tdb is
    // monitored too). Its keepalive heartbeats keep it alive; a miss frees the
    // instance via pg_reap_pid.
    heartbeats_[pid].last_seen = std::chrono::steady_clock::now();
    engine_log().debug("pg join node=" + node + " group=" + group_name +
                       " type=" + std::to_string(g.group_type) +
                       " instance=" + std::to_string(inst));
    pg_push_to_watchers_(group_name);            // OTP {pg_join} notification
}

void Supervisor::ctl_pg_leave(const std::string& group_name, uint32_t /*group_type*/,
                              uint32_t instance, uint32_t& out_status) {
    out_status = 0;
    auto it = pg_groups_.find(group_name);
    if (it == pg_groups_.end()) return;
    PgGroup& g = it->second;
    if (g.members.erase(instance) > 0) {
        g.free_instances.push_back(instance);    // reuse the freed instance
        pg_push_to_watchers_(group_name);        // OTP {pg_leave} notification
    }
}

// OTP pg:monitor — register (or drop) a watcher for `group_name` and return the
// current member list. On watch=true the supervisor will cast a fresh
// PgMembership to {watcher_type, watcher_instance} on every later change.
void Supervisor::ctl_pg_watch(const std::string& group_name,
                              uint32_t watcher_type, uint32_t watcher_instance,
                              bool watch, uint32_t& out_status,
                              uint32_t& out_group_type,
                              std::vector<std::pair<uint32_t,uint32_t>>& out_members) {
    PgGroup& g = pg_groups_[group_name];
    if (g.group_type == 0) g.group_type = pg_next_type_++;   // allocate if new
    out_group_type = g.group_type;
    out_status = 0;
    if (watch) {
        g.watchers.insert({watcher_type, watcher_instance});
        engine_log().debug("pg watch group=" + group_name +
                           " watcher=0x" + std::to_string(watcher_type) +
                           ":" + std::to_string(watcher_instance));
    } else {
        g.watchers.erase({watcher_type, watcher_instance});
    }
    out_members = pg_member_list_(g);
}

std::vector<std::pair<uint32_t,uint32_t>>
Supervisor::pg_member_list_(const PgGroup& g) const {
    std::vector<std::pair<uint32_t,uint32_t>> out;
    out.reserve(g.members.size());
    for (const auto& [inst, rec] : g.members)
        out.emplace_back(rec.tipc_type, rec.tipc_instance);
    return out;
}

void Supervisor::pg_push_to_watchers_(const std::string& group_name) {
    auto it = pg_groups_.find(group_name);
    if (it == pg_groups_.end() || !emit_.push_pg_membership) return;
    PgGroup& g = it->second;
    if (g.watchers.empty()) return;
    auto members = pg_member_list_(g);
    for (auto w = g.watchers.begin(); w != g.watchers.end();) {
        if (emit_.push_pg_membership(w->first, w->second, group_name, g.group_type, members)) {
            ++w;
        } else {
            engine_log().debug("pg watcher of " + group_name + " is gone: " + std::to_string(w->first) +
                               ":" + std::to_string(w->second));
            w = g.watchers.erase(w);
        }
    }
}

// Free EVERY group instance held by a dead pid (watchdog SIGTERM path + SIGCHLD
// reap). The heartbeat IS the liveness signal: a crashed/killed member's instances
// return to the free-list at once. Surviving watchers get a fresh PgMembership (the {pg_leave}).
void Supervisor::pg_reap_pid(pid_t pid) {
    for (auto& [name, g] : pg_groups_) {
        bool changed = false;
        for (auto mit = g.members.begin(); mit != g.members.end(); ) {
            if (mit->second.pid == pid) {
                g.free_instances.push_back(mit->first);
                mit = g.members.erase(mit);
                changed = true;
            } else {
                ++mit;
            }
        }
        if (changed) pg_push_to_watchers_(name); // notify survivors
    }
}

// SendTimeoutReport ingress — ported from the old on_inbound_frame
// kTagSendTimeout path. Surfaced as a kind=7 supervision event.
void Supervisor::ctl_on_send_timeout(const std::string& caller,
                                     const std::string& callee,
                                     const std::string& iface,
                                     const std::string& method,
                                     uint32_t budget_ms, uint32_t observed_ms) {
    std::ostringstream detail;
    detail << caller << " → " << callee << " " << iface << "." << method
           << " budget=" << budget_ms << "ms observed=" << observed_ms << "ms";
    emit_event(/*kind=*/7, /*worker=*/nullptr, /*sup=*/nullptr,
               /*exit_code=*/0, /*tombstone=*/"", detail.str());
}

// ---------------------------------------------------------------------------
// Tree traversal helpers
// ---------------------------------------------------------------------------

std::vector<WorkerNode*> Supervisor::all_workers(SupervisorNode& sup) {
    std::vector<WorkerNode*> out;
    for (const auto& c : sup.children) {
        if (c->is_worker()) {
            out.push_back(&c->worker);
        } else {
            auto sub = all_workers(c->sup);
            out.insert(out.end(), sub.begin(), sub.end());
        }
    }
    return out;
}

SupervisorNode* Supervisor::supervisor_of(WorkerNode& w) {
    // BFS from the root.
    std::vector<SupervisorNode*> stack{root_};
    while (!stack.empty()) {
        SupervisorNode* sup = stack.back();
        stack.pop_back();
        for (const auto& c : sup->children) {
            if (c->is_worker()) {
                if (&c->worker == &w) return sup;
            } else {
                stack.push_back(&c->sup);
            }
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// fork/exec primitives
// ---------------------------------------------------------------------------

void Supervisor::start_worker(WorkerNode& w) {
    // Resolve relative argv[0] against root_dir.
    std::vector<std::string> argv = w.start_cmd;
    if (argv.empty()) {
        log_err("worker " + w.name + " has empty start_cmd");
        return;
    }
    if (const std::string missing = absent(w.needs_path); !missing.empty()) {
        if (!w.waiting) log_info("child " + w.name + " waits for " + missing);
        w.waiting = true;
        return;
    }
    w.waiting = false;
    if (!path_is_absolute(argv[0])) {
        // Search install_dirs in order — first existing file wins. This lets the
        // caller express a priority list (e.g. framework bins before app bins, or
        // multiple install paths for a local dev rig alongside /opt/theia).
        bool resolved = false;
        for (const auto& dir : install_dirs_) {
            const std::string candidate = dir + "/" + argv[0];
            struct stat st;
            if (::stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                argv[0] = candidate;
                resolved = true;
                break;
            }
        }
        if (!resolved && !install_dirs_.empty()) {
            // No match found — fall back to the first dir so the exec failure
            // below surfaces a meaningful "no such file" error for the operator.
            argv[0] = install_dirs_[0] + "/" + argv[0];
        }
    }

    // --tipc=<node>=<type>:<inst>|... — the per-NODE TIPC address the child binds,
    // appended to its argv (ARG-only: the binary is the SAME on every machine; the
    // address comes from the arg, not a compiled constant). The supervisor knows
    // each node's type/instance from executor.json (w.nodes); the INSTANCE is
    // shifted by this machine's index (a STABLE type + per-MACHINE instance, so the
    // same binary on machine N binds type:declared+N). The supervisor's own machine
    // index is THEIA_MACHINE_INSTANCE (set per machine by `theia start`); 0 on a
    // single-machine deploy → the child binds exactly executor.json's instance.
    // Only Theia FC binaries take --tipc; a child with no TIPC-addressed nodes
    // (e.g. a pure third-party binary) is skipped (its w.nodes is empty).
    if (!w.nodes.empty()) {
        const unsigned machine_idx = ::theia::runtime::machine_instance_offset();
        std::string tipc;
        for (const auto& ni : w.nodes) {
            if (ni.tipc_type.empty()) continue;   // address-less node, skip
            unsigned inst = 0;
            if (!ni.tipc_instance.empty())
                inst = static_cast<unsigned>(
                    std::strtoul(ni.tipc_instance.c_str(), nullptr, 10));
            inst += machine_idx;
            if (!tipc.empty()) tipc += '|';
            tipc += ni.name;
            tipc += '=';
            tipc += ni.tipc_type;        // hex string "0x...." passed through
            tipc += ':';
            tipc += std::to_string(inst);
        }
        if (!tipc.empty()) argv.push_back("--tipc=" + tipc);
    }

    // Its environment files, and the arguments expanded from its environment (not the program, nor --tipc).
    std::map<std::string, std::string> extra;
    if (!w.env_files.empty() || std::any_of(w.start_cmd.begin() + 1, w.start_cmd.end(),
                                            [](const std::string& a) { return a.find('$') != std::string::npos; })) {
        std::map<std::string, std::string> all = w.env;
        std::string why;
        if (!read_env_files(w, tree_folder_.owners, extra, why)) {
            log_err("child " + w.name + " is not started: " + why);
            return;
        }
        for (const auto& kv : extra) all[kv.first] = kv.second;
        std::vector<std::string> out{argv[0]};
        for (size_t i = 1; i < argv.size(); ++i) {
            if (i >= w.start_cmd.size()) { out.push_back(argv[i]); continue; }
            for (auto& word : expand(argv[i], all)) out.push_back(std::move(word));
        }
        argv = std::move(out);
    }

    std::ostringstream msg;
    msg << "starting child " << w.name << ": " << join(argv);
    log_info(msg.str());

    // Resolve the tombstone dir BEFORE fork (no allocation in the child). The
    // child's main.cc installs the libtombstone fatal-signal handler pointed at
    // THEIA_TOMBSTONE_DIR, so a crash writes tombstone-<name>-<pid>-* there —
    // which GetTombstone later serves. Empty when no ancestor sets one.
    const std::string tombstone_dir = find_tombstone_dir(supervisor_of(w));

    // Captured BEFORE fork so the child can detect a parent that died in the
    // fork→prctl window (see PR_SET_PDEATHSIG below). This is the supervisor's
    // own pid at fork time.
    const pid_t parent_pid = ::getpid();

    // The limit of real memory: a group of its own, made before the fork, entered by the child.
    int group = -1;
    if (w.memory_max_bytes > 0) {
        std::vector<pid_t> running;
        for (const WorkerNode* c : all_workers(*root_)) if (c->pid > 0) running.push_back(c->pid);
        std::string why;
        group = memory_groups_.open(w.name, w.memory_max_bytes, running, why);
        if (group < 0)
            log_err("child " + w.name + " runs WITHOUT its memory_max_bytes: " + why);
    }

    // A child's own user, read before the fork: the lookups allocate and take locks.
    struct Who { uid_t uid; gid_t gid; std::vector<gid_t> groups; std::string home; };
    std::optional<Who> who;
    if (!w.user.empty()) {
        struct passwd pw, *found = nullptr;
        std::vector<char> buf(16384);
        Who u{};
        std::string why;
        if (::getpwnam_r(w.user.c_str(), &pw, buf.data(), buf.size(), &found) != 0 || !found)
            why = "there is no user '" + w.user + "'";
        else if (found->pw_uid == 0 || found->pw_gid == 0)
            why = "user '" + w.user + "' is root's";
        // A child of another user takes SIGTERM and SIGKILL only from a sender with CAP_KILL: without it
        // the supervisor could start the child and never stop it, and a group's restart would wait for ever.
        else if (found->pw_uid != ::geteuid() && !holds_cap(CAP_KILL))
            why = "the supervisor could not stop a child of user '" + w.user + "': it has no cap_kill";
        else {
            u.uid = found->pw_uid;
            u.gid = found->pw_gid;
            u.home = found->pw_dir ? found->pw_dir : "/";
            int n = 64;
            u.groups.resize(static_cast<size_t>(n));
            if (::getgrouplist(w.user.c_str(), u.gid, u.groups.data(), &n) < 0) {
                u.groups.resize(static_cast<size_t>(n));
                ::getgrouplist(w.user.c_str(), u.gid, u.groups.data(), &n);
            }
            u.groups.resize(static_cast<size_t>(n));
        }
        if (!why.empty()) {
            log_err("child " + w.name + " is not started: " + why);
            if (group >= 0) ::close(group);
            return;
        }
        who = std::move(u);
    }

    pid_t pid = fork();
    if (pid < 0) {
        log_err("fork failed: " + std::string(std::strerror(errno)));
        if (group >= 0) ::close(group);
        return;
    }
    if (pid == 0) {
        // Child: unblock all signals, lead our own process group.
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, nullptr);
        setsid();

        // Parent-death signal: if the supervisor dies — including a hard
        // SIGKILL where shutdown_subtree() never runs — the kernel SIGKILLs
        // this child immediately (or sends SIGTERM, spec.h death_signal), so
        // it can't orphan to PPID 1 (still bound to its TIPC names). setsid() above gives us our own process group but
        // does NOT tie our lifetime to the parent; PDEATHSIG does.
        //
        // Two caveats handled here:
        //  - PDEATHSIG is cleared across execvp's credential change ONLY if the
        //    exec changes the dumpable/uid state; a plain execvp of a same-user
        //    binary keeps it, so setting it pre-exec is sufficient. Not so for a
        //    program with file capabilities, set-uid or set-gid: the kernel
        //    clears it in the exec. THEIA_SUPERVISOR_PID below lets the child's
        //    runtime set it again (set_node_tipc_arg(), Go: NewProcess()).
        //  - Race: if the supervisor already died between fork() and this line,
        //    the signal we just armed would never fire. Re-check getppid() — if
        //    we've already been reparented (ppid != the supervisor's pid, i.e.
        //    1 or a subreaper), exit now rather than run orphaned.
        prctl(PR_SET_PDEATHSIG, w.death_signal, 0, 0, 0);
        if (::getppid() != parent_pid) _exit(128);

        // Working dir.
        const std::string cwd = w.working_dir.empty()
            ? (install_dirs_.empty() ? std::string(".") : install_dirs_[0])
            : w.working_dir;
        if (chdir(cwd.c_str()) < 0) {
            std::fprintf(stderr, "chdir(%s): %s\n", cwd.c_str(), std::strerror(errno));
            _exit(127);
        }

        // env: extend the inherited environment.
        for (const auto& kv : w.env) {
            setenv(kv.first.c_str(), kv.second.c_str(), 1);
        }
        for (const auto& kv : extra) setenv(kv.first.c_str(), kv.second.c_str(), 1);
        if (w.umask >= 0) ::umask(static_cast<mode_t>(w.umask));
        if (!w.core) {
            struct rlimit none{0, 0};
            setrlimit(RLIMIT_CORE, &none);
        }
        // THEIA_PROCESS_NAME — the child's PROCESS identity (executor.json worker
        // name, e.g. "app"/"p1"). serialize-manifest stages static params PER
        // PROCESS (config/<process>.json — one composition binary can run as
        // several processes with different params), so init_config() in the child
        // keys the config FILE on this, not on its compiled package leaf (which
        // can't know the deploy-time process name). Set AFTER w.env so a manifest
        // can't accidentally shadow the authoritative identity.
        setenv("THEIA_PROCESS_NAME", w.name.c_str(), 1);
        setenv("THEIA_SUPERVISOR_PID", std::to_string(parent_pid).c_str(), 1);
        setenv("THEIA_SUPERVISOR_DEATH", w.death_signal == SIGTERM ? "term" : "kill", 1);
        // Tombstone output dir for the child's libtombstone handler.
        if (!tombstone_dir.empty())
            setenv("THEIA_TOMBSTONE_DIR", tombstone_dir.c_str(), 1);

        // THEIA_NODE_CFG — per-node CPU affinity + scheduler for the hosting
        // process's main.cc to apply to each node thread (apply_node_affinity).
        // Built from this worker's NodeInfo (rig NodeToCPUMapping). Encoding:
        //   <node>=cpu:<c>,<c>;sched:<policy>[:<prio>]  | <node2>=...
        // Only nodes that actually carry cfg are emitted; absent THEIA_NODE_CFG
        // means "nothing to pin" (the common case).
        {
            std::string cfg;
            for (const auto& ni : w.nodes) {
                if (ni.cpus.empty() && ni.sched.empty()) continue;
                if (!cfg.empty()) cfg += '|';
                cfg += ni.name;
                cfg += '=';
                bool first_field = true;
                if (!ni.cpus.empty()) {
                    cfg += "cpu:";
                    for (size_t i = 0; i < ni.cpus.size(); ++i) {
                        if (i) cfg += ',';
                        cfg += std::to_string(ni.cpus[i]);
                    }
                    first_field = false;
                }
                if (!ni.sched.empty()) {
                    if (!first_field) cfg += ';';
                    cfg += "sched:";
                    cfg += ni.sched;
                    if (ni.sched == "fifo" || ni.sched == "rr") {
                        cfg += ':';
                        cfg += std::to_string(ni.sched_prio);
                    }
                }
            }
            if (!cfg.empty()) setenv("THEIA_NODE_CFG", cfg.c_str(), 1);
        }

        // CPU affinity. AUTOSAR ProcessToMachineMapping flavour:
        //   shall_run_on:     positive list — only these cores.
        //   shall_not_run_on: negative list — every online core MINUS these.
        // Mutual exclusion enforced at load time. Empty == no constraint.
        if (!w.shall_run_on.empty() || !w.shall_not_run_on.empty()) {
            cpu_set_t mask;
            CPU_ZERO(&mask);
            if (!w.shall_run_on.empty()) {
                for (int c : w.shall_run_on) {
                    if (c >= 0 && c < CPU_SETSIZE) CPU_SET(c, &mask);
                }
            } else {
                // Online CPU count via sysconf — coarse but adequate.
                long n = sysconf(_SC_NPROCESSORS_ONLN);
                if (n <= 0) n = CPU_SETSIZE;
                for (long c = 0; c < n && c < CPU_SETSIZE; ++c) CPU_SET(c, &mask);
                for (int c : w.shall_not_run_on) {
                    if (c >= 0 && c < CPU_SETSIZE) CPU_CLR(c, &mask);
                }
            }
            if (sched_setaffinity(0, sizeof(mask), &mask) < 0) {
                std::fprintf(stderr, "sched_setaffinity: %s\n", std::strerror(errno));
                // Soft-fail: continue with whatever affinity we have.
            }
        }

        if (group >= 0 && ::write(group, "0", 1) != 1)
            std::fprintf(stderr, "memory_max_bytes not in force, cgroup.procs: %s\n", std::strerror(errno));

        // Per-process memory cap (RLIMIT_AS). RLIMIT is per-PROCESS, so this
        // bounds the whole child (all its node threads' address space). Applied
        // in the child, pre-exec — execvp keeps the rlimit. 0 = no cap. Soft-
        // fail: a too-low cap would just fail the child's own allocations, not
        // the supervisor.
        if (w.mem_limit_bytes > 0) {
            struct rlimit rl;
            rl.rlim_cur = static_cast<rlim_t>(w.mem_limit_bytes);
            rl.rlim_max = static_cast<rlim_t>(w.mem_limit_bytes);
            if (setrlimit(RLIMIT_AS, &rl) < 0) {
                std::fprintf(stderr, "setrlimit(RLIMIT_AS, %llu): %s\n",
                             static_cast<unsigned long long>(w.mem_limit_bytes),
                             std::strerror(errno));
            }
        }

        // The limit of real-time priority the child's own threads may take (RLIMIT_RTPRIO).
        if (w.rtprio_limit >= 0) {
            struct rlimit rl;
            rl.rlim_cur = rl.rlim_max = static_cast<rlim_t>(w.rtprio_limit);
            if (setrlimit(RLIMIT_RTPRIO, &rl) < 0) {
                std::fprintf(stderr, "rtprio_limit %d: %s (the supervisor's own limit is lower)\n",
                             w.rtprio_limit, std::strerror(errno));
                _exit(126);
            }
        }

        // Its own user and groups. Capabilities stay over the change (KEEPCAPS when the supervisor is root),
        // so that CAP_SYS_NICE is raised below as for every child; the others are not inherited by the exec.
        // A child that has them already (a test as its own user) changes nothing.
        bool same = false;
        if (who && ::geteuid() == who->uid && ::getegid() == who->gid) {
            gid_t now[256];
            const int n = ::getgroups(256, now);
            same = n >= 0 && static_cast<size_t>(n) == who->groups.size() &&
                   std::is_permutation(now, now + n, who->groups.begin());
        }
        if (who && !same) {
            prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0);
            if (::setgroups(who->groups.size(), who->groups.data()) < 0 ||
                ::setresgid(who->gid, who->gid, who->gid) < 0 || ::setresuid(who->uid, who->uid, who->uid) < 0) {
                std::fprintf(stderr, "user %s: %s (the supervisor needs cap_setuid,cap_setgid)\n",
                             w.user.c_str(), std::strerror(errno));
                _exit(126);
            }
            // A change of user clears the parent-death signal.
            prctl(PR_SET_PDEATHSIG, w.death_signal, 0, 0, 0);
            if (::getppid() != parent_pid) _exit(128);
        }
        if (who) {
            for (const char* k : {"HOME", "USER", "LOGNAME"}) {
                if (w.env.count(k)) continue;
                setenv(k, std::strcmp(k, "HOME") == 0 ? who->home.c_str() : w.user.c_str(), 1);
            }
        }

        // Propagate CAP_SYS_NICE to the child so its main.cc can set realtime
        // scheduling (SCHED_FIFO/RR) on the node threads. A capability is NOT
        // inherited across execvp by default. Two steps:
        //   (1) add it to this (forked child) process's INHERITABLE set —
        //       PR_CAP_AMBIENT_RAISE requires the cap in BOTH Permitted AND
        //       Inheritable, but `setcap +eip` populates the file's inheritable,
        //       not the running process's, so we set it explicitly via capset;
        //   (2) raise it into the AMBIENT set so the exec'd child gets it
        //       Effective.
        // All a silent no-op when the supervisor lacks CAP_SYS_NICE in Permitted
        // (no `setcap cap_sys_nice+eip` on the supervisor binary) — rt-sched then
        // soft-fails in the child (affinity still works). The gateway's
        // cap_net_raw is granted on the GATEWAY binary directly, not here.
        if (w.sys_nice) {
            // capget the current header+data, OR in CAP_SYS_NICE inheritable.
            __user_cap_header_struct hdr{};
            hdr.version = _LINUX_CAPABILITY_VERSION_3;
            hdr.pid = 0;  // self
            __user_cap_data_struct data[2]{};
            if (syscall(SYS_capget, &hdr, data) == 0) {
                const int idx = CAP_TO_INDEX(CAP_SYS_NICE);
                const uint32_t bit = CAP_TO_MASK(CAP_SYS_NICE);
                data[idx].inheritable |= bit;   // need Inh for the ambient raise
                syscall(SYS_capset, &hdr, data);  // best-effort
            }
#if defined(PR_CAP_AMBIENT) && defined(PR_CAP_AMBIENT_RAISE)
            prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_SYS_NICE, 0, 0);
#endif
        }
        // A child of its own user gains nothing more by what it executes; nor one whose sockets are restricted.
        if (who || !w.address_families.empty()) prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
        if (!w.address_families.empty() && !restrict_families(w.address_families)) {
            std::fprintf(stderr, "address_families: seccomp: %s\n", std::strerror(errno));
            _exit(126);
        }

        // exec argv.
        std::vector<char*> c_argv;
        for (auto& a : argv) c_argv.push_back(const_cast<char*>(a.c_str()));
        c_argv.push_back(nullptr);

        execvp(c_argv[0], c_argv.data());
        std::fprintf(stderr, "execvp(%s): %s\n", c_argv[0], std::strerror(errno));
        _exit(127);
    }

    // Parent.
    if (group >= 0) ::close(group);
    w.pid = pid;
    w.last_start = std::chrono::steady_clock::now();
    // #429 — the freshly-(re)started instance hasn't cored; clear CORE_DUMPED.
    // DEGRADED stays sticky (restart thrashing is about the budget window, not
    // this single instance) until the window ages out.
    w.flags &= ~1u;  // clear NodeFlag CORE_DUMPED (bit0)
    if (w.flags & 4u) {     // GIVEN_UP: whoever starts it again gives it a full budget
        w.flags &= ~6u;
        for (SupervisorNode* g = supervisor_of(w); g; g = g->parent) {
            g->restart_history.clear();
            g->given_up = false;
            if (g->on_limit == OnLimit::StopGroup) break;
        }
    }
    emit_event(/*kind=child_started*/0, &w, supervisor_of(w),
               /*exit_code=*/0, std::string{}, std::string{});
    emit_snapshot();

    // Config survives the (re)start: if this child has stored trace
    // config or a stored log level, arm a deferred re-push. The child
    // needs a grace window to bind its config-service TIPC socket before
    // a cast can land (same 500ms the SM startup handshake uses). This is
    // the crash-investigation re-apply for FCs that don't beat — the
    // heartbeat-after-gap path (#361) only covers reporting nodes.
    // Both are stored under the name they were given for: the process's or a node's.
    const auto arm = [this](const std::string& name) {
        if (trace_configs_.count(name) || log_levels_.count(name))
            config_repush_due_[name] =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    };
    arm(w.name);
    for (const auto& ni : w.nodes) arm(ni.name);
}

void Supervisor::start_subtree(SupervisorNode& sup) {
    for (const auto& c : sup.children) {
        if (c->is_worker()) {
            // run_on_start=false: defined in the tree but NOT booted here (a
            // HW-dependent FC opted out for this deploy — e.g. nm on a container
            // rig). The watchdog skips a never-started worker (pid<0); a probe or
            // operator can bring it up later via ctl_start_child. See spec.h.
            if (!c->worker.run_on_start) {
                log_info("child '" + c->worker.name +
                         "' run_on_start=false — defined, not started at boot");
                continue;
            }
            start_worker(c->worker);
        } else {
            start_subtree(c->sup);
        }
    }
}

// Phase 1: SIGTERM (or SIGKILL for brutal_kill) the worker's process group and
// mark it terminating — DO NOT WAIT. setsid() in the child means pid == pgid, so
// killpg(pid) hits exactly the child + its own descendants, never the supervisor.
void Supervisor::signal_worker(WorkerNode& w) {
    if (w.pid <= 0) return;
    log_info("stopping " + w.name + " (pid=" + std::to_string(w.pid) + ")");
    // Mark terminating BEFORE the signal so reap() in the main loop doesn't
    // apply a restart strategy when this child's SIGCHLD arrives — the stop is
    // owned by the synchronous shutdown path.
    w.terminating = true;
    if (::killpg(w.pid, w.shutdown.kind == Shutdown::kBrutalKill ? SIGKILL : SIGTERM) != 0)
        log_err("cannot signal " + w.name + " (pid=" + std::to_string(w.pid) + "): " + std::strerror(errno));
}

// Phase 2: wait for the (already-signaled) worker to exit, up to `deadline`;
// SIGKILL the straggler. kInfinity ignores the deadline (waits forever).
void Supervisor::reap_worker(WorkerNode& w,
                             std::chrono::steady_clock::time_point deadline) {
    if (w.pid <= 0) return;
    int status = 0;
    if (w.shutdown.kind == Shutdown::kInfinity) {
        while (waitpid(w.pid, &status, 0) < 0 && errno == EINTR) {}
    } else {
        bool reaped = false;
        // Look before checking the clock: in a group stop one slow child uses up
        // the shared deadline, and the others have long exited by then.
        for (;;) {
            pid_t r = waitpid(w.pid, &status, WNOHANG);
            if (r == w.pid) { reaped = true; break; }
            if (r < 0 && errno != ECHILD && errno != EINTR) break;
            if (std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (!reaped) {
            log_warn("SIGTERM timed out for " + w.name + ", SIGKILLing");
            if (::killpg(w.pid, SIGKILL) != 0) {
                // Never wait for what cannot be ended: the supervisor would answer nobody. The process is
                // left as it is, and its end is reaped as any unknown child's.
                log_err("cannot SIGKILL " + w.name + " (pid=" + std::to_string(w.pid) + "): " +
                        std::strerror(errno) + "; it is left running and no longer waited for");
            } else {
                while (waitpid(w.pid, &status, 0) < 0 && errno == EINTR) {}
            }
        }
    }
    w.pid = -1;
    w.terminating = false;
}

// Stop a single worker (signal → reap) — its own timeout window. Kept for the
// one-off callers (ctl_terminate_child); group stops use stop_workers().
void Supervisor::stop_worker(WorkerNode& w) {
    if (w.pid <= 0) return;
    signal_worker(w);
    const int ms = (w.shutdown.kind == Shutdown::kBrutalKill) ? 2000
                                                              : w.shutdown.timeout_ms;
    reap_worker(w, std::chrono::steady_clock::now()
                       + std::chrono::milliseconds(ms));
}

// Two-phase GROUP stop: SIGTERM all `workers` first (concurrent grace), then reap
// them against ONE shared deadline = max child timeout. So 6 children with a 5s
// grace take ~5s total, not 6×5s. `workers` is already in stop order (dependents
// first) — the signal pass honours it; the children then shut down in parallel.
void Supervisor::stop_workers(const std::vector<WorkerNode*>& workers) {
    int max_ms = 0;
    for (WorkerNode* w : workers) {
        if (!w || w->pid <= 0) continue;
        signal_worker(*w);
        const int ms = (w->shutdown.kind == Shutdown::kBrutalKill) ? 2000
                       : (w->shutdown.kind == Shutdown::kInfinity) ? 0
                       : w->shutdown.timeout_ms;
        if (ms > max_ms) max_ms = ms;
    }
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(max_ms);
    for (WorkerNode* w : workers)
        if (w) reap_worker(*w, deadline);
}

void Supervisor::shutdown_subtree(SupervisorNode& sup) {
    // Flatten to the workers in stop order (depth-first, reverse declared order so
    // dependents go down before what they depend on), then batch-stop: all get
    // SIGTERM, then all are reaped against one deadline.
    std::vector<WorkerNode*> ordered;
    std::function<void(SupervisorNode&)> collect = [&](SupervisorNode& s) {
        for (auto it = s.children.rbegin(); it != s.children.rend(); ++it) {
            if ((*it)->is_worker()) ordered.push_back(&(*it)->worker);
            else                    collect((*it)->sup);
        }
    };
    collect(sup);
    stop_workers(ordered);
}

// ---------------------------------------------------------------------------
// Restart policy
// ---------------------------------------------------------------------------

void Supervisor::on_child_exit(WorkerNode& w, int return_code, pid_t old_pid) {
    // pg: a dead child leaves ALL its groups at once (the heartbeat is the
    // liveness signal). Re-pushes the shrunk membership to each group's watchers.
    pg_reap_pid(old_pid);

    SupervisorNode* sup = supervisor_of(w);
    if (!sup) {
        log_warn("exit from unknown child " + w.name);
        return;
    }

    const bool abnormal = (return_code != 0);
    {
        std::ostringstream msg;
        msg << "child " << w.name << " exited (code=" << return_code << ", "
            << (abnormal ? "abnormal" : "normal") << ") — sup=" << sup->name
            << " strategy=" << to_string(sup->strategy);
        log_info(msg.str());
    }
    if (return_code == 127) {
        // Conventional execvp-failed code from our fork() path; the child
        // wrote a diagnostic to stderr before _exit(127). Surface it so
        // a missing binary doesn't look like a generic crash.
        log_err("child " + w.name + " failed to exec (code 127) — "
                "check start_cmd and PATH");
    }
    if (return_code == ::theia::runtime::kExitAddressTaken) {
        // It is a second process at an address that is served; the next one would find the
        // same, until the restart limit takes the whole stack down. Its exit code stays in
        // the tree; StartChild or RestartChild brings it up again. Nobody else is touched,
        // whatever the strategy.
        log_err("child " + w.name + " NOT restarted: its TIPC address is served by another "
                "process (exit code 78)");
        cast_node_state(w);
        return;
    }
    // Tombstone surfacing: when the child died from a fatal signal
    // (rc < 0 in our convention), look for a tombstone file written by
    // libtombstone in the configured directory and log its path.
    if (return_code < 0) {
        std::string dir = find_tombstone_dir(sup);
        if (!dir.empty()) {
            std::string ts = locate_tombstone(dir, w.name, old_pid);
            if (!ts.empty()) {
                log_err("tombstone for " + w.name + " (pid=" +
                        std::to_string(old_pid) + "): " + ts);
                // Tree-wide cumulative for the HealthBeacon (GUI "tombstones").
                total_tombstones_++;
            }
        }
    }

    if (w.restart == RestartType::Temporary)             return;
    if (w.restart == RestartType::Transient && !abnormal) return;

    // #429 — record this restart in the sliding intensity window and check the
    // budget FIRST. If exceeded, the node is torn down (escalation), NOT
    // restarted — so we must NOT count it as a restart (the lifetime counter
    // tracks successful respawns, not the fatal final exit).
    if (!record_and_check_restart(*sup)) {
        // The group itself, or the nearest one around it, that takes the loss alone.
        for (SupervisorNode* g = sup; g; g = g->parent) {
            if (g->on_limit != OnLimit::StopGroup) continue;
            give_up(*g, *sup, w);
            return;
        }
        std::ostringstream msg;
        msg << "supervisor " << sup->name << " exceeded restart intensity ("
            << sup->max_restarts << " in " << sup->max_seconds
            << "s) — escalating";
        log_err(msg.str());
        escalated_ = true;
        w.flags |= 2u;          // NodeFlag DEGRADED (bit1)
        cast_node_state(w);     // last gasp before escalation tears down
        shutdown_requested_.store(true);
        return;
    }
    // A respawn WILL happen: count it (worker + the supervisor's cumulative
    // stat stay in lockstep — see bump_restart_count_).
    bump_restart_count_(w, *sup);
    // Nearing exhaustion: history is at the budget ceiling.
    if (static_cast<int>(sup->restart_history.size()) >= sup->max_restarts) {
        w.flags |= 2u;          // DEGRADED
    }

    switch (sup->strategy) {
        case RestartStrategy::OneForOne:
            start_worker(w);
            break;
        case RestartStrategy::OneForAll:
            restart_all(*sup);
            break;
        case RestartStrategy::RestForOne:
            restart_rest(*sup, w);
            break;
    }
}

void Supervisor::retry_and_wake(SupervisorNode& sup) {
    const auto now = std::chrono::steady_clock::now();
    if (sup.given_up && sup.retry_after_s > 0 && now - sup.given_up_at >= std::chrono::seconds(sup.retry_after_s)) {
        log_info("group " + sup.name + " gave up " + std::to_string(sup.retry_after_s) + " s ago: started again");
        start_subtree(sup);
        return;
    }
    for (auto& c : sup.children) {
        if (c->is_supervisor()) { retry_and_wake(c->sup); continue; }
        WorkerNode& w = c->worker;
        if (w.waiting && w.pid <= 0 && !w.held && !sup.given_up && absent(w.needs_path).empty()) {
            log_info("child " + w.name + ": what it needs is there");
            start_worker(w);
        }
    }
}

void Supervisor::give_up(SupervisorNode& group, const SupervisorNode& at_limit, WorkerNode& last) {
    std::vector<WorkerNode*> stopped{&last};
    for (WorkerNode* w : all_workers(group))
        if (w->pid > 0) stopped.push_back(w);
    log_err("supervisor " + at_limit.name + " exceeded restart intensity (" +
            std::to_string(at_limit.max_restarts) + " in " + std::to_string(at_limit.max_seconds) +
            "s), last " + last.name + " — GIVEN UP on group " + group.name + ": " +
            std::to_string(stopped.size()) + " child(ren) stay stopped until StartChild or "
            "RestartChild, everything else runs on");
    shutdown_subtree(group);
    group.given_up = true;
    group.given_up_at = std::chrono::steady_clock::now();
    if (group.retry_after_s > 0)
        log_info("group " + group.name + " is started again in " + std::to_string(group.retry_after_s) + " s");
    for (WorkerNode* w : stopped) {
        w->flags |= 4u;         // NodeFlag GIVEN_UP (bit2)
        cast_node_state(*w);
    }
    emit_snapshot();
}

bool Supervisor::record_and_check_restart(SupervisorNode& sup) {
    const auto now = std::chrono::steady_clock::now();
    const auto cutoff = now - std::chrono::seconds(sup.max_seconds);
    auto& hist = sup.restart_history;
    hist.erase(
        std::remove_if(hist.begin(), hist.end(),
                       [&](const auto& t) { return t < cutoff; }),
        hist.end());
    hist.push_back(now);
    return static_cast<int>(hist.size()) <= sup.max_restarts;
}

void Supervisor::bump_restart_count_(WorkerNode& w, SupervisorNode& sup) {
    // Both cumulative, monotonic — kept in lockstep so the snapshot's
    // "restarts" column reads consistently across row kinds (process =
    // w.restart_count, supervisor = sup.restart_count). The immediate
    // supervisor owns the restart (its strategy fired), matching how
    // restart_history is per-supervisor.
    w.restart_count++;
    sup.restart_count++;
    // Tree-wide cumulative for the HealthBeacon (GUI Load panel "restarts").
    total_restarts_++;
}

// Held, or declared as not started at boot and never asked for: a restart of the group leaves it so.
static void drop_resting(std::vector<WorkerNode*>& ws) {
    ws.erase(std::remove_if(ws.begin(), ws.end(), [](const WorkerNode* w) {
        return w->held || (!w->run_on_start && w->last_start == std::chrono::steady_clock::time_point{});
    }), ws.end());
}

void Supervisor::restart_all(SupervisorNode& sup) {
    log_info("one_for_all: restarting all of sup=" + sup.name);
    auto workers = all_workers(sup);
    drop_resting(workers);
    // Stop reverse (batch: SIGTERM all, reap against one deadline), start forward.
    std::vector<WorkerNode*> rev(workers.rbegin(), workers.rend());
    stop_workers(rev);
    for (auto* w : workers) start_worker(*w);
}

void Supervisor::restart_rest(SupervisorNode& sup, WorkerNode& failed) {
    log_info("rest_for_one: restarting " + failed.name + " and downstream in sup=" + sup.name);

    // Walk sup.children, find the entry containing `failed`, gather it +
    // every later entry's workers.
    std::vector<WorkerNode*> affected;
    bool seen = false;
    for (const auto& c : sup.children) {
        if (!seen) {
            if (c->is_worker()) {
                if (&c->worker == &failed) {
                    seen = true;
                    affected.push_back(&c->worker);
                }
            } else {
                // Does this subtree contain `failed`?
                auto in_sub = all_workers(c->sup);
                bool contains = false;
                for (auto* w : in_sub) {
                    if (w == &failed) { contains = true; break; }
                }
                if (contains) {
                    seen = true;
                    affected.insert(affected.end(), in_sub.begin(), in_sub.end());
                }
            }
            continue;
        }
        // After `seen`: include the entire entry.
        if (c->is_worker()) {
            affected.push_back(&c->worker);
        } else {
            auto sub = all_workers(c->sup);
            affected.insert(affected.end(), sub.begin(), sub.end());
        }
    }

    drop_resting(affected);
    std::vector<WorkerNode*> rev(affected.rbegin(), affected.rend());
    stop_workers(rev);
    for (auto* w : affected) start_worker(*w);
}

// ---------------------------------------------------------------------------
// Main loop
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Executor command surface — the actor ingress. enqueue()/call() push a typed
// ExecCommand and wake the loop; drain_commands() dispatches each on the loop
// thread. cmd_mutex_ guards ONLY the queue.
// ---------------------------------------------------------------------------

namespace {
// Wake the select() loop: eventfd write of 1 increments the counter; coalesces
// with other pending writes (the loop drains the whole queue regardless).
void wake_loop(int fd) {
    if (fd < 0) return;
    uint64_t one = 1;
    ssize_t n = ::write(fd, &one, sizeof(one));
    (void)n;  // best-effort; a full counter still leaves the fd readable
}
}  // namespace

// Fire-and-forget cast. Returns immediately; the command runs LATER on the loop
// thread. Callable from any thread (SupervisorCtl's TipcMux thread).
void Supervisor::enqueue(ExecCommand cmd) {
    cmd.reply = nullptr;  // a cast never carries a reply channel
    {
        std::lock_guard<std::mutex> lk(cmd_mutex_);
        cmd_queue_.push_back(std::move(cmd));
    }
    wake_loop(cmd_eventfd_);
}

// Synchronous call. Attaches a single per-call promise, enqueues, and blocks on
// the future until the loop thread dispatches the command and fills the reply.
// If the loop has already shut down, returns a default ExecReply (best-effort:
// the future would otherwise hang — guarded by the shutdown check).
ExecReply Supervisor::call(ExecCommand cmd) {
    // Re-entrant guard: a call() issued FROM the loop thread must NOT
    // enqueue+block — only the loop drains the queue, so it would self-deadlock.
    // Dispatch inline instead. (No current caller does this — resolve now reads
    // the lock-free Registry, not a call — but the guard is cheap insurance
    // against a future loop-thread call().)
    if (std::this_thread::get_id() == loop_tid_) {
        std::promise<ExecReply> prom;
        auto fut = prom.get_future();
        cmd.reply = &prom;
        dispatch(cmd);           // fills the promise synchronously, same thread
        return fut.get();
    }
    if (shutdown_requested_.load()) return ExecReply{};
    std::promise<ExecReply> prom;
    auto fut = prom.get_future();
    cmd.reply = &prom;
    {
        std::lock_guard<std::mutex> lk(cmd_mutex_);
        cmd_queue_.push_back(std::move(cmd));
    }
    wake_loop(cmd_eventfd_);
    return fut.get();
}

// Dispatch ONE command on the loop thread. The single switch that maps each
// typed op to its ctl_* impl; for CALL-shaped ops, fills cmd.reply. No lock —
// the loop is the single writer.
void Supervisor::dispatch(ExecCommand& cmd) {
    using Op = ExecCommand::Op;
    ExecReply rep;
    switch (cmd.op) {
        case Op::StartChild:
            rep.status = ctl_start_child(cmd);
            break;
        case Op::Reload:
            rep.status = ctl_reload(rep.fragments, rep.message);
            break;
        case Op::ListFragments:
            rep.fragments = ctl_list_fragments();
            break;
        case Op::RestartChild:
            rep.status = ctl_restart_child(cmd.name);
            break;
        case Op::SuspendChild:
            rep.status = ctl_suspend_child(cmd.name);
            break;
        case Op::ResumeChild:
            rep.status = ctl_resume_child(cmd.name);
            break;
        case Op::TerminateChild:
            rep.status = ctl_terminate_child(cmd.name);
            break;
        case Op::OnHeartbeat:
            ctl_on_heartbeat(cmd.name, cmd.pid, cmd.seq, cmd.pg_drops,
                             cmd.busy_ms, cmd.busy_limit_ms);
            break;
        case Op::OnSendTimeout:
            ctl_on_send_timeout(cmd.name, cmd.callee, cmd.iface, cmd.method,
                                cmd.budget_ms, cmd.observed_ms);
            break;
        case Op::PgJoin:
            ctl_pg_join(cmd.name, cmd.pid, cmd.group_name, cmd.pg_join,
                        cmd.pg_member_type, cmd.pg_member_instance,
                        rep.status, rep.pg_group_type, rep.pg_instance);
            break;
        case Op::PgLeave:
            ctl_pg_leave(cmd.group_name, cmd.group_type, cmd.pg_instance,
                         rep.status);
            break;
        case Op::PgWatch:
            ctl_pg_watch(cmd.group_name, cmd.pg_member_type,
                         cmd.pg_member_instance, cmd.pg_watch,
                         rep.status, rep.pg_group_type, rep.pg_members);
            break;
        case Op::ConfigureTrace:
            rep.ok = ctl_configure_trace(cmd.name, cmd.enabled, cmd.kind);
            rep.status = rep.ok ? 0u : 4u;
            break;
        case Op::ConfigureLogLevel:
            rep.ok = ctl_configure_log_level(cmd.name, cmd.level);
            rep.status = rep.ok ? 0u : 4u;
            break;
        case Op::GetTree:
            rep.tree = ctl_get_tree();
            break;
        case Op::GetSystemInfo:
            rep.sysinfo = ctl_get_system_info();
            break;
        case Op::GetTraceConfig:
            rep.trace_cfg = ctl_get_trace_config();
            break;
        case Op::GetLogLevelConfig:
            rep.log_cfg = ctl_get_log_level();
            break;
        case Op::GetLoggerPolicy:
            rep.logger_cfg = ctl_get_logger_policy(rep.logger_machine_sink);
            break;
        case Op::GetTombstone:
            ctl_get_tombstone(cmd.name, rep);
            break;
        case Op::GetHealth:
            ctl_get_health(rep);
            break;
        case Op::Shutdown:
            request_shutdown();
            break;
    }
    if (cmd.reply) cmd.reply->set_value(std::move(rep));
}

// Drain the queue and dispatch every command on the LOOP THREAD. Called once
// per select() iteration before reap/sample/emit, so control dispatch is
// single-threaded with all other state mutation. We swap the queue out under
// the lock, then dispatch with the lock released (a command could enqueue).
void Supervisor::drain_commands() {
    // Drain the eventfd counter (non-blocking) so the loop doesn't spin.
    if (cmd_eventfd_ >= 0) {
        uint64_t cnt = 0;
        ssize_t n = ::read(cmd_eventfd_, &cnt, sizeof(cnt));
        (void)n;  // EAGAIN when not readable — fine
    }
    std::deque<ExecCommand> batch;
    {
        std::lock_guard<std::mutex> lk(cmd_mutex_);
        batch.swap(cmd_queue_);
    }
    for (auto& cmd : batch) {
        dispatch(cmd);
    }
}

int Supervisor::run() {
    loop_tid_ = std::this_thread::get_id();  // claim loop-thread identity
    log_info("supervisor starting (root=" + root_->name + ")");
    start_subtree(*root_);
    // The files of the tree after the base tree: a plugin needs what stands there.
    if (!tree_folder_.path.empty()) {
        if (!tree_folder_.is_default)
            log_warn("the tree's folders are " + tree_folder_.path +
                     [&] { std::string m; for (const auto& x : tree_folder_.more) m += ":" + x; return m; }() +
                     " (THEIA_TREE_DIR), not " + kTreeDir + ":" + kInstalledTreeDir);
        std::vector<FragmentRow> rows;
        std::string why;
        ctl_reload(rows, why);
    }

    // The control surface is provided by the gen-fc SupervisorCtl node
    // (bound on the FC's config_mux at 0x80020001); it enqueue()/call()s each
    // op into this engine. No ControlServer / TipcPublisher here any more —
    // this loop is purely the supervision state owner.

    while (!shutdown_requested_.load()) {
        // Wait for signalfd OR the command-queue eventfd readable; budget 1s
        // so we wake periodically for heartbeat / snapshot ticks anyway.
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(signal_fd_, &rfds);
        if (cmd_eventfd_ >= 0) FD_SET(cmd_eventfd_, &rfds);
        int max_fd = signal_fd_;
        if (cmd_eventfd_ > max_fd) max_fd = cmd_eventfd_;
        struct timeval tv;
        tv.tv_sec = 1;
        tv.tv_usec = 0;

        int rv = ::select(max_fd + 1, &rfds, nullptr, nullptr, &tv);
        if (rv < 0) {
            if (errno == EINTR) continue;
            log_err("select: " + std::string(std::strerror(errno)));
            break;
        }

        if (rv > 0 && FD_ISSET(signal_fd_, &rfds)) {
            // Drain the signalfd.
            struct signalfd_siginfo si;
            while (true) {
                ssize_t n = ::read(signal_fd_, &si, sizeof(si));
                if (n < 0) {
                    if (errno == EAGAIN) break;
                    if (errno == EINTR)  continue;
                    log_err("read signalfd: " + std::string(std::strerror(errno)));
                    break;
                }
                if (n != sizeof(si)) break;

                // Only SIGCHLD is blocked into this signalfd now; reap() below
                // handles it. SIGTERM/SIGINT are owned by the generic main.cc
                // (which calls request_shutdown via worker.stop → do_stop), so
                // they never arrive here. Any other signo is ignored.
                (void)si;
            }
        }

        // Drain + dispatch any control commands enqueued by SupervisorCtl
        // (TipcMux thread) FIRST, on THIS loop thread, so the ctl_* impls
        // (→ do_*/apply_*) run single-threaded with reap/sample/emit below.
        // This IS the actor model: one writer (this loop), no lock on the tree,
        // no fork-under-lock, no reap delayed behind a control caller.
        drain_commands();

        // Reap any exited workers, regardless of whether select returned a
        // signalfd event — we may have missed coalesced SIGCHLDs.
        reap();

        // A group that gave up and is to be started again; a child whose path has come.
        retry_and_wake(*root_);

        // Deferred config re-apply on (re)start. A child armed in
        // start_worker() whose grace window has elapsed gets its stored
        // trace config + log level re-pushed — this is how the trace you
        // armed survives a CRASH (the heartbeat-after-gap path only covers
        // FCs that beat; sm does not). Crash-investigation re-apply.
        if (!config_repush_due_.empty()) {
            auto now2 = std::chrono::steady_clock::now();
            for (auto it = config_repush_due_.begin();
                 it != config_repush_due_.end(); ) {
                if (now2 >= it->second) {
                    push_trace_config_to_child(it->first);
                    push_log_level_to_child(it->first);
                    it = config_repush_due_.erase(it);
                } else {
                    ++it;
                }
            }
        }

        // (Inbound control / HeartbeatReport / SendTimeoutReport now arrive
        // on SupervisorCtl's TipcMux and reach the engine via enqueue()/call();
        // no socket to drain here.)

        // Periodic emissions. The .art file's heartbeat_period_ms /
        // snapshot_period_ms params are the canonical schedule; hardcoded
        // here until the param-from-manifest plumbing lands.
        using namespace std::chrono;
        const auto now = steady_clock::now();
        if (now - last_heartbeat_ >= milliseconds(1000)) {
            emit_health();
            // Same tick: scan for nodes that haven't reported a
            // HeartbeatReport in too long; SIGTERM them and let the
            // strategy restart. Nodes with no recorded heartbeat are
            // exempt (not all daemons participate in alive supervision).
            //
            // BUT skip the watchdog if the engine loop was STALLED since the
            // last tick — stop_worker() blocks the loop for up to a child's
            // SIGTERM grace (com/per take ~5s on gRPC/etcd teardown), during
            // which NO heartbeats are processed. Counting that gap against every
            // child false-positives the whole tree → mass-kill → escalation
            // cascade (a single `restart com` took the tree down). If the tick
            // ran late (we expect ~1s; >2.5s means the loop was busy), forgive
            // this round so children get a clean window to beat again.
            const auto tick_gap = now - last_heartbeat_;
            if (tick_gap <= milliseconds(2500)) {
                check_heartbeats();
            } else {
                // Push every recorded last_seen FORWARD by the stall (gap minus
                // the expected ~1s tick), so the blocked time isn't charged
                // against children retroactively — each gets a full kMaxAge
                // window from now to send its next beat. A genuinely dead child
                // still won't beat and is caught next round.
                const auto shift = tick_gap - milliseconds(1000);
                for (auto& kv : heartbeats_)
                    kv.second.last_seen = std::min(now, kv.second.last_seen + shift);
                std::ostringstream m;
                m << "watchdog: engine loop stalled "
                  << duration_cast<milliseconds>(tick_gap).count()
                  << "ms (e.g. a slow stop_worker) — forgiving the gap so live "
                     "children aren't false-positive killed";
                log_warn(m.str());
                check_heartbeats();
            }
            last_heartbeat_ = now;
            announce_boot_to_sm();
        }
        // 1 Hz snapshot while somebody watches — htop-like refresh rate on the
        // GUI side — else one every ten seconds: to read /proc for every process
        // and thread costs the board more than most of its programs do. The
        // children's ends (reap) and beats (above) do not wait for it.
        // sample_procs() normalises cpu% by actual elapsed wall time so the
        // rate can change without distortion.
        if (now - last_snapshot_ >= (watched() ? milliseconds(1000) : milliseconds(10000))) {
            emit_snapshot();
            last_snapshot_ = now;
        }
    }

    // The control surface (SupervisorCtl) is owned + stopped by the FC shell
    // (main.cc), not here. Just bring the children down.
    shutdown_subtree(*root_);
    log_info("supervisor exiting");
    // Non-zero exit code if we got here because of escalation: the root
    // supervisor blew through its restart budget and there's nothing
    // left to do. The init system should see this as a failure.
    return escalated_ ? 1 : 0;
}

void Supervisor::reap() {
    const auto workers = all_workers(*root_);

    while (true) {
        int status = 0;
        pid_t pid = ::waitpid(-1, &status, WNOHANG);
        if (pid == 0)  return;     // no more children ready
        if (pid < 0) {
            if (errno == ECHILD) return;  // nothing to wait on
            if (errno == EINTR)  continue;
            log_err("waitpid: " + std::string(std::strerror(errno)));
            return;
        }
        // Looked up per exit, not from a pid table made before the loop: a child
        // restarted by on_child_exit() below may be dead already (exec failure,
        // crash at startup) and is then reaped by this same loop. Its exit must
        // count, or it stays "running" for ever, neither restarted nor escalated.
        const auto it = std::find_if(workers.begin(), workers.end(),
                                     [&](const WorkerNode* w) { return w->pid == pid; });
        if (it == workers.end()) continue;  // not one of ours

        int rc;
        if (WIFEXITED(status))       rc = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) rc = -WTERMSIG(status);
        else                          rc = -1;

        WorkerNode& w = **it;
        w.flags &= ~8u;     // NodeFlag OVER_MEMORY (bit3) is of the last end only
        if (rc == -SIGKILL && memory_groups_.ended_by_limit(w.name)) {
            w.flags |= 8u;
            log_err("child " + w.name + " was ended by the kernel: OVER ITS MEMORY LIMIT of " +
                    std::to_string(w.memory_max_bytes) + " bytes (memory_max_bytes)");
        }

        const bool was_terminating = w.terminating;
        const pid_t old_pid = w.pid;
        w.pid = -1;  // mark dead before potential re-fork
        w.last_exit_code = rc;

        // #429 — core_dumped flag: a fatal signal that dumped core. Surfaced
        // on the next NodeState so the GUI/test can see "this node cored".
        if (WIFSIGNALED(status) && WCOREDUMP(status)) {
            w.flags |= 1u;  // NodeFlag CORE_DUMPED (bit0)
        }

        if (was_terminating || w.held) {
            // stop_worker() owns this exit (terminating), OR this worker is
            // HELD for test mocking (held) — either way DON'T apply the
            // restart strategy. A held worker stays down until ResumeChild;
            // a probe can bind its TIPC address meanwhile.
            log_info("child " + w.name + " stopped (" +
                     (w.held ? "held" : "terminating") + " path)");
            cast_node_state(w);
            continue;
        }
        on_child_exit(w, rc, old_pid);
    }
}


void Supervisor::emit_event(uint32_t kind,
                            const WorkerNode* worker,
                            const SupervisorNode* sup,
                            int exit_code,
                            const std::string& tombstone_path,
                            const std::string& detail) {
    if (!emit_.on_event) return;
    EventData ev;
    ev.kind            = kind;
    ev.timestamp_ms    = epoch_ms();
    if (worker) ev.child_name = worker->name;
    if (sup)    ev.supervisor_name = sup->name;
    ev.pid             = worker ? worker->pid : -1;
    ev.exit_code       = exit_code;
    if (sup) ev.strategy = to_string(sup->strategy);
    ev.tombstone_path  = tombstone_path;
    ev.detail          = detail;
    emit_.on_event(ev);
}

HealthData Supervisor::compute_health() {
    using namespace std::chrono;
    uint32_t total = 0, active = 0;
    for (auto* w : all_workers(*root_)) {
        ++total;
        if (w->pid > 0) ++active;
    }
    HealthData hb;
    hb.timestamp_ms     = epoch_ms();
    hb.uptime_ms        =
        duration_cast<milliseconds>(steady_clock::now() - start_time_).count();
    hb.generation       = generation_;
    hb.total_workers    = total;
    hb.active_workers   = active;
    hb.total_restarts   = total_restarts_;
    hb.total_tombstones = total_tombstones_;
    return hb;
}

void Supervisor::emit_health() {
    if (!emit_.on_health) return;
    emit_.on_health(compute_health());
}

// GetHealth control op — com polls this in its Subscribe loop (alongside
// GetTree) to feed the GUI Load panel. Returns the same beacon emit_health()
// would broadcast right now.
void Supervisor::ctl_get_health(ExecReply& rep) {
    rep.health = compute_health();
    rep.ok = true;
}

// /proc reader helpers — see header for the design intent.
namespace {

bool read_proc_stat(pid_t pid, uint64_t* utime, uint64_t* stime,
                    uint32_t* threads) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%d/stat", static_cast<int>(pid));
    FILE* f = std::fopen(path, "r");
    if (!f) return false;
    char buf[1024];
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    if (n == 0) return false;
    buf[n] = '\0';
    // Skip past the parenthesised comm; fields 14/15 are utime/stime,
    // field 20 is num_threads (proc(5)).
    char* rp = std::strrchr(buf, ')');
    if (!rp) return false;
    rp += 2;
    int skip = 11;     // jump from field 3 to field 14
    while (skip > 0 && *rp) {
        if (*rp == ' ') --skip;
        ++rp;
    }
    long long ut = 0, st = 0;
    long      th = 0;
    int matched = std::sscanf(rp, "%lld %lld %*d %*d %*d %*d %ld",
                              &ut, &st, &th);
    if (matched < 3) return false;
    *utime   = static_cast<uint64_t>(ut);
    *stime   = static_cast<uint64_t>(st);
    *threads = static_cast<uint32_t>(th);
    return true;
}

bool read_proc_status(pid_t pid, uint64_t* rss_kb, uint64_t* vsz_kb,
                       uint64_t* data_kb) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%d/status", static_cast<int>(pid));
    FILE* f = std::fopen(path, "r");
    if (!f) return false;
    char line[256];
    bool got_rss = false, got_vsz = false, got_data = false;
    while (std::fgets(line, sizeof(line), f)) {
        if (!got_rss && std::strncmp(line, "VmRSS:", 6) == 0) {
            unsigned long v = 0;
            if (std::sscanf(line + 6, "%lu", &v) == 1) {
                *rss_kb = v; got_rss = true;
            }
        } else if (!got_vsz && std::strncmp(line, "VmSize:", 7) == 0) {
            unsigned long v = 0;
            if (std::sscanf(line + 7, "%lu", &v) == 1) {
                *vsz_kb = v; got_vsz = true;
            }
        } else if (!got_data && std::strncmp(line, "VmData:", 7) == 0) {
            unsigned long v = 0;
            if (std::sscanf(line + 7, "%lu", &v) == 1) {
                *data_kb = v; got_data = true;
            }
        }
        if (got_rss && got_vsz && got_data) break;
    }
    std::fclose(f);
    return got_rss && got_vsz;        // data_kb is best-effort
}

// /proc/<pid>/smaps_rollup is the cheap whole-VMA summary added in
// Linux 4.14 — single page of pre-summed counters instead of
// O(VMAs) lines of smaps. Returns the sum of Shared_Clean +
// Shared_Dirty (the "any other process could be mapping these too"
// resident bytes). Returns false on kernels too old or perms denied.
bool read_proc_smaps_rollup_shared(pid_t pid, uint64_t* shared_kb) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%d/smaps_rollup",
                  static_cast<int>(pid));
    FILE* f = std::fopen(path, "r");
    if (!f) return false;
    uint64_t sc = 0, sd = 0;
    bool got_sc = false, got_sd = false;
    char line[256];
    while (std::fgets(line, sizeof(line), f)) {
        if (!got_sc && std::strncmp(line, "Shared_Clean:", 13) == 0) {
            unsigned long v = 0;
            if (std::sscanf(line + 13, "%lu", &v) == 1) {
                sc = v; got_sc = true;
            }
        } else if (!got_sd && std::strncmp(line, "Shared_Dirty:", 13) == 0) {
            unsigned long v = 0;
            if (std::sscanf(line + 13, "%lu", &v) == 1) {
                sd = v; got_sd = true;
            }
        }
        if (got_sc && got_sd) break;
    }
    std::fclose(f);
    if (got_sc && got_sd) {
        *shared_kb = sc + sd;
        return true;
    }
    return false;
}

}  // namespace

// ----- per-thread sampling helpers -----------------------------------------
//
// /proc/<pid>/task/<tid>/stat layout (proc(5)):
//   tid (comm-with-parens) state ppid pgrp session tty_nr tpgid flags
//   minflt cminflt majflt cmajflt utime stime cutime cstime priority
//   nice num_threads itrealvalue starttime vsize rss rsslim startcode
//   endcode startstack kstkesp kstkeip signal blocked sigignore
//   sigcatch wchan nswap cnswap exit_signal processor rt_priority
//   policy delayacct_blkio_ticks guest_time cguest_time start_data
//   ...
// We want utime(14) stime(15) priority(18) nice(19) num_threads(20)
// last_cpu(39) rt_priority(40) policy(41).

namespace {

bool read_thread_stat(pid_t pid, uint32_t tid,
                       uint64_t* utime, uint64_t* stime,
                       int32_t* nice, uint32_t* last_cpu,
                       uint32_t* rt_priority, uint32_t* policy) {
    char path[80];
    std::snprintf(path, sizeof(path), "/proc/%d/task/%u/stat",
                  static_cast<int>(pid), tid);
    FILE* f = std::fopen(path, "r");
    if (!f) return false;
    char buf[1024];
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    if (n == 0) return false;
    buf[n] = '\0';
    char* rp = std::strrchr(buf, ')');
    if (!rp) return false;
    rp += 2;     // skip ") "
    // Walk from field 3 to field 14 (utime).
    int skip = 11;
    while (skip > 0 && *rp) {
        if (*rp == ' ') --skip;
        ++rp;
    }
    long long ut = 0, st = 0, nc = 0;
    long      lcpu = 0, rtprio = 0, pol = 0;
    // utime (14) stime (15) [cutime cstime priority] (16..18 ignored)
    // nice (19) [num_threads itrealvalue starttime vsize rss rsslim
    // startcode endcode startstack kstkesp kstkeip signal blocked
    // sigignore sigcatch wchan nswap cnswap exit_signal] (20..38 ignored)
    // processor (39) rt_priority (40) policy (41).
    // Field layout (proc(5)) after comm-with-parens consumed:
    //   14 utime    15 stime    16 cutime  17 cstime   18 priority
    //   19 nice     20 num_threads  21 itrealvalue  22 starttime
    //   23 vsize    24 rss    25 rsslim   26 startcode  27 endcode
    //   28 startstack  29 kstkesp  30 kstkeip  31 signal  32 blocked
    //   33 sigignore  34 sigcatch  35 wchan  36 nswap  37 cnswap
    //   38 exit_signal  39 processor  40 rt_priority  41 policy
    int matched = std::sscanf(rp,
        "%lld %lld %*d %*d %*d %lld "          /* 14 ut, 15 st, 16-18 skip, 19 nice */
        "%*d %*d %*d "                         /* 20 num_thr, 21 itreal, 22 starttime */
        "%*d %*d %*d %*d %*d %*d %*d "         /* 23-29 vsize..kstkesp */
        "%*d %*d %*d %*d %*d %*d %*d %*d %*d " /* 30-38 kstkeip..exit_signal */
        "%ld %ld %ld",                         /* 39 processor, 40 rt_prio, 41 policy */
        &ut, &st, &nc, &lcpu, &rtprio, &pol);
    if (matched < 6) return false;
    *utime       = static_cast<uint64_t>(ut);
    *stime       = static_cast<uint64_t>(st);
    *nice        = static_cast<int32_t>(nc);
    *last_cpu    = static_cast<uint32_t>(lcpu);
    *rt_priority = static_cast<uint32_t>(rtprio);
    *policy      = static_cast<uint32_t>(pol);
    return true;
}

bool read_thread_comm(pid_t pid, uint32_t tid, std::string* out) {
    char path[80];
    std::snprintf(path, sizeof(path), "/proc/%d/task/%u/comm",
                  static_cast<int>(pid), tid);
    FILE* f = std::fopen(path, "r");
    if (!f) return false;
    char buf[64] = {0};
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    if (n == 0) return false;
    // strip trailing newline
    while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r')) buf[--n] = 0;
    out->assign(buf, n);
    return true;
}

// /proc/<pid>/task/<tid>/status has Cpus_allowed: <hex>; pack the
// first 64 bits into a uint64_t mask.
bool read_thread_affinity_mask(pid_t pid, uint32_t tid, uint64_t* mask) {
    char path[80];
    std::snprintf(path, sizeof(path), "/proc/%d/task/%u/status",
                  static_cast<int>(pid), tid);
    FILE* f = std::fopen(path, "r");
    if (!f) return false;
    char line[256];
    bool ok = false;
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, "Cpus_allowed:", 13) == 0) {
            // Hex, possibly comma-separated u32 words MSW-first. Strip
            // commas, parse as one big hex; keep low 64 bits.
            std::string hex;
            for (char* p = line + 13; *p; ++p) {
                if (std::isxdigit(static_cast<unsigned char>(*p))) hex.push_back(*p);
            }
            if (!hex.empty()) {
                uint64_t v = 0;
                for (char c : hex) {
                    v = (v << 4) | static_cast<uint64_t>(
                        c >= 'a' ? c - 'a' + 10 :
                        c >= 'A' ? c - 'A' + 10 : c - '0');
                }
                *mask = v;
                ok = true;
            }
            break;
        }
    }
    std::fclose(f);
    return ok;
}

// List the TIDs under /proc/<pid>/task/. Skip non-numeric entries.
std::vector<uint32_t> list_tids(pid_t pid) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%d/task", static_cast<int>(pid));
    DIR* d = opendir(path);
    std::vector<uint32_t> out;
    if (!d) return out;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        out.push_back(static_cast<uint32_t>(std::strtoul(e->d_name, nullptr, 10)));
    }
    closedir(d);
    return out;
}

}  // namespace

namespace {

// The TIPC socket table, keyed by fs inode: per-socket receive/transmit queue
// depth + local/peer TIPC port + state. We join this against each child's
// /proc/<pid>/fd inodes (below) to attribute sockets to a worker.
//
// Source: `ss --tipc -e` (iproute2). The kernel's TIPC sock_diag dump returns
// its data in TIPC-specific netlink attributes (NOT the inet_diag_msg layout),
// and ss already parses them correctly — including the fs `ino:` that matches
// /proc/<pid>/fd. Re-implementing that attribute parse in-process buys little;
// ss is a ~5ms popen, once a second while the tree is asked for. Best-effort: empty map (no sockets in
// the snapshot, never an error) if ss is absent or TIPC isn't up.
//
// Line shape (header skipped):
//   ESTAB 0 12 1833111100:3635388691 1833111100:2928584382 uid:1000 ino:63932542 sk:5010
//   state rq sq  local                 peer                  ...      inode        ...
std::map<uint64_t, supervisor::TreeSocketRow> read_tipc_sockets() {
    std::map<uint64_t, supervisor::TreeSocketRow> out;
    FILE* p = ::popen("ss --tipc -e 2>/dev/null", "r");
    if (!p) return out;
    char line[512];
    bool first = true;
    while (std::fgets(line, sizeof(line), p)) {
        if (first) { first = false; continue; }   // header row
        char state[32] = {0}, local[64] = {0}, peer[64] = {0};
        unsigned long rq = 0, sq = 0;
        if (std::sscanf(line, "%31s %lu %lu %63s %63s",
                        state, &rq, &sq, local, peer) < 4) {
            continue;
        }
        // ino:<n> appears later on the line.
        uint64_t inode = 0;
        if (const char* ip = std::strstr(line, "ino:")) {
            inode = std::strtoull(ip + 4, nullptr, 10);
        }
        if (!inode) continue;
        supervisor::TreeSocketRow row;
        row.inode    = inode;
        row.rx_queue = static_cast<uint32_t>(rq);
        row.tx_queue = static_cast<uint32_t>(sq);
        // Map ss's textual state to a small enum (0 unknown / 1 ESTAB / 2 LISTEN).
        if (std::strncmp(state, "ESTAB", 5) == 0)       row.state = 1;
        else if (std::strncmp(state, "LISTEN", 6) == 0) row.state = 2;
        row.local  = local;
        if (peer[0] && std::strcmp(peer, "*") != 0) row.remote = peer;
        out[inode] = std::move(row);
    }
    ::pclose(p);
    return out;
}

// The socket inodes a pid currently holds open: readlink each /proc/<pid>/fd/*
// entry, parse the "socket:[<inode>]" form. The supervisor is these children's
// parent and runs as the same uid, so it satisfies the PTRACE_MODE_READ check
// that guards /proc/<pid>/fd.
std::vector<uint64_t> list_pid_socket_inodes(pid_t pid) {
    std::vector<uint64_t> inodes;
    char dir[64];
    std::snprintf(dir, sizeof(dir), "/proc/%d/fd", static_cast<int>(pid));
    DIR* d = ::opendir(dir);
    if (!d) return inodes;
    struct dirent* ent;
    while ((ent = ::readdir(d)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        char path[320], target[128];
        std::snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        ssize_t len = ::readlink(path, target, sizeof(target) - 1);
        if (len <= 0) continue;
        target[len] = '\0';
        // "socket:[12345]"
        if (std::strncmp(target, "socket:[", 8) == 0) {
            uint64_t ino = std::strtoull(target + 8, nullptr, 10);
            if (ino) inodes.push_back(ino);
        }
    }
    ::closedir(d);
    return inodes;
}

}  // namespace

// The tree is asked for (`tdb ps`, com's stream), or a member listens to it.
bool Supervisor::asked() const {
    return asked_.time_since_epoch().count() != 0 &&
           std::chrono::steady_clock::now() - asked_ < std::chrono::seconds(5);
}

bool Supervisor::watched() const {
    if (asked()) return true;
    for (const char* name : {"system_supervisor_SnapshotBegin", "system_supervisor_NodeEdge",
                             "system_supervisor_NodeState", "system_supervisor_SnapshotEnd"}) {
        auto g = pg_groups_.find(name);
        if (g != pg_groups_.end() && !g->second.members.empty()) return true;
    }
    return false;
}

// `detail`: the threads and the sockets too. Only GetTree tells of them.
void Supervisor::sample_procs(bool detail) {
    // Compute the wall-clock interval since the previous sample to
    // normalise cpu% (jiffies → percentage of one CPU).
    auto now = std::chrono::steady_clock::now();
    double interval_s = 0.0;
    if (last_proc_sample_.time_since_epoch().count() != 0) {
        interval_s = std::chrono::duration<double>(
                         now - last_proc_sample_).count();
    }
    last_proc_sample_ = now;

    long clk_tck = sysconf(_SC_CLK_TCK);
    if (clk_tck <= 0) clk_tck = 100;

    // TIPC socket table once per tick (inode → queue depths), joined per-pid
    // below. Empty when TIPC sock_diag is unavailable — sockets then stay empty.
    double detail_s = 0.0;           // the threads' own interval
    std::map<uint64_t, TreeSocketRow> tipc_by_inode;
    if (detail) {
        if (last_detail_.time_since_epoch().count() != 0)
            detail_s = std::chrono::duration<double>(now - last_detail_).count();
        last_detail_ = now;
        tipc_by_inode = read_tipc_sockets();
    }

    // Build the set of live pids; drop the rest from the map.
    auto workers = all_workers(*root_);
    std::map<pid_t, ProcSample> next;
    for (auto* w : workers) {
        if (w->pid <= 0) continue;
        ProcSample s = sample_[w->pid];   // carry forward prev_jiffies
        uint64_t ut = 0, st = 0;
        uint32_t th = 0;
        bool stat_ok = read_proc_stat(w->pid, &ut, &st, &th);
        if (stat_ok) {
            uint64_t cur = ut + st;
            uint64_t delta = (s.prev_jiffies <= cur) ? (cur - s.prev_jiffies) : 0;
            const uint64_t prev = s.prev_jiffies;
            const bool fresh = (prev == 0);   // new pid / first sample (no basis)
            s.prev_jiffies = cur;
            s.threads      = th;
            double raw_pct = 0.0;
            if (interval_s > 0.0) {
                // jiffies per second = clk_tck. CPU% = delta / (clk_tck * interval) * 100
                raw_pct = static_cast<double>(delta) /
                          (static_cast<double>(clk_tck) * interval_s) * 100.0;
                if (raw_pct < 0.0)   raw_pct = 0.0;
                if (raw_pct > 6553.0) raw_pct = 6553.0;  // fits in u32 ×100
                // EWMA smoothing: the raw % is jiffy-quantized (1 jiffy ≈ 1% per
                // 1s tick), so a near-idle process oscillates 0↔1%. Blend it so
                // the GUI shows a steady low value instead of a sawtooth. alpha
                // 0.2 ≈ a ~5-tick time constant (window ≈ 1/alpha) — twice the
                // 0.4 default, which still let near-idle procs jump 0↔1%.
                // 0.2 for a second; over a longer time the past weighs less.
                const double kAlpha = 1.0 - std::pow(0.8, interval_s);
                if (!s.cpu_ewma_init) { s.cpu_ewma = raw_pct; s.cpu_ewma_init = true; }
                else s.cpu_ewma = kAlpha * raw_pct + (1.0 - kAlpha) * s.cpu_ewma;
                s.cpu_pct = static_cast<uint32_t>(s.cpu_ewma * 100.0 + 0.5);
            }
            // Why-is-cpu-zero tracing (env THEIA_TRACE_CPU=1). For each running
            // worker, log the raw inputs so a 0%% reading is explainable:
            //   delta=0          → genuinely idle this window (<1 jiffy used) —
            //                      the common cause of the val-0-0-0-val pattern;
            //                      sub-(1000/clk_tck)ms of CPU quantizes to 0.
            //   prev=0 (fresh)   → first sample for this pid (no prior basis);
            //                      a restarted process restarts its counter.
            //   interval<=0      → first tick overall (no wall-clock delta yet).
            if (cpu_trace_) {
                std::ostringstream os;
                os << "cpu " << w->name << " pid=" << w->pid
                   << " smoothed=" << (s.cpu_pct / 100.0) << "% raw="
                   << raw_pct << "%"
                   << " (delta=" << delta << "j cur=" << cur << "j prev=" << prev
                   << "j interval=" << interval_s << "s clk_tck=" << clk_tck
                   << (fresh ? " FRESH(no-basis)" : "")
                   << (delta == 0 ? " IDLE(delta=0)" : "")
                   << (interval_s <= 0.0 ? " NO-INTERVAL" : "") << ")";
                log_info(os.str());
            }
        } else if (cpu_trace_) {
            log_info("cpu " + w->name + " pid=" + std::to_string(w->pid) +
                     " cpu_pct=0 (read_proc_stat FAILED — /proc/<pid>/stat "
                     "unreadable; transient on a just-exited pid)");
        }
        uint64_t rss = 0, vsz = 0, data = 0;
        if (read_proc_status(w->pid, &rss, &vsz, &data)) {
            s.rss_kb  = rss;
            s.vsz_kb  = vsz;
            s.data_kb = data;       // 0 if VmData line absent (rare)
        }
        uint64_t shared = 0;
        if (read_proc_smaps_rollup_shared(w->pid, &shared)) {
            s.shared_kb = shared;
        }

        if (!detail) {
            next[w->pid] = s;
            continue;
        }

        // Per-thread sample. Carry forward previous tick's per-tid
        // jiffies counter so cpu% has a proper delta basis. TIDs that
        // disappear (thread exited) get pruned by rebuilding the map.
        auto tids = list_tids(w->pid);
        std::map<uint32_t, ThreadEntry> next_threads;
        for (uint32_t tid : tids) {
            ThreadEntry te = s.threads_detail[tid];      // carry prev_jiffies
            te.tid = tid;
            uint64_t ut = 0, st = 0;
            int32_t  nc = 0;
            uint32_t lcpu = 0, rt = 0, pol = 0;
            if (!read_thread_stat(w->pid, tid, &ut, &st, &nc,
                                   &lcpu, &rt, &pol)) {
                // thread vanished mid-read; skip
                continue;
            }
            uint64_t cur = ut + st;
            uint64_t delta = (te.prev_jiffies <= cur) ? (cur - te.prev_jiffies) : 0;
            te.prev_jiffies = cur;
            if (detail_s > 0.0) {
                double pct = static_cast<double>(delta) /
                             (static_cast<double>(clk_tck) * detail_s) * 100.0;
                if (pct < 0.0)   pct = 0.0;
                if (pct > 6553.0) pct = 6553.0;
                te.cpu_pct = static_cast<uint32_t>(pct * 100.0 + 0.5);
            }
            te.nice           = nc;
            te.last_cpu       = lcpu;
            te.sched_priority = rt;
            te.sched_policy   = pol;
            (void)read_thread_comm(w->pid, tid, &te.comm);
            uint64_t mask = 0;
            (void)read_thread_affinity_mask(w->pid, tid, &mask);
            te.cpu_affinity_mask = mask;
            next_threads[tid] = te;
        }
        s.threads_detail = std::move(next_threads);

        // TIPC sockets: join this pid's open socket inodes against the
        // tick's TIPC diag table. Only TIPC sockets match (others aren't in
        // the table), so this naturally filters to the node's TIPC ports.
        s.sockets.clear();
        if (!tipc_by_inode.empty()) {
            for (uint64_t ino : list_pid_socket_inodes(w->pid)) {
                auto it = tipc_by_inode.find(ino);
                if (it != tipc_by_inode.end()) s.sockets.push_back(it->second);
            }
        }

        next[w->pid] = s;
    }
    sample_.swap(next);
}

void Supervisor::emit_snapshot() {
    // Refresh the /proc samples (cpu/rss/threads) the topo-pair stream reads,
    // then bump the generation and walk the tree as the topo-pair firehose.
    // The old monolithic libprotobuf TreeSnapshot + the TipcPublisher/etcd
    // publish were removed with the com/gui/etcd retirement — the firehose
    // (SnapshotBegin → {NodeEdge+NodeState} → SnapshotEnd, over the EmitSink)
    // is the sole snapshot path now.
    // Whoever asks has had the threads and sockets just now, if nobody asked before.
    sample_procs(asked() && std::chrono::steady_clock::now() - last_detail_ >= std::chrono::milliseconds(900));
    ++generation_;
    emit_tree_stream();
}

// ---------------------------------------------------------------------------
// Control-op helper implementations (find/start/delete/restart/terminate/...).
// ---------------------------------------------------------------------------

WorkerNode* Supervisor::find_worker_by_name(const std::string& name) {
    for (auto* w : all_workers(*root_)) {
        if (w->name == name) return w;
    }
    return nullptr;
}

// (find_node_by_name removed — node-name → address resolution moved into the
// Registry, core/registry.*.)

SupervisorNode* Supervisor::find_supervisor_by_name(const std::string& name) {
    std::vector<SupervisorNode*> stack{root_};
    while (!stack.empty()) {
        SupervisorNode* s = stack.back();
        stack.pop_back();
        if (s->name == name) return s;
        for (auto& c : s->children) {
            if (!c->is_worker()) stack.push_back(&c->sup);
        }
    }
    return nullptr;
}

pid_t Supervisor::do_start_child(const ExecCommand& c, uint32_t& status) {
    const std::string& name = c.name;
    // The contract (system/supervisor/package.art): StartChild clears the hold
    // of a child that TerminateChild(no_restart) stopped.
    if (WorkerNode* held = find_worker_by_name(name); held && held->held) {
        status = do_resume_child(name);
        return held->pid;
    }
    // Nor is one that does not run: given up by its group, ended for good, or not started at boot.
    if (WorkerNode* w = find_worker_by_name(name); w && w->pid <= 0) {
        start_worker(*w);
        status = (w->pid > 0) ? 0 : 4;
        return w->pid;
    }
    // Nothing is started that the board's files do not declare: anyone who reaches this address
    // may ask, and a command from a message would run as this supervisor's user.
    if (name.empty() || find_supervisor_by_name(name)) status = 4;    // invalid_request
    else status = find_worker_by_name(name) ? 5 : 7;                  // already_present, not_declared
    if (status == 7) log_info("StartChild " + name + ": refused, no such child in the manifest");
    return -1;
}

uint32_t Supervisor::do_restart_child(const std::string& name) {
    WorkerNode* w = find_worker_by_name(name);
    if (!w) {
        // The GUI/snapshot synthesizes a `<worker>_sup` BRACKET row for each
        // reporting worker (#364) — it's NOT a real SupervisorNode. "Restart
        // subtree" on that bracket means restart its one wrapped worker. Strip
        // the suffix and retry as a worker before falling through to a real sup.
        const std::string kSuf = "_sup";
        if (name.size() > kSuf.size() &&
            name.compare(name.size() - kSuf.size(), kSuf.size(), kSuf) == 0) {
            const std::string base = name.substr(0, name.size() - kSuf.size());
            if (find_worker_by_name(base))
                return do_restart_child(base);  // restart the wrapped worker
        }
        // Not a worker — maybe it's a REAL SUPERVISOR. "Restart subtree" on a
        // sup (GUI right-click) restarts every worker under it, OTP-style (stop
        // reverse, start forward). Without this the GUI's Restart-subtree was a
        // silent no-op (find_worker_by_name returned null → not_found).
        if (SupervisorNode* sup = find_supervisor_by_name(name)) {
            restart_all(*sup);
            // Count the restart on the supervisor itself + each restarted
            // worker, so the stat/firehose reflect it (mirrors do_restart_child
            // for a worker). restart_all already re-forked them.
            for (WorkerNode* cw : all_workers(*sup)) {
                if (cw->pid > 0) {
                    cw->restart_count++;
                    cast_node_state(*cw);
                }
            }
            sup->restart_count++;
            total_restarts_++;
            return 0;
        }
        return 1;     // not_found (neither worker nor supervisor)
    }
    w->held = false;   // started again on request: its restart policy applies again
    if (w->pid > 0) {
        stop_worker(*w);
    }
    start_worker(*w);
    // A deliberate restart (tdb restart / GUI "Kill (restart)" → RestartChild)
    // is still a restart: count it so the stat tracks it. stop_worker() sets
    // terminating, so the SIGCHLD reap path skips on_child_exit (which bumps
    // the count for a CRASH) — without this the manual-restart count never
    // moves and the GUI/tdb show a stale 0. Bump worker + supervisor in
    // lockstep, then emit the NodeState so consumers (firehose) see the new
    // count + pid live, same as the crash path does.
    if (w->pid > 0) {
        if (SupervisorNode* sup = supervisor_of(*w)) {
            bump_restart_count_(*w, *sup);
        } else {
            w->restart_count++;   // orphan (shouldn't happen): count the worker
        }
        cast_node_state(*w);
    }
    return (w->pid > 0) ? 0 : 4;
}

uint32_t Supervisor::do_terminate_child(const std::string& name) {
    WorkerNode* w = find_worker_by_name(name);
    if (!w) return 1;     // not_found
    if (w->pid <= 0) return 3;     // already_stopped
    stop_worker(*w);
    return 0;
}

// SuspendChild — stop the process and HOLD it down (no restart, no watchdog
// escalation) so a probe can take over its node's TIPC address for mocking.
// Set `held` BEFORE stopping so the reap path treats this as a held stop.
uint32_t Supervisor::do_suspend_child(const std::string& name) {
    WorkerNode* w = find_worker_by_name(name);
    if (!w) return 1;     // not_found
    if (w->held) return 0;   // already held — idempotent
    w->held = true;
    if (w->pid > 0) stop_worker(*w);
    log_info("child " + w->name + " SUSPENDED (held; restart/watchdog off)");
    return 0;
}

// ResumeChild — clear the hold and restart the process. The freshly-spawned
// instance re-binds its TIPC address and re-arms the watchdog on first beat.
uint32_t Supervisor::do_resume_child(const std::string& name) {
    WorkerNode* w = find_worker_by_name(name);
    if (!w) return 1;     // not_found
    if (!w->held) return 3;   // not held
    w->held = false;
    start_worker(*w);
    log_info("child " + w->name + " RESUMED (restarted)");
    return (w->pid > 0) ? 0 : 4;
}


// ---------------------------------------------------------------------------
// SystemInfo — host facts from uname(2) + /proc + /etc/os-release.
// ---------------------------------------------------------------------------

namespace {

std::string slurp_text(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) return {};
    std::string out;
    char buf[1024];
    while (true) {
        size_t n = std::fread(buf, 1, sizeof(buf), f);
        if (n == 0) break;
        out.append(buf, n);
    }
    std::fclose(f);
    return out;
}

std::string parse_os_release_pretty(const std::string& body) {
    const char* k = "PRETTY_NAME=";
    size_t pos = body.find(k);
    if (pos == std::string::npos) return {};
    pos += std::strlen(k);
    if (pos < body.size() && body[pos] == '"') ++pos;
    size_t end = pos;
    while (end < body.size() && body[end] != '"' && body[end] != '\n') ++end;
    return body.substr(pos, end - pos);
}

// (parse_mem_total_kb / parse_uptime_sec / statvfs_kb removed — the host
// hardware stats they fed into SystemInfo moved to services/shwa, the host
// system-monitor. The supervisor no longer reads /proc/meminfo, /proc/uptime,
// or statvfs.)

}  // namespace


void Supervisor::do_get_system_info(SystemInfoData& info) {
    // This board's machine name (executor.json root "machine"), so com labels
    // per-machine telemetry by the real name instead of a hostname/"mN" guess.
    info.machine_name = machine_name_;

    struct utsname u{};
    if (::uname(&u) == 0) {
        info.hostname = u.nodename;
        std::string kernel;
        kernel.reserve(64);
        kernel.append(u.sysname).append(" ")
              .append(u.release).append(" ")
              .append(u.machine);
        info.kernel = std::move(kernel);
    }

    info.os_pretty_name =
        parse_os_release_pretty(slurp_text("/etc/os-release"));

    // Host hardware stats (cpu_count, total_ram, uptime, disk-free) are NO
    // LONGER reported here — services/shwa is the host system-monitor and
    // carries them on its AccelSample telemetry (folded into the GUI stream by
    // com). The supervisor reports only its own IDENTITY + per-child NodeState.

    // Build-time facts injected via -D... when the build wires them.
    // Defaults to empty when undefined, matching proto3 default.
#ifdef THEIA_GIT_SHA
    info.theia_git_sha = THEIA_GIT_SHA;
#endif
#ifdef THEIA_BUILD_TIMESTAMP
    info.build_timestamp = THEIA_BUILD_TIMESTAMP;
#endif

    // The installed runtime RELEASE version = the basename of $prefix/current
    // (releases/<ver>). The LIVE source GS reads (stateless) for a board's base.
    {
        const char* root = std::getenv("THEIA_ROOT_DIR");
        std::string cur = (root && *root ? std::string(root) : std::string("/opt/theia"))
                          + "/current";
        char buf[256];
        ssize_t n = ::readlink(cur.c_str(), buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = '\0';
            std::string tgt(buf);                 // e.g. "releases/0.2.2-bookworm-arm64"
            auto slash = tgt.find_last_of('/');
            info.release_version = (slash == std::string::npos) ? tgt
                                                                : tgt.substr(slash + 1);
        }
    }

    // Wall-clock millis when this supervisor process started.
    // start_time_ is a steady_clock point, so we approximate by
    // measuring delta-since-now in milliseconds and subtracting
    // from the current wall-clock.
    using namespace std::chrono;
    auto now_wall = system_clock::now();
    auto elapsed  = duration_cast<milliseconds>(
                       steady_clock::now() - start_time_);
    auto started_wall = now_wall -
        duration_cast<system_clock::duration>(elapsed);
    info.start_timestamp_ms =
        duration_cast<milliseconds>(
            started_wall.time_since_epoch()).count();
}

// ---------------------------------------------------------------------------
// Watchdog (phase 4).
//
// Convention: a worker is "watched" once it has sent at least one
// HeartbeatReport. Bash daemons / passive children that never report
// stay exempt. The grace period is hardcoded here (3 × the expected
// 1 Hz period, i.e. 3s without a beat = dead or stopped.
// A beat alone does not say that the handlers return: see handler_busy_ms in
// ctl_on_heartbeat). The manifest carries
// watchdog_max_missed on the supervisor's .art node; param-from-art
// plumbing is a follow-up.
// ---------------------------------------------------------------------------

void Supervisor::watchdog_stop(const WorkerNode& w) {
    ::kill(w.pid, SIGTERM);
    const int ms = w.shutdown.kind == Shutdown::kTimeout ? w.shutdown.timeout_ms : 5000;
    watchdog_kill_.emplace(w.pid, std::chrono::steady_clock::now() +
                                      std::chrono::milliseconds(ms));
}

void Supervisor::check_heartbeats() {
    using namespace std::chrono;
    const auto now = steady_clock::now();
    for (auto it = watchdog_kill_.begin(); it != watchdog_kill_.end(); ) {
        const WorkerNode* w = nullptr;
        for (const auto* x : all_workers(*root_)) if (x->pid == it->first) w = x;
        if (w && now < it->second) { ++it; continue; }
        if (w) {
            log_warn("watchdog: " + w->name + " (pid=" + std::to_string(it->first) +
                     ") did not end on SIGTERM; SIGKILLing");
            ::killpg(it->first, SIGKILL);
        }
        it = watchdog_kill_.erase(it);
    }
    // A child hangs when it is silent while the others beat: 3 beats at 1 Hz. When most
    // of them are silent at the same time, it is the machine that has no time for them
    // (a slow board under load), and to end them all would take the platform down for
    // nothing: that is waited for, but not for ever.
    constexpr milliseconds kMaxAge{3000};
    constexpr milliseconds kAllSilent{20000};
    constexpr int kMissed = 3;

    // Drop entries for pids that aren't alive any more (avoids growing
    // unbounded as workers get restarted with new pids).
    auto alive = all_workers(*root_);
    std::map<pid_t, WorkerNode*> by_pid;
    for (auto* w : alive) {
        if (w->pid > 0) by_pid[w->pid] = w;
    }

    size_t heard = 0;
    for (const auto& [p, s] : heartbeats_) heard += s.last_seen > last_check_;
    const bool beats_come = heard * 2 >= heartbeats_.size();
    if (!beats_come && !silence_said_)
        log_warn("watchdog: only " + std::to_string(heard) + " of " + std::to_string(heartbeats_.size()) +
                 " were heard in the last second: the machine is short of time; none is judged by it");
    silence_said_ = !beats_come;
    for (auto& [p, s] : heartbeats_) {
        if (s.last_seen > last_check_) s.missed = 0;
        else if (beats_come) ++s.missed;
    }
    last_check_ = now;

    for (auto it = heartbeats_.begin(); it != heartbeats_.end(); ) {
        const pid_t hb_pid = it->first;
        WorkerNode* w = (by_pid.count(hb_pid)) ? by_pid[hb_pid] : nullptr;
        const bool pg_member = pg_has_pid(hb_pid);

        // A heartbeats_ entry whose pid is NOT in the worker tree is a SIDECAR
        // (tdb / GUI) that joined a pg — the watchdog monitors it the SAME way,
        // tree-independent (joining a pg ⇒ "monitor me"). Only drop a non-tree
        // entry if it's ALSO not a pg member (truly stale).
        if (!w && !pg_member) {
            it = heartbeats_.erase(it);
            continue;
        }
        if (w && w->held) {
            // HELD for test mocking — not expected to beat. Drop the entry so
            // it isn't watchdogged; ResumeChild restarts + re-arms.
            it = heartbeats_.erase(it);
            continue;
        }
        auto age = duration_cast<milliseconds>(now - it->second.last_seen);
        if ((age > kMaxAge && it->second.missed >= kMissed) || age > kAllSilent) {
            if (w) {
                std::ostringstream msg;
                msg << "watchdog: " << w->name << " (pid=" << w->pid
                    << ") missed heartbeats (last seen " << age.count()
                    << " ms ago); SIGTERMing";
                log_warn(msg.str());
                emit_event(/*kind=*/8, w, supervisor_of(*w), 0, "", msg.str());
                watchdog_stop(*w);         // SIGCHLD reap + restart strategy
            } else {
                // Sidecar pg member missed its keepalive — evict it from pg (no
                // worker to SIGTERM). The shrunk membership push tells watchers.
                log_warn("watchdog: sidecar pg member (pid=" +
                         std::to_string(static_cast<int>(hb_pid)) +
                         ") missed heartbeats; evicting from pg");
            }
            // Reap from ALL pg groups now (prompt eviction; the worker path also
            // pg_reaps on SIGCHLD, but a missed-but-alive worker leaves promptly).
            pg_reap_pid(hb_pid);
            it = heartbeats_.erase(it);
        } else {
            ++it;
        }
    }
}

// Is this pid a member of ANY pg group? (Keeps a sidecar's watchdog
// entry alive even though it isn't in the worker tree.)
bool Supervisor::pg_has_pid(pid_t pid) const {
    for (const auto& [name, g] : pg_groups_) {
        for (const auto& [inst, mrec] : g.members)
            if (mrec.pid == pid) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// #361 — Trace config storage + per-NODE push helpers.
// ---------------------------------------------------------------------------

namespace {

// (The old [u16 tag][payload] send_frame_to_tipc_name helper was removed
// with the dead kTagTraceApplyConfig=0x0300 node push — trace config now
// rides the standard TraceControlPush GW_MSG_GEN_CAST via
// send_gw_cast_to_tipc_name below, #403.)

// ---- config push: STRUCTURED INTENT, no wire knowledge --------------------
//
// The supervisor pushes trace/log control to a child's config-service receiver
// (a runtime TipcMux on the child). The ENGINE owns the config STATE + resolves
// the child's (type,instance), then emits the typed values via
// EmitSink.on_trace_push / on_log_push. It does NOT encode protobuf, compute a
// service_id, or open a socket. The FC shell's runnable (which links
// platform/runtime) builds the real platform_runtime_TraceControlPush /
// LogLevelPush and casts it via RemoteCodec — service_id + wire bytes match the
// child's register_cast<Msg> by construction. (The old hand encode_*_push +
// djb2_low16 + GwHdrWire send_gw_cast_to_tipc_name were all deleted — no nanopb,
// no transport, no wire knowledge in this TU.)

// (The hand proto3-wire firehose encoders + the com ComDaemon cast target
// were removed with the com retirement. The topo-pair firehose now leaves
// via the EmitSink as plain EdgeData/NodeStateData structs; SupervisorCtl's
// `events` broadcast senders do the nanopb encode + TIPC fan-out.)

// Map a LogLevelValue ORDINAL (0..4) → the level NAME the child reads from its
// THEIA_LOG_LEVEL spawn env at boot. The ONLY ordinal↔string conversion left:
// the live push forwards the ordinal verbatim; only the restart env needs a
// name. Thin shim over platform/runtime's log_level_name(LogLevel) — the
// LogLevelValue ordinals are aligned with ::theia::runtime::LogLevel
// (Trace=0..Error=4), so this is just the ordinal→enum cast (out-of-range falls
// through to the runtime's "info" default, same as before).
const char* log_level_name(uint32_t level) {
    return ::theia::runtime::log_level_name(
        static_cast<::theia::runtime::LogLevel>(level));
}

}  // namespace

// ---- #429/#430 topo-pair firehose emit (now over the EmitSink) -----------

// Build the NodeStateData for a worker from its current runtime state + the
// last /proc sample (filled by sample_procs() in emit_snapshot). pid doubles
// as the primary thread id (the main thread's tid == pid on Linux), which is
// what changes on restart.
void Supervisor::cast_node_state(const WorkerNode& w) {
    if (!emit_.on_node_state) return;
    NodeStateData ns;
    ns.name           = w.name;
    ns.pid            = w.pid;
    ns.tid            = (w.pid > 0) ? static_cast<uint32_t>(w.pid) : 0;
    ns.state          = (w.pid > 0) ? 2u : 0u;   // running / stopped
    if (w.terminating) ns.state = 3u;            // terminating
    ns.flags          = w.flags;
    ns.restart_count  = w.restart_count;
    ns.last_exit_code = w.last_exit_code;
    if (w.pid > 0) {
        ns.uptime_ms = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - w.last_start).count());
        auto it = sample_.find(w.pid);
        if (it != sample_.end()) {
            ns.cpu_pct   = it->second.cpu_pct;
            ns.rss_kb    = it->second.rss_kb;
            ns.vsz_kb    = it->second.vsz_kb;
            ns.threads   = it->second.threads;
            ns.shared_kb = it->second.shared_kb;
            ns.data_kb   = it->second.data_kb;
        }
        auto hb = heartbeats_.find(w.pid);
        if (hb != heartbeats_.end()) ns.pg_drops = hb->second.pg_drops;
    }
    emit_.on_node_state(ns);
}

void Supervisor::emit_tree_stream() {
    // SnapshotBegin opens the walk under the CURRENT generation (already
    // bumped by emit_snapshot before this call).
    if (emit_.on_snapshot_begin) emit_.on_snapshot_begin(generation_, epoch_ms());

    auto edge = [&](uint32_t op, const std::string& parent,
                    const std::string& name, uint32_t kind) {
        if (emit_.on_edge) emit_.on_edge(EdgeData{op, parent, name, kind});
    };
    auto sup_state = [&](const std::string& name, uint32_t restart_count, bool given_up = false) {
        if (!emit_.on_node_state) return;
        NodeStateData ns;
        ns.name          = name;
        ns.pid           = -1;
        ns.state         = given_up ? 0 : 2;  // running (a supervisor is "up" if walked)
        ns.flags         = given_up ? 4u : 0u;
        ns.restart_count = restart_count;
        emit_.on_node_state(ns);
    };

    // Topological walk — identical shape to emit_snapshot's: root, then each
    // child under its (already-emitted) parent. For each node: NodeEdge(ADD)
    // then NodeState. Synthesize the same <worker>_sup bracket row (#364) so
    // a rebuilt tree matches the legacy hierarchy.
    std::function<void(const SupervisorNode&, const std::string&)> walk =
        [&](const SupervisorNode& sup, const std::string& parent) {
            edge(/*ADD*/0, parent, sup.name, /*kind sup*/1);
            sup_state(sup.name, sup.restart_count, sup.given_up);  // cumulative, not window

            for (const auto& c : sup.children) {
                if (c->is_worker()) {
                    std::string worker_parent = sup.name;
                    bool has_reporting = false;
                    for (const auto& ni : c->worker.nodes) {
                        if (ni.reporting) { has_reporting = true; break; }
                    }
                    if (has_reporting) {
                        const std::string synth = c->worker.name + "_sup";
                        edge(0, sup.name, synth, 1);
                        // Bracket wraps one worker — mirror its cumulative count.
                        sup_state(synth, c->worker.restart_count);
                        worker_parent = synth;
                    }
                    // worker edge (kind=0) + its NodeState.
                    edge(0, worker_parent, c->worker.name, 0);
                    cast_node_state(c->worker);
                } else {
                    walk(c->sup, sup.name);
                }
            }
        };
    walk(*root_, "");

    if (emit_.on_snapshot_end) emit_.on_snapshot_end(generation_);
}

void Supervisor::apply_trace_config(const std::string& target_node,
                                    uint32_t kind,
                                    bool enabled) {
    if (target_node.empty()) {
        log_warn("apply_trace_config: empty target_node — dropping");
        return;
    }
    auto& by_kind = trace_configs_[target_node];
    if (enabled) {
        if (kind == 0) {
            // Catch-all ("all kinds"): REPLACE the set with just kind 0. The
            // node wipes its mask on a kind-0 enable (mask==0 → all pass), so a
            // mix of stale narrow kinds would misrepresent its state on re-push.
            by_kind.clear();
            by_kind[0] = true;
        } else {
            // A specific kind narrows. If the catch-all was set, drop it — the
            // set now means "exactly these kinds", matching the node's mask.
            by_kind.erase(0);
            by_kind[kind] = true;
        }
    } else {
        if (kind == 0) {
            by_kind.clear();   // disable kind 0 = stop the whole child
        } else {
            by_kind.erase(kind);
        }
        if (by_kind.empty()) trace_configs_.erase(target_node);
    }
    log_info(std::string("trace config ") + (enabled ? "ENABLE" : "DISABLE") +
             " kind " + std::to_string(kind) + " for " + target_node);
    // STORE ONLY. The LIVE cast is done by SupervisorCtl after ctl_configure_*
    // returns. Restart re-push still routes through the heartbeat-after-gap path
    // (push_*_to_child → on_*_push → SupervisorCtl forwarder cast).
}

// (resolve_trace_target removed — name→address resolution now lives in the
// Registry (core/registry.*). The old
// tree-walking resolver is gone; SupervisorCtl resolves off registry() and the
// configure-* validation does too. The Registry encodes the SAME worker-name →
// first-reporting-node / node-name → own-address rules.)

// (push_trace_disable_to_child removed — SupervisorCtl now casts the disable
// directly from ConfigureTrace's handler, the same plain resolve+cast path as
// enable.)

void Supervisor::push_trace_config_to_child(const std::string& child_name) {
    auto cfg_it = trace_configs_.find(child_name);
    if (cfg_it == trace_configs_.end()) return;  // nothing to push
    if (!emit_.set_trace) return;

    // Ask CONTROL to set each enabled kind on the child BY NAME. The engine does
    // NOT resolve the address or cast — SupervisorCtl::set_trace does both. One
    // push per enabled kind so the node rebuilds its full mask. Inner key =
    // TraceKind ordinal; value = enabled.
    int pushed = 0;
    for (const auto& kv : cfg_it->second) {
        if (!kv.second) continue;
        emit_.set_trace(child_name, /*kind=*/kv.first, /*enabled=*/true);
        ++pushed;
    }
    log_debug("asked control to set " + std::to_string(pushed) +
              " trace entries on '" + child_name + "'");
}

// ---- #385: per-child log level -------------------------------------------

void Supervisor::apply_log_level(const std::string& target_node,
                                 uint32_t level) {
    if (target_node.empty()) {
        log_warn("apply_log_level: empty target_node — dropping");
        return;
    }
    log_levels_[target_node] = level;  // store the ordinal verbatim

    // Rewrite the worker's spawn env so a (re)start boots at the new level
    // (main.cc reads THEIA_LOG_LEVEL — a NAME — once at startup). This is the
    // one place the ordinal becomes a string; the live push forwards the
    // ordinal as-is.
    WorkerNode* w = find_worker_by_name(target_node);
    if (w) {
        w->env["THEIA_LOG_LEVEL"] = log_level_name(level);
    }

    log_info(std::string("log level for ") + target_node + " -> " +
             log_level_name(level));
    // STORE ONLY. SupervisorCtl casts the live update after ctl_configure_*
    // returns; the heartbeat-after-gap path re-pushes on restart.
}

void Supervisor::push_log_level_to_child(const std::string& child_name) {
    auto it = log_levels_.find(child_name);
    if (it == log_levels_.end() || it->second == kNoLevel) return;  // nothing to push
    if (!emit_.set_log_level) return;
    // Ask CONTROL to set the stored level on the child BY NAME — SupervisorCtl
    // resolves the address + casts LogLevelPush. The engine doesn't resolve.
    emit_.set_log_level(child_name, it->second);
    log_debug(std::string("asked control to set log level '") +
              log_level_name(it->second) + "' on '" + child_name + "'");
}

std::string Supervisor::first_not_alive() {
    std::vector<WorkerNode*> boot = all_workers(*root_);
    if (!tree_folder_.path.empty()) {       // a plugin that does not come up is not the boot's matter
        std::set<const WorkerNode*> plugins;
        for (size_t i = base_children_; i < root_->children.size(); ++i)
            for (const WorkerNode* w : all_workers(root_->children[i]->sup)) plugins.insert(w);
        boot.erase(std::remove_if(boot.begin(), boot.end(), [&](WorkerNode* w) { return plugins.count(w) > 0; }), boot.end());
    }
    for (const WorkerNode* w : boot) {
        if (!w->run_on_start || w->held || w->waiting) continue;
        if (w->pid <= 0) {
            // A task that ran and ended well is done, not missing.
            if (w->restart != RestartType::Permanent && w->last_exit_code == 0 &&
                w->last_start != std::chrono::steady_clock::time_point{}) continue;
            return w->name;
        }
        // A process with reporting nodes is alive when it beats, not when it forked.
        const bool reports = std::any_of(w->nodes.begin(), w->nodes.end(),
                                         [](const NodeInfo& n) { return n.reporting; });
        if (reports && heartbeats_.count(w->pid) == 0) return w->name;
    }
    return "";
}

void Supervisor::announce_boot_to_sm() {
    if (!emit_.sm_boot || sm_gate_beat_pid_ <= 0) return;
    // The gate's beat proves it listens; its process must still be the live one.
    bool live = false;
    for (const auto* w : all_workers(*root_)) live |= w->pid == sm_gate_beat_pid_;
    if (!live) return;

    const auto now = std::chrono::steady_clock::now();
    if (sm_booted_pid_ != sm_gate_beat_pid_) {
        emit_.sm_boot(false);
        sm_booted_pid_       = sm_gate_beat_pid_;
        sm_booted_at_        = now;
        sm_startup_complete_ = false;
        sm_startup_late_     = false;
        log_info("sm: SystemBoot sent");
    }
    if (sm_startup_complete_) return;
    const std::string missing = first_not_alive();
    if (missing.empty()) {
        emit_.sm_boot(true);
        sm_startup_complete_ = true;
        log_info("sm: StartupComplete sent, every boot component is alive");
    } else if (!sm_startup_late_ && now - sm_booted_at_ > std::chrono::seconds(30)) {
        sm_startup_late_ = true;
        log_warn("sm: startup not complete after 30 s, still waiting for " + missing);
    }
}

}  // namespace supervisor
