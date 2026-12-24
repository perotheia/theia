// theia-tree — the files of the supervisor's tree (/usr/lib/theia/tree.d, one group per file).
//
//   theia-tree list                       the files as the running supervisor has them
//   theia-tree reload [--check NAME]      the supervisor reads the folder again. --check: exit 0
//                                         only when NAME's children then run for 10 s without a restart
//   theia-tree check BASE FOLDER [ROOT]   judge the files of an image that is being built: its
//                                         executor.json, the folder, and what lies under ROOT
//   -i N (first)                          the supervisor of machine N; default: this one
//
// Exit: 0 good; 1 refused or not healthy, with the reason; 2 wrong use; 3 no supervisor answers.
#include "core/fragments.h"

#include "MachineInstance.hh"
#include "NodeRef.hh"
#include "TipcMux.hh"
#include "lib/supervisor_codecs.hh"
#include "system/supervisor/supervisor.pb.h"

#include <unistd.h>

#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <thread>

namespace {

using Clock = std::chrono::steady_clock;

struct SupervisorCtlTag { static constexpr const char* kNodeName = "supervisor_ctl"; };

const char* word(system_supervisor_FragmentResult r) {
    switch (r) {
        case system_supervisor_FragmentResult_FragmentResult_UNCHANGED: return "unchanged";
        case system_supervisor_FragmentResult_FragmentResult_STARTED:   return "started";
        case system_supervisor_FragmentResult_FragmentResult_CHANGED:   return "changed";
        case system_supervisor_FragmentResult_FragmentResult_REMOVED:   return "removed";
        default:                                                        return "REFUSED";
    }
}

struct Child { int pid; uint32_t flags; };

class Link {
public:
    bool up(uint32_t instance) {
        if (!ref_.connect_instance(instance, 5000)) return false;
        mux_.watch_remote_ref(ref_);
        mux_.start();
        return up_ = true;
    }
    ~Link() { if (up_) mux_.stop(); }

    template <typename Reply, typename Request>
    std::unique_ptr<Reply> ask(const Request& q, int timeout_ms) {
        auto r = theia::runtime::call<Reply>(ref_, q, /*act=*/0, timeout_ms);
        if (r.tag != theia::runtime::CallTag::Reply) return nullptr;
        return std::make_unique<Reply>(r.reply);
    }
    // Every row of the tree by its name; false: no answer.
    bool tree(std::map<std::string, Child>& out) {
        out.clear();
        for (uint32_t at = 0;;) {
            system_supervisor_GetTreeRequest q{};
            q.offset = at;
            const auto p = ask<system_supervisor_TreeSnapshot>(q, 10000);
            if (!p) return false;
            for (pb_size_t i = 0; i < p->children_count; ++i)
                out[p->children[i].name] = {p->children[i].pid, p->children[i].flags};
            at += p->children_count;
            if (p->last_frame || p->children_count == 0) return true;
        }
    }

private:
    theia::runtime::TipcMux mux_;
    theia::runtime::RemoteRef<SupervisorCtlTag, 0x80020001u, 0u> ref_;
    bool up_{false};
};

void print(const system_supervisor_FragmentList& l) {
    if (l.message[0]) std::printf("%s\n", l.message);
    for (pb_size_t i = 0; i < l.fragments_count; ++i) {
        const auto& f = l.fragments[i];
        std::printf("%-9s %s %s%s%s\n", word(f.result), f.file, f.version, f.why[0] ? ": " : "", f.why);
    }
}

int no_answer() {
    std::fprintf(stderr, "theia-tree: the supervisor does not answer\n");
    return 3;
}

// NAME's children that start with the group run, each with one and the same process for 10 s.
int healthy(Link& link, const std::string& name) {
    const supervisor::TreeFolder folder = supervisor::tree_folder();
    std::string version;
    std::unique_ptr<supervisor::Node> group;
    try {
        std::string text;
        std::unique_ptr<std::FILE, int (*)(std::FILE*)> f(
            std::fopen((folder.path + "/" + name + ".json").c_str(), "r"), std::fclose);
        if (!f) throw std::runtime_error(std::strerror(errno));
        char buf[4096];
        for (size_t n; (n = std::fread(buf, 1, sizeof buf, f.get())) > 0;) text.append(buf, n);
        group = supervisor::load_group(text, &version);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "theia-tree: %s.json: %s\n", name.c_str(), e.what());
        return 1;
    }
    const auto end = Clock::now() + std::chrono::seconds(30);
    std::map<std::string, int> pids;
    auto since = Clock::now();
    std::string missing;
    while (Clock::now() < end) {
        std::map<std::string, Child> rows;
        if (!link.tree(rows)) return no_answer();
        std::map<std::string, int> now;
        missing.clear();
        for (const auto& c : group->sup.children) {
            if (!c->worker.run_on_start) continue;
            const auto it = rows.find(c->worker.name);
            if (it != rows.end() && (it->second.flags & 4u)) {
                std::fprintf(stderr, "theia-tree: %s: given up: %s ends again and again\n", name.c_str(), it->first.c_str());
                return 1;
            }
            if (it == rows.end() || it->second.pid <= 0) missing = c->worker.name;
            else now[it->first] = it->second.pid;
        }
        if (!missing.empty() || now != pids) { pids = now; since = Clock::now(); }
        else if (Clock::now() - since >= std::chrono::seconds(10)) {
            std::printf("%s %s runs\n", name.c_str(), version.c_str());
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    std::fprintf(stderr, "theia-tree: %s: %s within 30 s\n", name.c_str(),
                 missing.empty() ? "no 10 s without a restart" : ("'" + missing + "' does not run").c_str());
    return 1;
}

int reload(Link& link, const std::string& check) {
    const auto l = link.ask<system_supervisor_FragmentList>(system_supervisor_ReloadRequest{}, 120000);
    if (!l) return no_answer();
    print(*l);
    if (l->status != 0) return 1;
    if (check.empty()) return 0;
    const system_supervisor_FragmentState* mine = nullptr;
    for (pb_size_t i = 0; i < l->fragments_count; ++i)
        if (check == l->fragments[i].group) mine = &l->fragments[i];
    if (!mine || mine->result == system_supervisor_FragmentResult_FragmentResult_REMOVED) {
        std::fprintf(stderr, "theia-tree: there is no %s.json\n", check.c_str());
        return 1;
    }
    if (mine->result == system_supervisor_FragmentResult_FragmentResult_REFUSED) return 1;
    if (mine->result == system_supervisor_FragmentResult_FragmentResult_UNCHANGED) {
        // The same file: its programs may be new all the same.
        system_supervisor_ChildSelector s{};
        std::snprintf(s.name, sizeof(s.name), "%s", check.c_str());
        const auto r = link.ask<system_supervisor_ControlReply>(s, 120000);
        if (!r) return no_answer();
        if (r->status != 0) {
            std::fprintf(stderr, "theia-tree: %s was not started anew (%u)\n", check.c_str(), r->status);
            return 1;
        }
    }
    return healthy(link, check);
}

int check_image(const std::string& base, const std::string& folder, const std::string& root) {
    try {
        const auto tree = supervisor::load_manifest(base);
        const auto files = supervisor::read_fragments({folder, {0, ::geteuid()}, root, false}, *tree);
        int bad = 0;
        for (const auto& f : files) {
            std::printf("%-9s %s %s%s%s\n", f.taken() ? "taken" : "REFUSED", f.file.c_str(), f.version.c_str(),
                        f.taken() ? "" : ": ", f.why.c_str());
            bad += !f.taken();
        }
        return bad ? 1 : 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "theia-tree: %s\n", e.what());
        return 1;
    }
}

int usage() {
    std::fprintf(stderr, "theia-tree [-i N] list | reload [--check NAME]\n"
                         "theia-tree check BASE FOLDER [ROOT]\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    // theia-run.sh keeps the board's number here; a shell on the board does not have it in its environment.
    uint32_t instance = theia::runtime::machine_instance_offset();
    if (!std::getenv("THEIA_MACHINE_INSTANCE")) {
        std::unique_ptr<std::FILE, int (*)(std::FILE*)> f(
            std::fopen("/opt/theia/config/machine_instance", "r"), std::fclose);
        unsigned n = 0;
        if (f && std::fscanf(f.get(), "%u", &n) == 1) instance = n;
    }
    int at = 1;
    if (argc > 2 && std::strcmp(argv[1], "-i") == 0) {
        instance = static_cast<uint32_t>(std::strtoul(argv[2], nullptr, 10));
        at = 3;
    }
    const std::string verb = at < argc ? argv[at] : "";
    const int rest = argc - at - 1;
    if (verb == "check" && (rest == 2 || rest == 3))
        return check_image(argv[at + 1], argv[at + 2], rest == 3 ? argv[at + 3] : "");
    const bool list = verb == "list" && rest == 0;
    const bool with_check = rest == 2 && std::strcmp(argv[at + 1], "--check") == 0;
    if (!list && !(verb == "reload" && (rest == 0 || with_check))) return usage();
    Link link;
    if (!link.up(instance)) return no_answer();
    if (!list) return reload(link, with_check ? argv[at + 2] : "");
    const auto l = link.ask<system_supervisor_FragmentList>(system_supervisor_ListFragmentsRequest{}, 10000);
    if (!l) return no_answer();
    print(*l);
    return 0;
}
