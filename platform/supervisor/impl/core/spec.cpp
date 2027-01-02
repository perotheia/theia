// JSON → Node tree loader. Mirrors _load_node() in supervisor/runtime.py.
//
// Source-of-truth manifests are emitted by `artheia executor emit` /
// `artheia generate-manifest` as JSON (single canonical format —
// YAML was dropped from the system in #380).

#include "spec.h"

#include <nlohmann/json.hpp>

#include <fstream>
#include <map>
#include <sys/socket.h>
#include <stdexcept>
#include <string>

using nlohmann::json;

namespace supervisor {

int address_family(const std::string& n) {
    static const std::map<std::string, int> known{
        {"unix", AF_UNIX}, {"inet", AF_INET}, {"inet6", AF_INET6}, {"netlink", AF_NETLINK}, {"packet", AF_PACKET},
        {"bluetooth", AF_BLUETOOTH}, {"can", AF_CAN}, {"tipc", AF_TIPC}};
    const auto it = known.find(n);
    return it == known.end() ? 0 : it->second;
}

RestartStrategy parse_strategy(const std::string& s) {
    if (s == "one_for_one")        return RestartStrategy::OneForOne;
    if (s == "one_for_all")        return RestartStrategy::OneForAll;
    if (s == "rest_for_one")       return RestartStrategy::RestForOne;
    // OTP's simple_one_for_one supervises DYNAMICALLY-spawned identical children.
    // Theia's supervision tree is STATIC (children are declared in executor.json),
    // so there is nothing for it to mean here — reject it at load with a clear
    // error rather than silently downgrade it to one_for_one at restart time (a
    // caller that asked for it would otherwise get different semantics with only a
    // warning).
    if (s == "simple_one_for_one")
        throw std::runtime_error(
            "restart strategy 'simple_one_for_one' is unsupported: Theia uses a "
            "static supervision tree (children declared in executor.json), which "
            "has no dynamic-child set for it to supervise — use one_for_one, "
            "one_for_all, or rest_for_one");
    throw std::runtime_error("unknown restart strategy: " + s);
}

RestartType parse_restart_type(const std::string& s) {
    if (s == "permanent") return RestartType::Permanent;
    if (s == "transient") return RestartType::Transient;
    if (s == "temporary") return RestartType::Temporary;
    throw std::runtime_error("unknown restart type: " + s);
}

const char* to_string(RestartStrategy s) {
    switch (s) {
        case RestartStrategy::OneForOne:        return "one_for_one";
        case RestartStrategy::OneForAll:        return "one_for_all";
        case RestartStrategy::RestForOne:       return "rest_for_one";
    }
    return "<unknown>";
}

namespace {

// JSON helpers — keep call sites readable without sprinkling .value()
// noise everywhere. Default-on-missing matches the YAML loader's
// y["x"].as<T>(default) idiom.

std::string get_str(const json& j, const char* key, const std::string& dflt = "") {
    auto it = j.find(key);
    if (it == j.end() || it->is_null()) return dflt;
    return it->get<std::string>();
}

int get_int(const json& j, const char* key, int dflt) {
    auto it = j.find(key);
    if (it == j.end() || it->is_null()) return dflt;
    return it->get<int>();
}

bool get_bool(const json& j, const char* key, bool dflt) {
    auto it = j.find(key);
    if (it == j.end() || it->is_null()) return dflt;
    return it->get<bool>();
}

Shutdown read_shutdown(const json& j) {
    if (j.is_null()) return Shutdown::timeout(5000);
    if (j.is_string()) {
        const std::string s = j.get<std::string>();
        if (s == "brutal_kill") return Shutdown::brutal_kill();
        if (s == "infinity")    return Shutdown::infinity();
        try {
            return Shutdown::timeout(std::stoi(s));
        } catch (const std::exception&) {
            throw std::runtime_error("unparseable shutdown value: " + s);
        }
    }
    if (j.is_number_integer()) return Shutdown::timeout(j.get<int>());
    throw std::runtime_error("shutdown must be int or string");
}

std::unique_ptr<Node> load_node(const json& j, SupervisorNode* parent);

std::unique_ptr<Node> load_supervisor(const json& j, SupervisorNode* parent) {
    SupervisorNode s;
    s.name         = get_str(j, "name");
    s.strategy     = parse_strategy(get_str(j, "strategy", "one_for_one"));
    s.max_restarts = get_int(j, "max_restarts", 3);
    s.retry_after_s = get_int(j, "retry_after_s", 0);
    s.max_seconds  = get_int(j, "max_seconds", 5);
    if (const std::string l = get_str(j, "on_limit", "escalate"); l == "stop_group") {
        if (!parent) throw std::runtime_error("on_limit 'stop_group' is for a group, not for the root");
        s.on_limit = OnLimit::StopGroup;
    } else if (l != "escalate") {
        throw std::runtime_error("supervisor '" + s.name + "': on_limit is 'escalate' or 'stop_group', not '" + l + "'");
    }
    s.parent       = parent;
    s.tombstone_dir = get_str(j, "tombstone_dir");
    if (auto cu = j.find("child_users"); cu != j.end()) {
        if (parent) throw std::runtime_error("supervisor '" + s.name + "': child_users is the root's");
        if (!cu->is_array()) throw std::runtime_error("child_users is a list of names");
        for (const auto& u : *cu) s.child_users.push_back(u.get<std::string>());
    }

    auto node = Node::make_supervisor(std::move(s));
    SupervisorNode* self = &node->sup;

    auto it = j.find("children");
    if (it != j.end() && it->is_array()) {
        for (const auto& c : *it) {
            self->children.push_back(load_node(c, self));
        }
    }
    return node;
}

std::unique_ptr<Node> load_worker(const json& j) {
    WorkerNode w;
    w.name = get_str(j, "name");

    auto sc = j.find("start_cmd");
    if (sc != j.end() && sc->is_array()) {
        for (const auto& a : *sc) w.start_cmd.push_back(a.get<std::string>());
    }
    w.restart  = parse_restart_type(get_str(j, "restart", "permanent"));
    w.shutdown = read_shutdown(j.value("shutdown", json()));
    if (const std::string d = get_str(j, "supervisor_death", "kill"); d == "term") w.death_signal = SIGTERM;
    else if (d != "kill") throw std::runtime_error("child '" + w.name + "': supervisor_death is 'kill' or 'term', not '" + d + "'");
    // run_on_start (default true): false = define-but-don't-boot (see spec.h).
    w.run_on_start = get_bool(j, "run_on_start", true);

    // Per-process memory cap (RLIMIT_AS), bytes. 0/absent = no cap.
    w.mem_limit_bytes = j.value("mem_limit_bytes", static_cast<uint64_t>(0));
    w.memory_max_bytes = j.value("memory_max_bytes", static_cast<uint64_t>(0));

    auto modules = j.find("modules");
    if (modules != j.end() && modules->is_array()) {
        for (const auto& m : *modules) w.modules.push_back(m.get<std::string>());
    }

    auto env = j.find("env");
    if (env != j.end() && env->is_object()) {
        for (auto it = env->begin(); it != env->end(); ++it) {
            w.env[it.key()] = it.value().get<std::string>();
        }
    }

    // Per-process logger kind (executor.json `logger: "file:/path"|"syslog"|
    // "null"|"stdio"`). Flows to the child as the THEIA_LOGGER env var, which
    // the child's main.cc passes to theia::runtime::MakeLogger() at boot. An
    // explicit env["THEIA_LOGGER"] (above) wins if both are present.
    if (std::string lg = get_str(j, "logger"); !lg.empty()) {
        w.env.emplace("THEIA_LOGGER", lg);  // emplace = don't clobber an env entry
    }

    w.working_dir = get_str(j, "working_dir");
    w.user = get_str(j, "user");
    w.rtprio_limit = get_int(j, "rtprio_limit", -1);
    w.sys_nice = get_bool(j, "sys_nice", w.user.empty());
    if (auto ef = j.find("env_files"); ef != j.end())
        for (const auto& f : *ef) w.env_files.push_back(f.get<std::string>());
    if (const std::string um = get_str(j, "umask"); !um.empty()) {
        size_t used = 0;
        try { w.umask = std::stoi(um, &used, 8); } catch (const std::exception&) { used = 0; }
        if (used != um.size() || w.umask < 0 || w.umask > 0777)
            throw std::runtime_error("child '" + w.name + "': umask is octal, as \"0077\", not '" + um + "'");
    }
    w.core = get_bool(j, "core", true);
    if (auto af = j.find("address_families"); af != j.end())
        for (const auto& f : *af) w.address_families.push_back(f.get<std::string>());
    for (const auto& f : w.address_families)
        if (!address_family(f))
            throw std::runtime_error("child '" + w.name + "': '" + f + "' is not an address family this supervisor knows");
    if (auto np = j.find("needs_path"); np != j.end()) {
        if (np->is_string()) w.needs_path.push_back(np->get<std::string>());
        else for (const auto& x : *np) w.needs_path.push_back(x.get<std::string>());
    }
    if (w.rtprio_limit < -1 || w.rtprio_limit > 99)
        throw std::runtime_error("child '" + w.name + "': rtprio_limit is 0 to 99, not " + std::to_string(w.rtprio_limit));

    auto sro = j.find("shall_run_on");
    if (sro != j.end() && sro->is_array()) {
        for (const auto& c : *sro) w.shall_run_on.push_back(c.get<int>());
    }
    auto snro = j.find("shall_not_run_on");
    if (snro != j.end() && snro->is_array()) {
        for (const auto& c : *snro) w.shall_not_run_on.push_back(c.get<int>());
    }
    if (!w.shall_run_on.empty() && !w.shall_not_run_on.empty()) {
        throw std::runtime_error(
            "child '" + w.name + "': shall_run_on and shall_not_run_on are mutually exclusive");
    }

    // Per-art-node metadata (#366) — one entry per `node atomic ...`
    // in the FC's .art. Empty list = no reporting (placeholder FC);
    // the synthesis path in emit_snapshot() (#364) skips workers
    // with no reporting nodes.
    auto nodes = j.find("nodes");
    if (nodes != j.end() && nodes->is_array()) {
        for (const auto& n : *nodes) {
            NodeInfo ni;
            ni.name = get_str(n, "name");
            ni.reporting = get_bool(n, "reporting", true);
            ni.tipc_type = get_str(n, "tipc_type");
            ni.tipc_instance = get_str(n, "tipc_instance");
            // Per-node affinity + scheduler (optional). cpus: [int,...];
            // sched: "fifo"|"rr"|...; sched_prio: rtprio.
            if (auto cpus = n.find("cpus");
                cpus != n.end() && cpus->is_array()) {
                for (const auto& c : *cpus) {
                    if (c.is_number_integer()) ni.cpus.push_back(c.get<int>());
                }
            }
            ni.sched      = get_str(n, "sched");
            ni.sched_prio = get_int(n, "sched_prio", 0);
            w.nodes.push_back(std::move(ni));
        }
    }
    return Node::make_worker(std::move(w));
}

std::unique_ptr<Node> load_node(const json& j, SupervisorNode* parent) {
    if (j.contains("children")) return load_supervisor(j, parent);
    return load_worker(j);
}

}  // namespace

std::unique_ptr<Node> load_group(const std::string& text, std::string* version_out) {
    json j;
    try {
        j = json::parse(text);
    } catch (const json::exception& e) {
        throw std::runtime_error(std::string("not JSON: ") + e.what());
    }
    if (!j.is_object() || !j.contains("children") || !j["children"].is_array())
        throw std::runtime_error("not a group (no 'children')");
    const auto v = j.find("version");
    if (v == j.end() || !v->is_string()) throw std::runtime_error("no 'version'");
    *version_out = v->get<std::string>();
    if (!j.contains("on_limit")) j["on_limit"] = "stop_group";
    SupervisorNode above;               // the root it will hang under
    auto g = load_node(j, &above);
    g->sup.parent = nullptr;
    return g;
}

std::unique_ptr<Node> load_manifest(const std::string& path,
                                    std::string* machine_out) {
    std::ifstream f(path);
    if (!f) {
        throw std::runtime_error("cannot open manifest: " + path);
    }
    json root;
    try {
        f >> root;
    } catch (const json::exception& e) {
        throw std::runtime_error("JSON parse failed for " + path + ": " + e.what());
    }
    if (!root.contains("children")) {
        throw std::runtime_error("manifest root must be a supervisor (have 'children')");
    }
    // The machine this executor.json is for (serialize-manifest stamps it on the
    // root). The supervisor reports it in GetSystemInfo so com labels per-machine
    // telemetry by the REAL name — no separate manifest/env lookup. Optional:
    // a hand-written / legacy executor.json without it just yields "".
    if (machine_out)
        *machine_out = root.value("machine", std::string());
    return load_node(root, nullptr);
}

}  // namespace supervisor
